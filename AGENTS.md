# nct6687-vrm

NCT6687 eSIO VRM telemetry overlay for distro `nct6687d` (kernel C hot path, POSIX C port helper, Python 3 overlay/persist CLI & tests).

**Before any work, read `/home/cameron/Documents/Ai-Tools/t3code/Main/AGENTS.md`** (host/root rules, `pkexec` policy, how I read) and **`CONTEXT.md`** (canonical domain terms). Check `docs/PROTOCOL.md` and `docs/RESEARCH-architecture-constraints.md` before changing eSIO/PMBus protocol or overlay mechanics.

## Perf & audit method

**Before perf work or audits, use the `optimize` skill** (`~/.agents/skills/optimize/SKILL.md` + `NATIVE-TOOLS.md`). Reference checklists: `~/Documents/Books/Code/notes/perf-notes.md` (index-first, especially `driver-api/`).

- **Live metric:** read `vrm_busy_ns` (`ns / samples` = CPU ns per refresh, excluding `usleep_range`) before and after; compare lite vs full samples and `vrm_fast=1` state explicitly.
- **Cross-project invariant:** before changing sysfs attribute names, units, or eSIO port usage, `rg` `/home/cameron/Documents/git/hwinfo-clone/app/crates` to prove no breakage or bus conflict.
- **Second-pass audit checklist:** verify `EC_io_lock` / `nct_vrm_session_lock` ordering, cross-lock `READ_ONCE`/`WRITE_ONCE`, S3 suspend/resume cache staleness, probe ordering, failed-sample timestamp handling, and lite/full refresh cadence.

## Verification gates

- `pytest -q` and `ruff check .`
- Kernel compile check in a temp directory against the running kernel headers (no root required; `--verify-compile` mutates/needs root — hand to user per `Main/AGENTS.md`).
- Add a regression test for every bugfix or optimization invariant.
