#!/bin/bash
# Copyright (c) 2026 AlexisVon
# SPDX-License-Identifier: MIT

# tools/fuzz-scpt/run.sh [--merge] [workers] [seconds] -- build and run the AScript libFuzzer
# harnesses; --merge compacts the campaign corpora and exits.
#
# Two harnesses come out of one build: fuzz_scpt (source -> exec) and fuzz_product
# (source -> compile -> exec the product, so the emitter and the .axp codec are covered too;
# the compile mode is picked from the input, embed included). Only source produces a
# conforming product, so the byte-level decoder is not a fuzz target of its own.
# The library they link is built here with clang + ASan/UBSan + fuzzer-no-link into
# <repo>/build-fuzz (created on first use); campaign state -- seeds, corpus, artifacts -- goes
# to <build>/cache by default, and the run's full output to <build>/report/fuzz-<time>.log.
# Both paths are printed at start and end, and again if the script cannot run.
#
# A target is fuzzed by a pool of slots, one harness process each, for the target's whole time
# budget; a slot whose process dies starts a fresh process immediately, so the pool keeps its
# size and the budget is actually spent. The harness carries a per-input instruction budget
# (hook_event::exec), so a script-level infinite loop ends as InterruptedError inside the
# process instead of costing a worker. Exit status: 0 clean, 1 crash artifact found (the
# campaign stops there), 2 the harness cannot run at all; oom and timeout are not failures.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: tools/fuzz-scpt/run.sh [--merge] [workers] [seconds]

  --merge   compact each target's corpus to a coverage-equivalent subset, then exit
  workers   concurrent harness processes (default: nproc; may exceed the core count)
  seconds   fuzzing wall clock for the whole campaign, split between the targets
            (default 1800); each target's share is spent in full

env:
  ALX_FUZZ_OUT         campaign state root (default <build>/cache)
  ALX_FUZZ_REPORT      run report directory (default <build>/report)
  ALX_FUZZ_BUILD       build tree (default <repo>/build-fuzz)
  ALX_FUZZ_TARGETS     "scpt product" (default) or a subset
  ALX_FUZZ_RSS         MB per worker (default 1024)
  ALX_FUZZ_MERGE_RSS   MB for a merge pass (default 8192)
  ALX_FUZZ_MERGE_HINT  unit count that triggers the "compact it" hint (default 10000)
  ALX_FUZZ_MAX_STACK   call frames before StackError (default 256; 0 = unlimited)
                       lower than the engine's 1024 because ASan's frames overflow the
                       8 MB harness stack before the engine's own limit is reached
  ALX_FUZZ_MAX_VECFILL vec/lst fill element cap (default 1048576; 0 = unlimited)

targets:
  scpt      input is source, run by engine::exec
  product   input is source, compiled and run from the .axp product

exit status: 0 clean; 1 a crash artifact was found (the campaign stops there);
2 the harness cannot run at all. oom and timeout artifacts are counted, not failures.
EOF
}

MERGE=0
if [ "${1:-}" = "-m" ] || [ "${1:-}" = "--merge" ]; then
    MERGE=1
    shift
fi
if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
    usage
    exit 0
fi

WORKERS=${1:-$(nproc)}
SECONDS_TO_RUN=${2:-1800}
case "$WORKERS" in '' | *[!0-9]*) echo "workers must be a positive integer" >&2; exit 2 ;; esac
case "$SECONDS_TO_RUN" in '' | *[!0-9]*) echo "seconds must be a positive integer" >&2; exit 2 ;; esac
[ "$WORKERS" -gt 0 ] || { echo "workers must be a positive integer" >&2; exit 2; }
[ "$SECONDS_TO_RUN" -gt 0 ] || { echo "seconds must be a positive integer" >&2; exit 2; }

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${ALX_FUZZ_BUILD:-$ROOT/build-fuzz}
OUT=${ALX_FUZZ_OUT:-$BUILD/cache}
REPORT_DIR=${ALX_FUZZ_REPORT:-$BUILD/report}
CC=${CC:-clang}
CXX=${CXX:-clang++}
RSS_MB=${ALX_FUZZ_RSS:-1024}
MERGE_RSS=${ALX_FUZZ_MERGE_RSS:-8192}
MERGE_HINT=${ALX_FUZZ_MERGE_HINT:-10000}
MAX_STACK=${ALX_FUZZ_MAX_STACK:-256}
export ALX_FUZZ_MAX_STACK=$MAX_STACK
MAX_VECFILL=${ALX_FUZZ_MAX_VECFILL:-1048576}
export ALX_FUZZ_MAX_VECFILL=$MAX_VECFILL
TARGETS=${ALX_FUZZ_TARGETS:-scpt product}
FUZZ_CXX_FLAGS="-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -O1 -g"

trap 'rc=$?; if [ "$rc" -ne 0 ] && [ -n "${OUT:-}" ]; then echo "== fuzz output kept at: $OUT (rc=$rc)" >&2; fi; if [ "$rc" -ne 0 ] && [ -n "${REPORT:-}" ]; then echo "== report: $REPORT" >&2; fi' EXIT

die() {
    echo "!! $*" >&2
    exit 1
}

corpus_units() { find "$1" -maxdepth 1 -type f 2>/dev/null | wc -l; }

count_new() { find "$OUT/artifacts" -maxdepth 1 -type f -name "$1" -newer "$2" 2>/dev/null | wc -l; }

for t in $TARGETS; do
    case "$t" in
    scpt | product) ;;
    *) die "unknown target '$t' (want scpt, product)" ;;
    esac
done

command -v "$CC" >/dev/null 2>&1 || die "compiler not found: $CC"
command -v "$CXX" >/dev/null 2>&1 || die "compiler not found: $CXX"
command -v cmake >/dev/null 2>&1 || die "cmake not found"

if [ ! -d "$BUILD" ]; then
    echo "== creating build tree: $BUILD"
    mkdir -p "$BUILD"
fi
mkdir -p "$OUT/artifacts" "$OUT/home" "$REPORT_DIR"
REPORT=$REPORT_DIR/fuzz-$(date +%Y%m%d-%H%M%S).log
exec > >(tee "$REPORT") 2>&1
echo "== build:  $BUILD"
echo "== output: $OUT"
echo "== report: $REPORT"

# Scratch home for import resolution: a fuzzed script that imports these names loads real
# modules -- a plain dependency, and a cycle for the circular-import path.
cat >"$OUT/home/fuzz_init.axc" <<'EOF'
def fuzz_ping(x) { return x + 1; }
var fuzz_seed = 7;
EOF
cat >"$OUT/home/fuzz_cycle_a.axc" <<'EOF'
import "fuzz_cycle_b.axc" as b;
var cycle_a = 1;
EOF
cat >"$OUT/home/fuzz_cycle_b.axc" <<'EOF'
import "fuzz_cycle_a.axc" as a;
var cycle_b = 2;
EOF
export ALX_FUZZ_HOME="$OUT/home"

ALXLIB_BUILD=$BUILD/alxlib
ALXLIB_BIN=$ALXLIB_BUILD/bin
ALXLIB_LIB=$ALXLIB_BIN/libalxlib.a
STAMP=$ALXLIB_BUILD/.fuzz-toolchain
WANT="$CC|$CXX|$("$CXX" --version 2>/dev/null | head -1)|$FUZZ_CXX_FLAGS"
if [ -d "$ALXLIB_BUILD" ] && [ "$(cat "$STAMP" 2>/dev/null || true)" != "$WANT" ]; then
    echo "== toolchain or flags changed -- recreating $ALXLIB_BUILD"
    rm -rf "$ALXLIB_BUILD"
fi

echo "== AlxLib: clang + asan/ubsan (first run takes minutes; later runs are incremental)"
cmake -S "$ROOT" -B "$ALXLIB_BUILD" \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_C_FLAGS="$FUZZ_CXX_FLAGS" -DCMAKE_CXX_FLAGS="$FUZZ_CXX_FLAGS" \
    -DALXLIB_BIN_DIR="$ALXLIB_BIN" \
    -DALXLIB_STATIC=ON -DALXCOMM_TLS=ON -DALXLIB_OPT_LEVEL=1 \
    -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF
cmake --build "$ALXLIB_BUILD" -j7
[ -f "$ALXLIB_LIB" ] || die "no archive at $ALXLIB_LIB -- the build went somewhere else"
printf '%s\n' "$WANT" >"$STAMP"

HARNESS_BUILD=$BUILD/harness
mkdir -p "$HARNESS_BUILD"
INCLUDES=(-I"$ROOT/include" -I"$ROOT/include/alxbase" -I"$ROOT/include/alxcore" -I"$ROOT/include/alxscpt")
HARNESS_FLAGS=(-std=c++17 -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -O1 -g)
for t in $TARGETS; do
    src=$ROOT/tools/fuzz-scpt/fuzz_$t.cpp
    [ -f "$src" ] || die "missing harness source: $src"
    echo "== harness: alxscpt_${t}_fuzz"
    "$CXX" "${HARNESS_FLAGS[@]}" "${INCLUDES[@]}" "$src" "$ALXLIB_LIB" -lpthread -ldl -lm \
        -o "$HARNESS_BUILD/alxscpt_${t}_fuzz" || die "harness build failed: $t"
done

# --merge: a campaign's corpus is a union across workers and runs, so it keeps units the fuzzer's
# own working set has already deduped. Every unit goes through one process, so this is a
# run-after-a-long-campaign chore (minutes to an hour), never part of a normal run; the old set
# is archived, never deleted. A swap only happens if the merge exits 0.
if [ "$MERGE" = 1 ]; then
    mkdir -p "$OUT/corpus-archive"
    for t in $TARGETS; do
        harness=$HARNESS_BUILD/alxscpt_${t}_fuzz
        [ -x "$harness" ] || die "missing harness: $harness"
        corpus=$OUT/corpus-$t
        if [ ! -d "$corpus" ]; then
            echo "== $t: no corpus yet -- nothing to merge"
            continue
        fi
        before=$(corpus_units "$corpus")
        [ "$before" -gt 0 ] || { echo "== $t: corpus is empty -- nothing to merge"; continue; }
        merged=$OUT/corpus-$t-merged
        rm -rf "$merged"
        mkdir -p "$merged"
        echo "== merging $t: $before units (single process; minutes to an hour)"
        (cd "$OUT" && "$harness" -merge=1 -rss_limit_mb="$MERGE_RSS" -timeout=20 "$merged" "$corpus")
        after=$(corpus_units "$merged")
        [ "$after" -gt 0 ] || die "merge produced 0 units for $t -- keeping the old corpus"
        archive=$OUT/corpus-archive/$(date +%Y%m%d-%H%M%S)-$t-$before
        mv "$corpus" "$archive"
        mv "$merged" "$corpus"
        echo "== $t corpus: $before -> $after units (old set archived at $archive)"
    done
    echo "== fuzz output: $OUT"
    exit 0
fi

# Seeds are rebuilt from the repo every run (a stale seed would outlive its source); the fuzzer's
# own additions stay in the corpus, never here.
SEEDS=$OUT/seeds
rm -rf "$SEEDS"
mkdir -p "$SEEDS"
seed_n=0
copy_seed() {
    [ -f "$1" ] || return 0
    seed_n=$((seed_n + 1))
    cp "$1" "$SEEDS/$(printf '%04d' "$seed_n")-$(basename "$1")"
}
copy_seed "$ROOT/example/Scpt/demo.axc"
while IFS= read -r f; do
    copy_seed "$f"
done < <(
    find "$ROOT/example/Scpt/test" "$ROOT/example/Scpt/syntax" \
        "$ROOT/doc/scpt/vm/review/probes" "$ROOT/doc/scpt/vm/review-2/probes" \
        "$ROOT/tools/fuzz-scpt/seeds" \
        -type f -name '*.axc' 2>/dev/null | sort
)
echo "== seeds: $seed_n from the repo + authored"

MARKER=$OUT/.campaign-start
touch "$MARKER"

# rejected/ describes this run only: seeds are rebuilt from the repo each time anyway.
rm -rf "$OUT/rejected"
mkdir -p "$OUT/rejected"

# Vet every seed once, WORKERS at a time: a seed that crashes or OOMs the harness is moved out
# of $SEEDS (the campaign would otherwise re-feed it forever), and a script loop one is fine --
# the harness's instruction budget ends it as InterruptedError.
vet_target() {
    local t=$1 harness=$2
    local rejected=$OUT/rejected results kept=0 bad=0 f name running=0 p
    mkdir -p "$rejected"
    results=$(mktemp -d "$OUT/.vet.XXXXXX")
    local -a seeds=()
    local -a vpids=()
    for f in "$SEEDS"/*.axc; do
        [ -f "$f" ] || continue
        seeds+=("$f")
    done
    local total=${#seeds[@]}
    for f in "${seeds[@]}"; do
        (
            if ! ( cd "$ROOT" && ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}hard_rss_limit_mb=$RSS_MB" \
                timeout 25 "$harness" "$f" -artifact_prefix="$OUT/artifacts/" >/dev/null 2>&1 ); then
                : >"$results/$(basename "$f").reject"
            fi
        ) &
        vpids+=($!)
        running=$((running + 1))
        if [ "$running" -ge "$WORKERS" ]; then
            wait -n 2>/dev/null || true
            running=$((running - 1))
        fi
    done
    for p in "${vpids[@]}"; do wait "$p" 2>/dev/null || true; done
    for f in "$results"/*.reject; do
        [ -f "$f" ] || continue
        name=$(basename "$f" .reject)
        if [ -f "$SEEDS/$name" ]; then
            mv "$SEEDS/$name" "$rejected/$name"
            echo "-- $t seed $name: crashes/OOMs under the harness -- excluded (grade it before calling it a bug)"
            bad=$((bad + 1))
        fi
    done
    rm -rf "$results"
    kept=$((total - bad))
    echo "== $t seeds vetted in: $kept/$total"
}

# Known bugs this device already carries, one file per issue: a file that no longer crashes is a
# signal to delete it, not a seed (it would kill the initial pass). Kept out of $SEEDS.
if [ -d "$ROOT/tools/fuzz-scpt/regressions" ] && [ -x "$HARNESS_BUILD/alxscpt_scpt_fuzz" ]; then
    for f in "$ROOT"/tools/fuzz-scpt/regressions/*.axc; do
        [ -f "$f" ] || continue
        if (cd "$ROOT" && "$HARNESS_BUILD/alxscpt_scpt_fuzz" "$f" \
            -artifact_prefix="$OUT/artifacts/" >/dev/null 2>&1); then
            echo "-- regression ${f##*/}: NO LONGER CRASHES -- drop the file and close the issue"
        else
            echo "-- regression ${f##*/}: still crashes (a known bug -- tracked upstream)"
        fi
    done
fi

# run_target <target> <harness> <budget-seconds>
#
# WORKERS slot supervisors, each keeping one harness process alive until the deadline. A process
# that dies (oom, timeout, crash) is replaced at once, so the pool holds its size and the budget
# is spent; a crash artifact stops everything (return 1). Five processes dying within 5 s of
# start means the harness itself is broken, not an input (return 2).
run_target() {
    local t=$1 harness=$2 budget=$3
    local corpus=$OUT/corpus-$t
    local marker=$OUT/.phase-$t stop=$OUT/.stop fatal=$OUT/.fatal
    local deadline phase_start elapsed execs crashes rc=0 s
    mkdir -p "$corpus"
    rm -f "$stop" "$fatal" "$OUT"/.slot-*.done
    : >"$marker"
    deadline=$(($(date +%s) + budget))
    phase_start=$(date +%s)
    for s in $(seq 0 $((WORKERS - 1))); do
        : >"$OUT/fuzz-$s.log"
    done

    slot_loop() {
        local slot=$1 log=$2
        local child="" child_rc=0 lived=0 now=0 remaining=0 started=0 fails=0
        trap 'if [ -n "$child" ]; then kill "$child" 2>/dev/null; fi; exit 0' TERM
        while :; do
            if [ -e "$stop" ]; then break; fi
            now=$(date +%s)
            remaining=$((deadline - now))
            if [ "$remaining" -le 0 ]; then break; fi
            started=$(date +%s)
            ( cd "$OUT" && exec "$harness" "$corpus" "$SEEDS" \
                -dict="$ROOT/tools/fuzz-scpt/scpt.dict" \
                -max_total_time="$remaining" -max_len=65536 -timeout=20 \
                -rss_limit_mb="$RSS_MB" \
                -artifact_prefix="$OUT/artifacts/" -print_final_stats=1 ) >>"$log" 2>&1 &
            child=$!
            if wait "$child"; then child_rc=0; else child_rc=$?; fi
            child=""
            if [ -e "$stop" ]; then break; fi
            lived=$(($(date +%s) - started))
            if [ "$child_rc" -ne 0 ] && [ "$lived" -lt 5 ]; then
                fails=$((fails + 1))
            else
                fails=0
            fi
            if [ "$fails" -ge 5 ]; then
                echo "!! $t slot $slot: harness keeps dying at startup -- aborting the phase" >&2
                : >"$fatal"
                break
            fi
        done
    }

    local -a slot_pid=()
    for s in $(seq 0 $((WORKERS - 1))); do
        ( slot_loop "$s" "$OUT/fuzz-$s.log"; : >"$OUT/.slot-$s.done" ) &
        slot_pid[s]=$!
    done

    while :; do
        sleep 2
        if [ -e "$fatal" ]; then rc=2; : >"$stop"; break; fi
        crashes=$(find "$OUT/artifacts" -maxdepth 1 -type f -name 'crash-*' -newer "$marker" -print -quit 2>/dev/null || true)
        if [ -n "$crashes" ]; then
            echo "!! $t: CRASH -- $crashes"
            rc=1
            : >"$stop"
            break
        fi
        if [ "$(find "$OUT" -maxdepth 1 -name '.slot-*.done' 2>/dev/null | wc -l)" -ge "$WORKERS" ]; then
            break
        fi
    done

    if [ "$rc" -ne 0 ]; then
        for s in "${slot_pid[@]}"; do kill "$s" 2>/dev/null || true; done
    fi
    for s in "${slot_pid[@]}"; do wait "$s" 2>/dev/null || true; done
    rm -f "$stop" "$fatal"

    if [ "$rc" -eq 0 ]; then
        crashes=$(find "$OUT/artifacts" -maxdepth 1 -type f -name 'crash-*' -newer "$marker" -print -quit 2>/dev/null || true)
        if [ -n "$crashes" ]; then
            echo "!! $t: CRASH -- $crashes"
            rc=1
        fi
    fi

    elapsed=$(($(date +%s) - phase_start))
    execs=$(awk '/^stat::number_of_executed_units:/{s+=$2} END{print s+0}' "$OUT"/fuzz-*.log 2>/dev/null || true)
    execs=${execs:-0}
    echo "== $t: ${elapsed}s of ${budget}s on ${WORKERS} slots, ${execs} units executed; new crash $(count_new 'crash-*' "$marker"), timeout $(count_new 'timeout-*' "$marker"), oom $(count_new 'oom-*' "$marker")"
    return "$rc"
}

target_count=0
for t in $TARGETS; do target_count=$((target_count + 1)); done
PER=$((SECONDS_TO_RUN / target_count))
[ "$PER" -ge 1 ] || PER=1

campaign_rc=0
for t in $TARGETS; do
    harness=$HARNESS_BUILD/alxscpt_${t}_fuzz
    [ -x "$harness" ] || die "missing harness: $harness"
    vet_target "$t" "$harness"

    corpus=$OUT/corpus-$t
    mkdir -p "$corpus"
    units=$(corpus_units "$corpus")
    if [ "$units" -ge "$MERGE_HINT" ]; then
        echo "== $t corpus: $units units -- startup may be slow; run tools/fuzz-scpt/run.sh --merge to compact"
    fi
    echo "== fuzzing $t for ${PER}s on ${WORKERS} slots -- corpus: $corpus"
    if run_target "$t" "$harness" "$PER"; then
        rc=0
    else
        rc=$?
    fi
    if [ "$rc" -ne 0 ]; then
        campaign_rc=$rc
        break
    fi
done

total_units=0
for t in $TARGETS; do total_units=$((total_units + $(corpus_units "$OUT/corpus-$t"))); done
echo "== this run: crash $(count_new 'crash-*' "$MARKER"), timeout $(count_new 'timeout-*' "$MARKER"), oom $(count_new 'oom-*' "$MARKER"), slow $(count_new 'slow-unit-*' "$MARKER")"
echo "== corpus: $total_units units"
for t in $TARGETS; do
    echo "== reproduce ($t): $HARNESS_BUILD/alxscpt_${t}_fuzz <artifact>"
done
echo "== fuzz output: $OUT"
echo "== report: $REPORT"
exit "$campaign_rc"
