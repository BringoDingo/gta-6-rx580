#!/usr/bin/env python3
"""Tests of shader_browser.py on a made-up work folder: python tools/rx580/test_shader_browser.py"""

import json
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import shader_browser as sb  # noqa: E402


def top(kind, ms, runs, name):
    return f"[rt] gpu profile top: direct  {kind:<8} {ms:>12.1f} ms {runs:>7} runs {runs:>8} cmds {ms / runs:>8.3f} ms/run  {name}\n"


def make_work(root: Path):
    for name, entries in (("one", {"lib_cs_1": {"stage": "cs", "wave64": True, "lds_bytes": 4096},
                                   "lib_cs_2": {"stage": "cs", "wave64": False, "lds_bytes": 0}}),
                          ("two", {"lib_cs_1": {"stage": "cs", "wave64": False, "lds_bytes": 4096}})):
        folder = root / "shaders" / name / "library"
        folder.mkdir(parents=True)
        (folder / "index.json").write_text(json.dumps(entries), encoding="utf-8")
        for key in entries:
            (folder / (key + ".spv")).write_bytes((name + key).encode())
    (root / "shaders" / "one" / "index.json").write_text(json.dumps({"!Game_shader": {"stage": "ps"}}), encoding="utf-8")
    listing = root / "shaders" / "library" / "disasm"
    listing.mkdir(parents=True)
    (listing / "lib_cs_1.s").write_text("".join(f"v_mov_b32 v{i}, {i}\n" for i in range(4000)) + "s_endpgm\n",
                                        encoding="utf-8")
    (root / "run1.log").write_text(
        top("dispatch", 30.0, 10, "library/lib_cs_1") + top("dispatch", 10.0, 10, "library/lib_cs_1")
        + top("dispatch", 999999999.0, 1, "library/lib_cs_2") + top("draw", 50.0, 5, "-")
        + top("dispatch", 5.0, 1, "library/lib_cs_2") + "unrelated\n", encoding="utf-8")
    (root / "skip.txt").write_text("lib_cs_2,lib_cs_9\n", encoding="utf-8")


class BrowserTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory()
        root = Path(cls.folder.name)
        make_work(root)
        cls.browser, _ = sb.build(["--work", str(root), "--pack", "one", "--compare", "two", "--logs", str(root),
                                   "--runs", "run1", "--skip", str(root / "skip.txt")])
        cls.browser.timings.load()
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), sb.make_handler(cls.browser))
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.base = f"http://127.0.0.1:{cls.server.server_address[1]}"
        cls.root = root

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.folder.cleanup()

    def get(self, path, host=None):
        request = urllib.request.Request(self.base + path, headers={"Host": host} if host else {})
        try:
            with urllib.request.urlopen(request, timeout=20) as reply:
                return reply.status, json.loads(reply.read())
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read())

    def test_search_orders_by_time_and_filters_on_facts(self):
        _, found = self.get("/api/search?sort=time")
        self.assertEqual([r["name"] for r in found["rows"]], ["lib_cs_1", "lib_cs_2", "!Game_shader"])
        self.assertEqual(found["rows"][0]["gpu_ms"], 40.0)
        self.assertTrue(found["rows"][1]["skipped"])
        _, found = self.get("/api/search?q=wave64%3Dtrue+lds_bytes%3E2048")
        self.assertEqual([r["name"] for r in found["rows"]], ["lib_cs_1"])
        _, found = self.get("/api/search?q=game&group=game")
        self.assertEqual(found["count"], 1)

    def test_a_wrong_timestamp_is_left_out(self):
        _, shader = self.get("/api/shader?group=library&name=lib_cs_2")
        self.assertEqual(shader["timings"][0]["ms"], 5.0)

    def test_shader_facts_and_comparison(self):
        _, shader = self.get("/api/shader?group=library&name=lib_cs_1")
        self.assertEqual(shader["timings"][0]["ms_per_run"], 2.0)
        self.assertFalse(shader["compare"]["identical"])
        self.assertEqual(shader["compare"]["entry_differs"], {"wave64": {"other": False, "this": True}})

    def test_listing_is_paged_and_filtered(self):
        _, page = self.get("/api/text?group=library&name=lib_cs_1&view=listing")
        self.assertEqual((page["total"], len(page["lines"])), (4001, sb.PAGE_LINES))
        _, page = self.get("/api/text?group=library&name=lib_cs_1&view=listing&start=3000")
        self.assertEqual(page["lines"][0][0], 3001)
        _, page = self.get("/api/text?group=library&name=lib_cs_1&view=listing&filter=ENDPGM")
        self.assertEqual((page["matched"], page["lines"][0]), (1, [4001, "s_endpgm"]))

    def test_only_indexed_names_and_this_host(self):
        status, _ = self.get("/api/text?group=library&name=..%2F..%2Fskip&view=listing")
        self.assertEqual(status, 404)
        status, _ = self.get("/api/search", host="elsewhere.example")
        self.assertEqual(status, 403)

    def test_comparison_looks_past_numbered_names(self):
        self.assertEqual(sb.compare_lines(["%1 = OpIAdd %uint %2 %uint_5"], ["%7 = OpIAdd %uint %8 %uint_5"]), [])
        self.assertEqual(sb.compare_lines(["uint _12 = _7 + 5u;"], ["uint _90 = _81 + 5u;"]), [])
        changed = sb.compare_lines(["%1 = OpIAdd %uint %2 %uint_5"], ["%1 = OpIAdd %uint %2 %uint_6"])
        self.assertEqual(changed[1:], ["- %1 = OpIAdd %uint %2 %uint_5", "+ %1 = OpIAdd %uint %2 %uint_6"])
        self.assertEqual(sb.compare_lines(["OpDecorate %_struct_23 Block"], ["OpDecorate %_struct_24 Block"]), [])
        self.assertTrue(sb.compare_lines(["a = _1 - 2;"], ["a = _1 + 2;"]))

    def test_run_totals_are_cached(self):
        kept = json.loads((self.root / "shader-browser.json").read_text(encoding="utf-8"))
        self.assertIn(str(self.root / "run1.log"), kept)


if __name__ == "__main__":
    unittest.main()
