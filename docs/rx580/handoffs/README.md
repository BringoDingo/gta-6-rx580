# docs/rx580/handoffs

Handoff notes: what one lead or session leaves for the next when the work changes hands. Each says where things
stand and what to do next at that date. For the current state read [STATUS.txt](../STATUS.txt); for the evidence,
[RUN_LOG.md](../RUN_LOG.md). A handoff is a snapshot and is not updated afterwards.

| File | Date | From |
| --- | --- | --- |
| [HANDOFF_full_2026-12-02.md](HANDOFF_full_2026-12-02.md) | 2026-12-02, late evening | lead, full history to 12-02 |
| [HANDOFF_full_2026-12-03.md](HANDOFF_full_2026-12-03.md) | 2026-12-03, afternoon | lead |
| [HANDOFF_2026-12-03.md](HANDOFF_2026-12-03.md) | 2026-12-03, night | lead |
| [HANDOFF_team-lead_2026-12-05.md](HANDOFF_team-lead_2026-12-05.md) | 2026-12-05 | lead, for the team lead |
| [HANDOFF_team-lead_2026-12-07.md](HANDOFF_team-lead_2026-12-07.md) | 2026-12-07 | team lead, for the next one |

The files from 12-02, 12-03 afternoon, 12-05 and 12-07 are public versions of private handoffs, written on 2026-12-09:
local paths, per-executable addresses, launch scripts, names and details of the test PC were taken out. Their later
notes in parentheses say what became of a lead.

## Adding one

- Name it `HANDOFF_<role>_<yyyy-mm-dd>.md` (for example `HANDOFF_team-lead_2026-12-09.md`) and add a row above.
- Only the public version goes here. It must hold **no game data or anything derived from the game, no per-executable
  addresses (RVAs, watchdog kick or state addresses), no local paths, no local run scripts, and no names or contact
  details**. Point to RUN_LOG.md, STATUS.txt and ARCHITECTURE.md by name instead of copying their content.
- A handoff that needs any of the above stays off the repository, on the test machine. Write a public version next to
  it if the next person should find it here.
- Before committing, search the file for `:\`, `0x`, `.exe+` and `RVA`.
