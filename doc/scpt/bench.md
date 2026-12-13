# Script Benchmark — Maintenance Rules (v5)

Pre-v5 (1.x–2.1.0, weights v1–v4) history is archived in [bench.old.md](bench.old.md).

## Test environment

- **Compiler**: g++ C++17 `-O3 -march=native` (library and bench must use the same compiler and options: `CXX=g++ OPT=3 STD=17 ./tools/script_bench_run.sh -f`)
- **CPU**: i3-1315U (Raptor Lake, 2P+4E)
- **OS**: Arch Linux

## Method

- **Interpreter only**: `compile()` once (not timed), `reset()` (not timed), `exec(compiled bytes)` sampled — no lexing/parsing and no engine state reset. Every `exec()` call deserializes the `.axp` and checks its SHA-256; iteration counts are scaled so each script sample runs in the multi-millisecond range and native samples stay well above timer/rounding noise.
- **Post-build settle**: `sleep 5` after build before running (built into `tools/script_bench_run.sh`).
- **Two-level round sampling**: 5 rounds by default (`--rounds M`), 3s sleep between rounds; each round takes 5 samples per case (IQR mean), then IQR mean across rounds; GEOMEAN is computed last.
- **Verification**: every case verifies its script return value against the native implementation (or known constant); mismatches report `MISMATCH`.
- **Anti-optimisation**: volatile loop bounds, `noinline` helpers, volatile function pointers for bare call comparisons, and inline asm barriers prevent the C++ compiler from folding or eliminating native work.
- **Weighted GEOMEAN (v5)**: `exp(Σ wᵢ·ln rᵢ / Σ wᵢ)` reported as `total/scn/micro`:
  - **Scenarios (50%)**: 5 end-to-end tasks combining script-layer algorithms/control flow (including `&arr` reference parameter passing in `scn_qsort`) with AScript-style lightweight C++ `$extend` primitives (`str_*`, `map_*`, `math_*`, `hash_crc32c`) while using kernel syntax for built-in container operations (`v[null]`, `v[null] = x`, `remove v[-1]`, `b[i]`, `m[k]`).
  - **Micros (50%)**: 15 single-dimension benchmarks covering bridge calls (0-arg, value, bare-name `fwrap::ref()`), script calls (`def`, `def &x`, `.ncall`, tail recursion), arithmetic/recursion, and containers/strings.

**Usage weights (v5)**:

| Scenario (50%) | Weight | | Micro (50%) | Weight |
|---|---:|-|---|---:|
| `scn_kv_log` | 10% | | `ex_call0` | 3% |
| `scn_rule_score` | 10% | | `ex_echo` | 4% |
| `scn_grid_sim` | 10% | | `ex_ref` | 4% |
| `scn_qsort` | 10% | | `func_call` | 4% |
| `scn_pkt_fsm` | 10% | | `func_ref` | 4% |
| | | | `ncall` | 4% |
| | | | `fib_tail` | 3% |
| | | | `int_loop` | 4% |
| | | | `float_arith` | 4% |
| | | | `fib(28)` | 2% |
| | | | `vec_access` | 3% |
| | | | `foreach` | 3% |
| | | | `map_access` | 4% |
| | | | `dot_access` | 2% |
| | | | `string_concat` | 2% |

## Maintenance rules

1. **After every bench run**, transcribe the emitted CSV line into one row of the results table; the primary key is the version read from `CMakeLists.txt` at that commit.
2. CSV line format: `date,commit,total/scn/micro,<per-case S/N>` — each cell holds raw `script/native` values (us).
3. Old rows are **never deleted or modified** — append only.
4. The results table holds **results only**, one run per row; analysis and conclusions do not go into it.
5. Any change to bench code or engine requires a re-run and a new row.
6. Runs must match the Test environment standard (`g++ -O3 -march=native`); note any deviation next to the version.

## Results table

**Units**: each cell is `script/native` (us); `GEOMEAN` is `total/scn/micro` weighted ratio.

| version | GEOMEAN | scn_kv_log | scn_rule_score | scn_grid_sim | scn_qsort | scn_pkt_fsm | ex_call0 | ex_echo | ex_ref | func_call | func_ref | ncall | fib_tail | int_loop | float_arith | fib(28) | vec_access | foreach | map_access | dot_access | string_concat |
|---------|---------|------------|----------------|--------------|-----------|-------------|----------|---------|--------|-----------|----------|-------|----------|----------|-------------|---------|------------|---------|------------|------------|---------------|
| 2.1.4 (f094e2c+ref) | 36.2/40.5/32.3 | 4666/604 | 2945/45 | 4452/37 | 3333/313 | 4460/27 | 1582/90 | 2905/94 | 6025/305 | 3884/96 | 5690/176 | 3984/94 | 3272/28 | 4555/104 | 2584/83 | 35853/610 | 3106/21 | 2369/20 | 2130/273 | 2112/811 | 1169/94 |
| 2.2.0 | 37.4/41.0/34.0 | 4386/585 | 3013/46 | 4783/38 | 3550/311 | 4449/27 | 1643/96 | 3241/95 | 6122/309 | 4014/95 | 6105/173 | 4335/96 | 3176/29 | 4868/105 | 2874/82 | 36829/607 | 3440/21 | 2596/20 | 2243/275 | 2272/808 | 1166/94 |
