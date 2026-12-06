# tools/fuzz-scpt — AScript libFuzzer device

Modeled on `../AlxRun/test/fuzz`, but aimed at **this repo's engine**: one script entry, two
harnesses.

| File | Role |
|---|---|
| `run.sh` | the only entry: build the library → build the harnesses → install seeds → run the campaign |
| `fuzz_scpt.cpp` | input = source, the full `engine::exec` chain (lex/parse/emit/VM) |
| `fuzz_product.cpp` | input = source, `compile()` then execute the `.axp` product (emit encoding + codec + VM); the compile mode is the input size's parity, so embed import inlining is covered too |
| `fuzz_common.h` | engine lifetime, the three deterministic natives, and the instruction budget |
| `scpt.dict` | AScript dictionary; mutations land on syntax instead of noise |
| `seeds/` | authored seeds (control flow, containers, closures, exceptions, reflection, import, by-reference, boundary pins) |

## Usage

```bash
tools/fuzz-scpt/run.sh [--merge] [workers] [seconds]
```

- `workers`: concurrent harness processes (slot-pool size), default `nproc`; may exceed the core
  count, which only oversubscribes.
- `seconds`: fuzzing wall clock for the **whole campaign**, split evenly across targets; **each
  target's share is spent in full** — a dead slot is refilled at once until the deadline.
- `tools/fuzz-scpt/run.sh 4 600` = 4 slots, 10 minutes, 5 minutes per target.
- `tools/fuzz-scpt/run.sh --merge`: compact the corpora only (see below), no campaign.

## How a run is structured

Each target gets a fixed slot pool: `WORKERS` supervisors, one harness process each; when a
process dies (oom / timeout / the backstop timeout) a new one starts immediately, so the pool never
shrinks and the corpus survives (a fresh process replays it). **A crash artifact stops the whole
campaign** (exit 1) — that is the finding; oom and timeout are only counted.

The harness carries a **per-input instruction budget** (`hook_event::exec`): one callback every
`ALX_FUZZ_HOOK_INTERVAL` checkpoints, and returning false once the callback count reaches
`ALX_FUZZ_HOOK_BUDGET` gives `InterruptedError` (a script cannot catch it). A script-level infinite
loop therefore takes the normal error path and never costs a worker; `-timeout=20` remains only as
the backstop for a blocked native or a hung engine. Zero on either variable turns the budget off.
The cost: with the hook installed the VM runs its slow dispatch path, measured at about 2x.

Only source produces a conforming product, so there is no byte-level product target: the product
harness runs the decode chain on every compile, and a malformed product is a contract violation,
not a library defect.

The corpus is a union accumulated across campaigns, so the initial replay grows run after run.
Compaction runs every unit through `-merge=1` and keeps a coverage-equivalent subset; the old set
moves to `corpus-archive/` and is **never deleted**. It is a single process (minutes to an hour,
depending on unit count), so it is a maintenance step after a long run, not part of every campaign;
startup prints a hint once the corpus exceeds `ALX_FUZZ_MERGE_HINT` (default 10000).

Environment:

| Variable | Default | Meaning |
|---|---|---|
| `ALX_FUZZ_OUT` | `<build>/cache` | root for seeds / corpus / artifacts |
| `ALX_FUZZ_REPORT` | `<build>/report` | full output of each run (tee, timestamped) |
| `ALX_FUZZ_BUILD` | `<repo>/build-fuzz` | build tree; **created when missing** |
| `ALX_FUZZ_TARGETS` | `scpt product` | a subset is allowed, e.g. only `scpt` |
| `ALX_FUZZ_RSS` | `1024` | MB cap per worker (process level; exceeding it kills the process and the slot refills) |
| `ALX_FUZZ_MAX_STACK` | `256` | call frames before `StackError`; 0 = unlimited. Lower than the engine's 1024 because ASan's per-frame stack overflows the 8 MB harness stack before the limit is reached |
| `ALX_FUZZ_MAX_VECFILL` | `1048576` | vec/lst fill element cap (`ResourceError` past it); 0 = unlimited. A finite cap keeps a fill away from the ASan allocation abort |
| `ALX_FUZZ_HOOK_INTERVAL` | `65536` | checkpoints between two hook callbacks; 0 = budget off |
| `ALX_FUZZ_HOOK_BUDGET` | `256` | callback count that interrupts (≈ 16M bytecode instructions); 0 = budget off |

Both output paths are printed at the start, at the end, and whenever the run cannot continue (the
`EXIT` trap handles failures, Ctrl-C included).

## Outputs and grading

Everything lands under `build-fuzz/` by default (disk-backed, survives a reboot): `cache/` is the
campaign's memory, `report/` holds each run's full output (stdout and stderr teed; the file name
carries the time, so nothing is overwritten).

```
$OUT/                       # default <build>/cache
├── home/                   # ALX_FUZZ_HOME: fuzz_init.axc + fuzz_cycle_{a,b}.axc
├── seeds/                  # rebuilt from the repo every run; never fed back
├── corpus-scpt/            # kept across runs: the campaign's memory
├── corpus-product/
├── corpus-archive/         # old corpora before compaction (timestamped, never deleted)
├── artifacts/              # crash-* / timeout-* / oom-* / slow-unit-*
├── rejected/               # seeds that failed the vet (cleared at the start of every run)
├── fuzz-<n>.log            # each slot's raw harness output (appended across restarts)
└── .campaign-start / .phase-<target> / .slot-*.done / .stop / .fatal

<build>/report/fuzz-<YYYYmmdd-HHMMSS>.log   # the run's report (all of run.sh's stdout and stderr)
```

- **crash** (an ASan/UBSan report) → a finding; the campaign stops at once (exit 1); reproduce with
  `alxscpt_<target>_fuzz <artifact>`.
- **timeout** → only a blocked native or a hung engine (a script-level loop is cut by the
  instruction budget); not a memory-safety finding.
- **oom** → the process-level RSS cap was hit (a long ASan run reaches it through allocator
  high-water too); the slot refills at once. Not a library defect, but watch for systemic growth.
- Exit status: `0` no crash; `1` crash found; `2` the harness died within 5 s of start five times in
  a row (the device itself is broken).

## natives

Only three deterministic, side-effect-free functions are registered, aimed at the host bridge:

- `$fz_echo(a...)`: returns the arguments as one `vec` (every kind crosses the native boundary).
- `$fz_mut(a...)`: `+1` on every numeric argument, written through `fwrap::operator[]` — a bare
  variable name must write back by reference (the review-2 N1 contract surface; `seed-byref.axc`
  covers the one-argument fast path, the nine-argument spill, and spread).
- `$fz_raise(msg)`: raises a script exception from the native side.

The CLI's `$fread/$fwrite/$exec` are **not registered**: an unattended campaign must not write
files or spawn subprocesses. `import`/`link` are the language's own entry points and still resolve
by the lang.md rules (absolute paths looked up directly, CWD as the fallback), so the campaign runs
under an empty scratch home with the repo root as cwd; this is not a security boundary, only
side-effect avoidance.

## Seeds and historical crashes

Seeds = `example/Scpt/{demo.axc,test/**/*.axc}` + `doc/scpt/vm/review{,-2}/probes/**/*.axc` (when
present) + `tools/fuzz-scpt/seeds/`. Every seed is vetted first, `WORKERS` at a time (25 s, RSS
cap); one that crashes or OOMs is **moved out of seeds and named** (otherwise the initial replay
would feed it forever), while a loop one goes to the instruction budget and is not excluded.

`seeds/seed-i3-compound-assign.axc` is historical crash **I-3**: `s-=` null-dereferenced the parser
(found by AlxRun `40b244a`, fixed in AlxLib). On this branch it is a clean `ParseError`; the input
is kept as a regression pin.

`regressions/` (optional) holds "known bugs that still crash", one file per issue: every `run.sh`
names them as still crashing (keep) or **no longer crashing** (delete the file, close the issue).
They are kept out of `seeds/`, which would otherwise blow up a worker on the first pass.

## Notes

- **No `-fork`**: the clang 23 prebuilt libFuzzer runtime null-derefs in `GlobalEnv`
  (`secondsSinceProcessStartUp()`) after a fork-mode merge job, the same triage as AlxRun
  2026-11-02; reproduced here. run.sh's slot pool refills by itself: the same process isolation as
  fork; oom/timeout refill and continue, a crash stops.
- Fuzz build output goes to `build-fuzz/` (`.gitignore`'s `build*/`) and never touches `bin/`; it is
  an ASan library, and mixing it into `bin/` would poison the next normal link.
- `build-fuzz/alxlib` is recreated whole only when the toolchain or the sanitizer flags change;
  otherwise it is incremental. The library's cached version variables play no part.
- The first run takes minutes (a full clang+ASan build); later runs are incremental.
