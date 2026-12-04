#!/usr/bin/env python3
"""A local web page for looking at a translated shader pack: no game and no graphics card needed.

    python -I tools/rx580/shader_browser.py --work <work> [--pack <name>] [--compare <name>]
                                            [--logs <dir of run logs> --runs a,b,c] [--skip <skip list>] [--port 8765]

Then open http://127.0.0.1:8765/. <work> is make_game's work folder: packs are folders under <work>/shaders (or full
paths), listings are <work>/shaders/{dxbc,library,fspx,bvh,exe}/disasm/<name>.s. Per shader it shows the pack's index
entry, the console listing, the SPIR-V (spirv-dis), readable GLSL (spirv-cross), spirv-val's verdict, whether it is on
the skip list, the GPU time it had in the chosen runs, and what differs from a second pack.

Everything is read only. The server binds 127.0.0.1 and serves only shaders named in a pack's index. What it shows is
the title's own shader code: nothing here is for publishing.

Search: words match the name; field=value, field>number and field<number test the index entry
(wave64=true lds_bytes>2048 stage=cs).
"""

import argparse
import collections
import difflib
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

GROUPS = ("game", "library", "fspx", "bvh", "exe")
PAGE_LINES = 3000
FILTER_LINES = 2000
DIFF_MAX_LINES = 120000
TOP = re.compile(r"gpu profile top: (\w+)\s+(\S+)\s+([\d.]+) ms\s+(\d+) runs\s+\d+ cmds\s+[\d.]+ ms/run\s+(\S+)")
# A GPU timestamp pair that is wrong shows as hours of work; such a line says nothing.
MAX_MS_PER_RUN = 10000.0


def listing_dir(shaders: Path, group: str) -> Path:
    return shaders / ("dxbc" if group == "game" else group) / "disasm"


class Pack:
    """The index entries of one pack, by (group, name)."""

    def __init__(self, root: Path):
        self.root = root
        self.entries = {}
        for group in GROUPS:
            index = self.directory(group) / "index.json"
            if not index.is_file():
                continue
            with open(index, encoding="utf-8") as handle:
                for key, value in json.load(handle).items():
                    owner, name = group, key
                    if "/" in key:
                        prefix, _, rest = key.partition("/")
                        if prefix not in GROUPS:
                            continue
                        owner, name = prefix, rest
                    self.entries.setdefault((owner, name), value if isinstance(value, dict) else {})

    def directory(self, group: str) -> Path:
        return self.root if group == "game" else self.root / group

    def module(self, group: str, name: str) -> Path:
        return self.directory(group) / (name + ".spv")


def read_log(path: Path) -> dict:
    """GPU time by shader from one run log's per-window top lists: name -> [ms, runs, windows]."""
    totals = {}
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if "gpu profile top:" not in line:
                continue
            match = TOP.search(line)
            if not match:
                continue
            _, kind, ms, runs, name = match.groups()
            ms, runs = float(ms), int(runs)
            if name == "-" or kind != "dispatch" or not runs or ms / runs > MAX_MS_PER_RUN:
                continue
            entry = totals.setdefault(name, [0.0, 0, 0])
            entry[0] += ms
            entry[1] += runs
            entry[2] += 1
    return totals


class Timings:
    """Run logs are large, so each one's totals are kept in a cache file, by size and time of change."""

    def __init__(self, logs, cache: Path | None):
        self.logs = list(logs)
        self.cache = cache
        self.runs = {}
        self.pending = [path.stem for path in self.logs]
        self.lock = threading.Lock()

    def load(self):
        kept = {}
        if self.cache and self.cache.is_file():
            try:
                kept = json.loads(self.cache.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                kept = {}
        for path in self.logs:
            totals = None
            try:
                stat = path.stat()
                stamp = [stat.st_size, int(stat.st_mtime)]
                old = kept.get(str(path))
                if old and old.get("stamp") == stamp:
                    totals = old["totals"]
                else:
                    totals = read_log(path)
                    kept[str(path)] = {"stamp": stamp, "totals": totals}
            except OSError as error:
                print(f"[browser] {path}: {error}", file=sys.stderr)
            with self.lock:
                if totals is not None:
                    self.runs[path.stem] = totals
                self.pending.remove(path.stem)
        if self.cache:
            try:
                self.cache.write_text(json.dumps(kept), encoding="utf-8")
            except OSError as error:
                print(f"[browser] cache not written: {error}", file=sys.stderr)

    def of(self, group: str, name: str) -> list:
        key = f"{group}/{name}"
        with self.lock:
            return [
                {"run": run, "ms_per_run": t[key][0] / t[key][1], "ms": t[key][0], "runs": t[key][1], "windows": t[key][2]}
                for run, t in self.runs.items()
                if key in t
            ]

    def totals(self) -> dict:
        """"group/name" -> total ms over the chosen runs."""
        out = collections.Counter()
        with self.lock:
            for table in self.runs.values():
                for key, value in table.items():
                    out[key] += value[0]
        return out


def parse_query(text: str):
    words, tests = [], []
    for token in text.split():
        match = re.fullmatch(r"([A-Za-z_0-9]+)(=|>|<)(.+)", token)
        if match:
            tests.append(match.groups())
        else:
            words.append(token.lower())
    return words, tests


def matches(name: str, entry: dict, words, tests) -> bool:
    lowered = name.lower()
    if not all(word in lowered for word in words):
        return False
    for field, op, wanted in tests:
        value = entry.get(field)
        if op == "=":
            if isinstance(value, list):
                if wanted.lower() not in json.dumps(value).lower():
                    return False
            elif str(value).lower() != wanted.lower():
                return False
        else:
            try:
                number, bound = float(value), float(wanted)
            except (TypeError, ValueError):
                return False
            if not (number > bound if op == ">" else number < bound):
                return False
    return True


def read_skip(path: Path | None) -> set:
    if not path or not path.is_file():
        return set()
    return {part for part in re.split(r"[,\s]+", path.read_text(encoding="utf-8", errors="replace")) if part}


def normalise(line: str) -> str:
    """Numbered names are renumbered by any change, so a comparison looks past them: SPIR-V's %123 and %_struct_123,
    spirv-cross's _123. Names that say what they are (%uint_5, a constant) are kept, so a changed constant shows."""
    line = re.sub(r"_struct_\d+", "_struct", re.sub(r"%\d+\b", "%_", line))
    return re.sub(r"\b_\d+\b", "_", line).strip()


def compare_lines(old: list, new: list, context: int = 3) -> list:
    matcher = difflib.SequenceMatcher(None, [normalise(x) for x in old], [normalise(x) for x in new])
    out = []
    for group in matcher.get_grouped_opcodes(context):
        out.append(f"@@ other line {group[0][1] + 1}, this line {group[0][3] + 1} @@")
        for tag, i1, i2, j1, j2 in group:
            if tag == "equal":
                out.extend("  " + x for x in new[j1:j2])
                continue
            out.extend("- " + x for x in old[i1:i2])
            out.extend("+ " + x for x in new[j1:j2])
    return out


class Browser:
    def __init__(self, shaders: Path, pack: Pack, compare: Pack | None, timings: Timings, skip: set, tools: Path | None):
        self.shaders = shaders
        self.pack = pack
        self.compare = compare
        self.timings = timings
        self.skip = skip
        self.tools = tools
        self.texts = collections.OrderedDict()
        self.lock = threading.Lock()

    def tool(self, name: str) -> str:
        if self.tools:
            for candidate in (self.tools / (name + ".exe"), self.tools / name):
                if candidate.is_file():
                    return str(candidate)
        found = shutil.which(name)
        if not found:
            raise LookupError(f"{name} not found: install the Vulkan SDK or pass --spirv-tools")
        return found

    def skipped(self, group: str, name: str) -> bool:
        return name in self.skip or f"{group}/{name}" in self.skip

    def search(self, text: str, group: str, sort: str, limit: int) -> dict:
        words, tests = parse_query(text)
        totals = self.timings.totals()
        found = [
            (g, n, entry)
            for (g, n), entry in self.pack.entries.items()
            if (not group or g == group) and matches(n, entry, words, tests)
        ]
        if sort == "time":
            found.sort(key=lambda row: (-totals.get(f"{row[0]}/{row[1]}", 0.0), row[0], row[1]))
        else:
            found.sort(key=lambda row: (row[0], row[1]))
        rows = [
            {"group": g, "name": n, "stage": entry.get("stage"), "gpu_ms": totals.get(f"{g}/{n}", 0.0),
             "skipped": self.skipped(g, n)}
            for g, n, entry in found[:limit]
        ]
        with self.timings.lock:
            pending = list(self.timings.pending)
            read = list(self.timings.runs)
        return {"count": len(found), "rows": rows, "runs": read, "pending": pending}

    def known(self, group: str, name: str) -> dict:
        entry = self.pack.entries.get((group, name))
        if entry is None:
            raise KeyError(f"no shader {group}/{name} in the pack's index")
        return entry

    @staticmethod
    def file_facts(path: Path):
        if not path.is_file():
            return None
        data = path.read_bytes()
        return {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}

    def shader(self, group: str, name: str) -> dict:
        entry = self.known(group, name)
        module = self.file_facts(self.pack.module(group, name))
        listing = listing_dir(self.shaders, group) / (name + ".s")
        out = {
            "group": group, "name": name, "entry": entry, "module": module,
            "listing_bytes": listing.stat().st_size if listing.is_file() else None,
            "skipped": self.skipped(group, name), "timings": self.timings.of(group, name), "compare": None,
        }
        if self.compare:
            other = self.file_facts(self.compare.module(group, name))
            old = self.compare.entries.get((group, name), {})
            differing = sorted(k for k in set(old) | set(entry) if old.get(k) != entry.get(k))
            out["compare"] = {
                "pack": self.compare.root.name, "module": other,
                "identical": bool(other and module and other["sha256"] == module["sha256"]),
                "entry_differs": {k: {"other": old.get(k), "this": entry.get(k)} for k in differing} if other else {},
            }
        return out

    def run_tool(self, args: list) -> tuple:
        done = subprocess.run(args, capture_output=True, timeout=180)
        return done.returncode, done.stdout.decode("utf-8", "replace"), done.stderr.decode("utf-8", "replace")

    def produce(self, pack: Pack, group: str, name: str, view: str) -> list:
        if view == "listing":
            path = listing_dir(self.shaders, group) / (name + ".s")
            if not path.is_file():
                return [f"no listing at {path}"]
            return path.read_text(encoding="utf-8", errors="replace").splitlines()
        module = pack.module(group, name)
        if not module.is_file():
            return [f"no module at {module}"]
        if view == "spirv":
            code, out, err = self.run_tool([self.tool("spirv-dis"), str(module)])
        elif view == "glsl":
            code, out, err = self.run_tool([self.tool("spirv-cross"), str(module), "-V"])
        elif view == "check":
            code, out, err = self.run_tool(
                [self.tool("spirv-val"), "--target-env", "vulkan1.3", "--scalar-block-layout", str(module)])
            if code == 0:
                return ["spirv-val: valid for Vulkan 1.3"] + (out + err).splitlines()
        else:
            raise KeyError(f"unknown view {view}")
        if code:
            return [f"the tool failed (exit {code}):"] + (err or out).splitlines()[:200]
        return out.splitlines()

    def lines(self, group: str, name: str, view: str) -> list:
        key = (group, name, view)
        with self.lock:
            if key in self.texts:
                self.texts.move_to_end(key)
                return self.texts[key]
        if view.startswith("diff-"):
            if not self.compare:
                raise KeyError("no second pack: start with --compare")
            base = view[len("diff-"):]
            if base not in ("spirv", "glsl"):
                raise KeyError(f"unknown view {view}")
            new = self.produce(self.pack, group, name, base)
            old = self.produce(self.compare, group, name, base)
            if max(len(old), len(new)) > DIFF_MAX_LINES:
                result = [f"too large to compare here ({len(old)} and {len(new)} lines)"]
            else:
                result = compare_lines(old, new) or ["no difference beyond numbered names"]
        else:
            result = self.produce(self.pack, group, name, view)
        with self.lock:
            self.texts[key] = result
            while len(self.texts) > 6:
                self.texts.popitem(last=False)
        return result

    def text(self, group: str, name: str, view: str, start: int, needle: str) -> dict:
        self.known(group, name)
        lines = self.lines(group, name, view)
        if needle:
            lowered = needle.lower()
            hits = [(i + 1, line) for i, line in enumerate(lines) if lowered in line.lower()]
            return {"total": len(lines), "matched": len(hits), "lines": hits[:FILTER_LINES]}
        start = max(0, min(start, max(0, len(lines) - 1)))
        return {"total": len(lines), "start": start, "page": PAGE_LINES,
                "lines": [(i + 1, lines[i]) for i in range(start, min(len(lines), start + PAGE_LINES))]}


PAGE = r"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><title>Shader browser</title>
<style>
:root{color-scheme:light dark;--line:#8884;--hi:#4a8cff33;--mut:#888}
body{margin:0;font:14px/1.4 system-ui,sans-serif;display:flex;height:100vh}
#side{width:340px;display:flex;flex-direction:column;border-right:1px solid var(--line)}
#side form{padding:8px;display:grid;gap:6px}input,select,button{font:inherit;padding:4px 6px}
#status{padding:0 8px 6px;color:var(--mut);font-size:12px}
#list{overflow:auto;flex:1}.row{padding:3px 8px;cursor:pointer;display:flex;gap:8px;justify-content:space-between}
.row:hover,.row.on{background:var(--hi)}.row span:first-child{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.row small{color:var(--mut);white-space:nowrap}
#main{flex:1;display:flex;flex-direction:column;min-width:0}#head{padding:8px 12px;border-bottom:1px solid var(--line)}
h1{font-size:16px;margin:0 0 6px;word-break:break-all}#tabs button{margin-right:4px}#tabs button.on{background:var(--hi)}
#bar{padding:6px 12px;display:flex;gap:8px;align-items:center;flex-wrap:wrap}
#body{overflow:auto;flex:1;padding:0 12px 12px}
pre{font:12px/1.35 Consolas,monospace;margin:0;white-space:pre}.n{color:var(--mut);user-select:none}
.add{background:#2a84}.del{background:#c334}
table{border-collapse:collapse;margin:8px 0;max-width:100%}td,th{border:1px solid var(--line);padding:3px 8px;text-align:left;vertical-align:top;overflow-wrap:anywhere}td:first-child,th:first-child{white-space:nowrap}
</style></head><body>
<div id="side"><form id="f">
<input id="q" placeholder="name, wave64=true, lds_bytes>0" autocomplete="off">
<select id="group"><option value="">all groups</option><option>library</option><option>game</option><option>fspx</option><option>bvh</option><option>exe</option></select>
<select id="sort"><option value="time">most graphics card time first</option><option value="name">by name</option></select>
<button>Search</button></form><div id="status">loading</div><div id="list"></div></div>
<div id="main"><div id="head"><h1 id="title">Pick a shader</h1><div id="tabs"></div></div>
<div id="bar"></div><div id="body"></div></div>
<script>
const $=id=>document.getElementById(id);let cur=null,view="facts",info=null,seq=0;
const el=(tag,text,cls)=>{const e=document.createElement(tag);if(text!==undefined)e.textContent=text;if(cls)e.className=cls;return e};
async function get(path,params){const r=await fetch(path+"?"+new URLSearchParams(params));const j=await r.json();if(!r.ok)throw new Error(j.error||r.status);return j}
async function search(){try{const d=await get("/api/search",{q:$("q").value,group:$("group").value,sort:$("sort").value});
$("status").textContent=`${d.count} shaders${d.count>d.rows.length?", first "+d.rows.length+" shown":""}. Times from: ${d.runs.join(", ")||"no runs"}${d.pending.length?" (still reading "+d.pending.join(", ")+")":""}`;
$("list").replaceChildren(...d.rows.map(s=>{const r=el("div",undefined,"row");r.dataset.key=s.group+"/"+s.name;r.title=s.group+"/"+s.name;
r.append(el("span",s.name),el("small",(s.skipped?"skipped · ":"")+(s.gpu_ms?(s.gpu_ms/1000).toFixed(1)+" s":s.group)));
r.onclick=()=>open_(s.group,s.name);if(cur&&cur.group==s.group&&cur.name==s.name)r.classList.add("on");return r}));
if(d.pending.length)setTimeout(search,5000)}catch(e){$("status").textContent=e.message}}
async function open_(group,name){cur={group,name};location.hash=group+"/"+name;
document.querySelectorAll(".row").forEach(r=>r.classList.toggle("on",r.dataset.key==group+"/"+name));
$("title").textContent=group+" / "+name;try{info=await get("/api/shader",cur)}catch(e){$("body").textContent=e.message;return}
const names=[["facts","Facts"],["listing","Console listing"],["spirv","SPIR-V"],["glsl","Readable GLSL"],["check","Validity"]];
if(info.compare)names.push(["diff-spirv","Compare SPIR-V"],["diff-glsl","Compare GLSL"]);
$("tabs").replaceChildren(...names.map(([k,label])=>{const b=el("button",label);b.dataset.view=k;b.onclick=()=>show(k);return b}));
show(names.some(n=>n[0]==view)?view:"facts")}
function table(head,rows){const t=el("table");const h=el("tr");h.append(...head.map(x=>el("th",x)));t.append(h);
for(const row of rows){const tr=el("tr");tr.append(...row.map(x=>el("td",x)));t.append(tr)}return t}
const show_=v=>v===null||v===undefined?"-":typeof v=="object"?JSON.stringify(v):String(v);
function facts(){const i=info,out=[];
out.push(table(["what","value"],[["translated module",i.module?`${i.module.bytes.toLocaleString()} bytes, sha256 ${i.module.sha256.slice(0,16)}`:"missing"],
["console listing",i.listing_bytes===null?"missing":i.listing_bytes.toLocaleString()+" bytes"],["on the skip list",i.skipped?"yes":"no"]]));
out.push(el("h3","Graphics card time (from each run's lists of the heaviest shaders)"));
out.push(i.timings.length?table(["run","ms per run","total ms","runs counted","windows"],i.timings.map(t=>[t.run,t.ms_per_run.toFixed(3),t.ms.toFixed(0),t.runs,t.windows])):el("p","Not in any list of the chosen runs."));
if(i.compare){const c=i.compare;out.push(el("h3","Against "+c.pack));
out.push(el("p",!c.module?"not in that pack":c.identical?"the module is identical":`the module differs (${c.module.bytes.toLocaleString()} bytes there)`));
const k=Object.keys(c.entry_differs);if(k.length)out.push(table(["index field","other pack","this pack"],k.map(x=>[x,show_(c.entry_differs[x].other),show_(c.entry_differs[x].this)])))}
out.push(el("h3","Index entry"));out.push(table(["field","value"],Object.keys(i.entry).sort().map(k=>[k,show_(i.entry[k])])));
$("bar").replaceChildren();$("body").replaceChildren(...out)}
function show(k){view=k;document.querySelectorAll("#tabs button").forEach(b=>b.classList.toggle("on",b.dataset.view==k));
if(k=="facts"){seq++;return facts()}
const filter=el("input");filter.placeholder="only lines containing";const prev=el("button","Previous"),next=el("button","Next"),where=el("span");
let start=0;const load=async()=>{const mine=++seq;$("body").replaceChildren(el("p","working"));
try{const d=await get("/api/text",{...cur,view:k,start,filter:filter.value});if(mine!=seq)return;
const pre=el("pre");for(const [n,line] of d.lines){const row=el("div",undefined,k.startsWith("diff-")?(line.startsWith("+ ")?"add":line.startsWith("- ")?"del":""):"");
row.append(el("span",String(n).padStart(6)+"  ","n"),document.createTextNode(line));pre.append(row)}
$("body").replaceChildren(pre);$("body").scrollTop=0;
if(filter.value){where.textContent=`${d.matched} of ${d.total} lines match${d.matched>d.lines.length?", first "+d.lines.length+" shown":""}`;prev.disabled=next.disabled=true}
else{where.textContent=`lines ${d.start+1}-${d.start+d.lines.length} of ${d.total}`;prev.disabled=d.start==0;next.disabled=d.start+d.lines.length>=d.total;
prev.onclick=()=>{start=Math.max(0,d.start-d.page);load()};next.onclick=()=>{start=d.start+d.page;load()}}}
catch(e){if(mine==seq)$("body").replaceChildren(el("p",e.message))}};
filter.onkeydown=e=>{if(e.key=="Enter"){start=0;load()}};$("bar").replaceChildren(filter,prev,next,where);load()}
$("f").onsubmit=e=>{e.preventDefault();search()};$("group").onchange=$("sort").onchange=search;
function fromHash(){const h=decodeURIComponent(location.hash.slice(1));if(!h.includes("/"))return;const [g,...n]=h.split("/");
if(!cur||cur.group!=g||cur.name!=n.join("/"))open_(g,n.join("/"))}
window.onhashchange=fromHash;search();fromHash()
</script></body></html>
"""


def make_handler(browser: Browser):
    class Handler(BaseHTTPRequestHandler):
        def send(self, status: int, body: bytes, kind: str):
            self.send_response(status)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def reply(self, status: int, value):
            self.send(status, json.dumps(value).encode("utf-8"), "application/json")

        def do_GET(self):
            port = self.server.server_address[1]
            # Only this machine's own names: a page elsewhere must not read the shaders through a rebound name.
            if self.headers.get("Host") not in (f"127.0.0.1:{port}", f"localhost:{port}"):
                return self.reply(403, {"error": "wrong host"})
            url = urlsplit(self.path)
            query = {k: v[0] for k, v in parse_qs(url.query).items()}
            try:
                if url.path == "/":
                    return self.send(200, PAGE.encode("utf-8"), "text/html; charset=utf-8")
                if url.path == "/api/search":
                    return self.reply(200, browser.search(query.get("q", ""), query.get("group", ""),
                                                          query.get("sort", "name"), 300))
                if url.path == "/api/shader":
                    return self.reply(200, browser.shader(query.get("group", ""), query.get("name", "")))
                if url.path == "/api/text":
                    return self.reply(200, browser.text(query.get("group", ""), query.get("name", ""),
                                                        query.get("view", ""), int(query.get("start") or 0),
                                                        query.get("filter", "")))
                return self.reply(404, {"error": "no such page"})
            except KeyError as error:
                return self.reply(404, {"error": str(error.args[0])})
            except (LookupError, ValueError, OSError, subprocess.TimeoutExpired) as error:
                return self.reply(500, {"error": str(error)})

        def log_message(self, *_):
            pass

    return Handler


def build(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", required=True, type=Path, help="make_game's work folder (holds shaders/)")
    parser.add_argument("--pack", default="spirv", help="pack folder under <work>/shaders, or a path")
    parser.add_argument("--compare", help="second pack to compare against")
    parser.add_argument("--logs", type=Path, help="folder of run logs")
    parser.add_argument("--runs", help="comma list of log names without .log (default: the 3 newest in --logs)")
    parser.add_argument("--skip", type=Path, help="skip list (names separated by commas or lines)")
    parser.add_argument("--cache", type=Path, help="file for the run logs' totals (default: <work>/shader-browser.json)")
    parser.add_argument("--spirv-tools", type=Path, help="folder of spirv-dis and friends (default: the Vulkan SDK's)")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args(argv)

    shaders = args.work / "shaders"

    def pack_path(name):
        path = Path(name)
        return path if path.is_absolute() else shaders / name

    logs = []
    if args.logs:
        if args.runs:
            logs = [args.logs / (name.strip() + ".log") for name in args.runs.split(",") if name.strip()]
        else:
            logs = sorted(args.logs.glob("*.log"), key=lambda p: p.stat().st_mtime, reverse=True)[:3]
    tools = args.spirv_tools
    if not tools and os.environ.get("VULKAN_SDK"):
        tools = Path(os.environ["VULKAN_SDK"]) / "Bin"
    pack = Pack(pack_path(args.pack))
    if not pack.entries:
        parser.error(f"no index.json with shaders under {pack.root}")
    compare = Pack(pack_path(args.compare)) if args.compare else None
    timings = Timings(logs, args.cache or args.work / "shader-browser.json")
    return Browser(shaders, pack, compare, timings, read_skip(args.skip), tools), args


def main(argv=None):
    browser, args = build(argv)
    threading.Thread(target=browser.timings.load, daemon=True).start()
    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(browser))
    print(f"[browser] {len(browser.pack.entries)} shaders in {browser.pack.root.name}; open "
          f"http://127.0.0.1:{server.server_address[1]}/", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
