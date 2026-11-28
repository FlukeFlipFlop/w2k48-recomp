#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# perf_bench.sh - the benchmark harness behind the native-perf gates (G1..G7).
#
#   tools/perf_bench.sh <mode> [--out DIR] [--binary PATH] [--baseline DIR] [--require-calls A,B]
#                                [--blocks N] [--runs N] [--timeout SEC]
#
# Modes (gate in brackets). Every mode writes its raw outputs and a one-screen summary.txt to DIR
# (default work/perf-bench/<mode>-<timestamp>). Runs are always under `timeout -k` (GUARDRAILS 37).
#   equiv         [G3]  boot to --blocks (default 100M), block path vs W2048_FN_DISPATCH=1 (flags as in
#                       docs/notes/recompiler-runtime.md "The hybrid dispatcher": --spin-limit 0 --quiet), both
#                       with --slice 0. The stderr files are compared after normalising ONLY what the budget
#                       edge perturbs: the fn path's hoisted budget check (FN_HOIST_BUDGET) lets a chain
#                       overshoot the budget by a few blocks, so these lines differ by that overshoot:
#                         "blocks run", "IR instructions", "final pc", the block count and pc= of the
#                         thread that was "running" at the stop, and every "now=" (the virtual clock is
#                         derived from blocks run). Everything else (imports, display, gxm, other threads'
#                         counts and deadlines, sync objects) is strict. The overshoot itself must be
#                         0 on the block path and 0..16 on the fn path, else FAIL.
#                       Why --slice 0: with the default slice (100000 blocks) the same overshoot lands the
#                       slice end a few blocks late, so thread interleaving differs from there on (first
#                       visible in imports/clock at ~149M, large by 200M). --slice 0 removes that and G3 is
#                       then edge-only to 500M (task-5b-g3-edge). The default-slice gap is by design of
#                       hoisting, not a gate failure; use `make FN_HOIST_BUDGET=0` to compare it exactly.
#                       The raw files stay in DIR; the normalised ones are DIR/equiv-*.norm. With --baseline
#                       DIR also compared with DIR/equiv-block.stderr. Exit 1 on any difference.
#   long          [G4]  W2048_FN_DISPATCH=1 --rand-seed 43, --blocks ${BLOCKS:-9000000000} (the 9 B-block
#                       budget of docs/notes/performance.md "NEON float add/sub/mul"). Slow (minutes):
#                       run by hand. With --baseline DIR compares stderr with DIR/long.stderr.
#   race-offline  [G4b] deterministic run, --attract-timeout 5 --rand-seed 43, W2048_TRACE_RACE=1
#                       W2048_TRACE_FN=1, until the race is named (budget --blocks, default 1500000000).
#                       Records the "race:" line; exact per-function call counts come from a second
#                       (block-path) run under W2048_TRACE_CALLGRAPH, because W2048_TRACE_FN counts calls
#                       for overlays only. CG=0 skips that run. --require-calls
#                       0x..,0x.. exits 1 if any listed function has 0 calls. Without it the census
#                       list (task 4) is reported and zero-call functions are listed, not failed.
#                       With --baseline DIR the stderr of the fn run is diffed strictly against DIR/race-offline.stderr
#                       after dropping the lines an overlay legitimately changes, on both sides: "function chains"
#                       (fewer dispatcher hops), the "overlays" summary and the "  overlay 0x.." table rows (counts,
#                       new rows). "blocks run", "IR instructions", imports and all guest-visible lines stay strict
#                       (docs/notes/recompiler-runtime.md, next to the G3 edge note).
#   tput          [G6]  W2048_FN_DISPATCH=1 --blocks 100000000 --quiet, min wall of --runs (3).
#   race          [G5]  tools/nav.py run recipe_attract_loop (intro video skipped, live binary,
#                       --attract-timeout 5 --rand-seed 43) under timeout -k; frames dumped to
#                       DIR/frames; the pacing log goes to DIR/pacing.log (W2048_PACING_LOG).
#                       nav.py hardwires build/w2048-recomp-live, so --binary is ignored here.
#   profile       race with W2048_PROFILE_FN=${PROFILE_FN:-1} (PROFILE_RACE_ONLY=1 adds W2048_PROFILE_RACE_ONLY=1); DIR/profile-fn.txt is the input of
#                       a private codegen census tool.
#   race-paced    [G5p] the paced race gate: like profile (W2048_LIVE_QUIT_TEST=${PACED_QUIT_FRAME:-6700}, a clean
#                       quit after ~4300 steady frames) but run WINDOWED and at --target-fps ${TARGET_FPS:-60}
#                       (set TARGET_FPS=120 for the 120 fps gate), with W2048_TRACE_THREAD_TIME=1. Why windowed:
#                       nav.py's default is --headless (W2048_LIVE_WINDOW=0, no swapchain); there the present
#                       returns at once, the guest-visible vblank wait is ~0 and the game runs 70-77 fps
#                       unpaced. A window gives a FIFO swapchain whose present waits on the display, which
#                       is the pacer. No headless-but-paced flag exists (--headless only unsets the window;
#                       --deterministic is the instruction-count clock). Needs a display (WAYLAND/DISPLAY).
#                       NOTE (task 5e): since the display-queue fix (gxm.c, docs/notes/frame-pacing.md "The live frame limiter")
#                       the live run paces to the guest vblank at --target-fps; the pacing is the display thread's vblank wait
#                       (the present mode was Immediate until task-116, now the stock Fifo; TARGET_FPS=120 exports W2048_V3K_IMMEDIATE_PRESENT=1 unless set). W2048_NO_FRAME_LIMIT=1 gives the old free-running run.
#                       Extra output: frames over the budget, missed vblanks, per-bucket ms (thread-time).
#   framehash     [oracle] the frame-hash oracle (task 16): two identical --deterministic headless live runs
#                       (run in parallel), W2048_FRAME_HASH=DIR/framehash-N.txt for frames ${FH_FROM:-10560}..
#                       ${FH_TO:-12000} (menus from the end of the intro movie, then ~500 frames of the first
#                       attract race, which starts at frame ~11492), W2048_LIVE_QUIT_TEST=${FH_TO}. ~2.5 min.
#                       One line per presented frame; `hash` = the presented surface. The two runs are compared
#                       with tools/frame_hash_diff.py (repeatability), and with --baseline DIR the first run
#                       is compared with DIR/framehash-1.txt. A sync-vs-async submit comparison is the same
#                       command on the other binary (--binary). The live binary is used (needs no display).
#                       Async submit (task 18): put W2048_LIVE_ASYNC=1 [W2048_LIVE_ASYNC_LOCKSTEP=1 | W2048_LIVE_ASYNC_DEPTH=n]
#                       in the environment of this command (it is inherited by the runs, and by race-paced through
#                       nav.py); the run's stderr starts with "live: async submit on (...)" - grep it (GUARDRAILS 72).
#                       Exit 1 on any presented-hash difference. FH_SKIP_INDICES=6 adds
#                       W2048_SKIP_DRAW_INDICES=6 (sensitivity check: hashes must change from the first frame
#                       with a 6-index draw). docs/notes/renderer-port.md "Frame-hash oracle".
#   fuzz          [G2]  JOBS=2 bash tests/opcode-fuzz/build.sh && fuzz --iterations 16; fuzz.txt holds
#                       the sorted set of mismatching opcodes.
#   buildcost     [G7]  summarise the *.time files of a `make TIME_UNITS=1` build: peak RSS per unit,
#                       total CPU, longest unit. Prints the make command to run when none exist.
#   gencheck A B        diff -r of two generated-fn trees (knob-off identity check). Exit 1 if they differ.
#
# STEADY RACE (defined from what LivePacingTracker logs, src/renderer/src/port_live.cpp).
# The log has NO per-frame line. It carries (a) one "[fps] frame N: ... | guest: G ms, submit: S ms,
# flush: F ms, vblank_wait: V ms ... | draws: D | stutters: K" line per 60 frames (means over the
# interval; D is the LAST frame's draw count and swings 12..1100 inside a race, so it cannot tell a race
# from a menu), and (b) one "[stutter] frame N: T ms ... | screen: "S" [RACE]" line per frame whose
# period is >= 22.1 ms (1.333 x target) or that skipped >= 2 vblanks. So the phase comes from the
# screen name, not from draws:
#   * the race starts at the frame of nav.py's "Screen change: ... -> 'InGame2048' (Frame N)" line, or,
#     without nav output, at the first [stutter] line marked [RACE];
#   * it ends at the first later [stutter] line that is not [RACE], else at the end of the log;
#   * the steady part skips the first SKIP_INTERVALS (10 = 600 frames, the track load and the camera
#     fly-in) intervals; an [fps] interval belongs to it when its end frame is inside the window;
#   * frame/guest/submit/flush ms: median, p95 and max of the INTERVAL MEANS (there are no per-frame
#     values, so these are not per-frame percentiles; a single spike shows only in the interval max
#     and in the [stutter] lines);
#   * "share of frames over 22 ms" = sum of the "stutters: K" fields of steady intervals / their
#     frames (60 each); K also counts frames that skipped 2 vblanks. Under nav.py (headless, steps of
#     frames) vblank_wait is reported so a run that was not paced to 60 Hz is visible.
# Final frame and phase (GUARDRAILS 72): the last [fps] frame, the last [stutter] screen and nav.py's
# "Screen change" lines are printed.
set -uo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"

usage() { sed -n '2,/^set -u/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }
[[ $# -ge 1 ]] || usage
mode=$1; shift
out="" binary="" baseline="" require="" blocks="" runs=3 tmo=""
pos=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --out) out=$2; shift 2;;
        --binary) binary=$2; shift 2;;
        --baseline) baseline=$2; shift 2;;
        --require-calls) require=$2; shift 2;;
        --blocks) blocks=$2; shift 2;;
        --runs) runs=$2; shift 2;;
        --timeout) tmo=$2; shift 2;;
        -h|--help) usage 0;;
        *) pos+=("$1"); shift;;
    esac
done

eboot=build/game/eboot.elf
assets=build/game/data
CENSUS_LIST=0x812fc59a,0x812fc39e,0x8118c300,0x813bac40,0x812e3bd8,0x81231046,0x812e7d54,0x812e3d32,0x812e3b14,0x81003dd2,0x812e4f68
RACE_DRAWS=${RACE_DRAWS:-500}
SKIP_INTERVALS=${SKIP_INTERVALS:-10}

[[ -n $out ]] || out=work/perf-bench/$mode-$(date +%Y%m%d-%H%M%S)
mkdir -p "$out"
sumfile=$out/summary.txt
: > "$sumfile"
say() { echo "$*" | tee -a "$sumfile"; }
now() { date +%s.%N; }
elapsed() { awk -v a="$1" -v b="$2" 'BEGIN{printf "%.3f", b-a}'; }

need_bin() {
    [[ -x $binary ]] || { echo "error: binary $binary not found/executable" >&2; exit 2; }
    say "binary: $binary ($(stat -c '%y' "$binary" | cut -d. -f1)) git $(git rev-parse --short HEAD) diff-md5 $(git diff | md5sum | cut -c1-12)"
}

# run_guest <stdout-file> <stderr-file> <wall-var> <timeout> <env...> -- <args...>
run_guest() {
    local so=$1 se=$2 wv=$3 t=$4; shift 4
    local envs=()
    while [[ $1 != -- ]]; do envs+=("$1"); shift; done
    shift
    local t0 t1 rc
    t0=$(now)
    env "${envs[@]}" timeout -k 10 "$t" "$binary" "$eboot" --assets "$assets" "$@" >"$so" 2>"$se"
    rc=$?
    t1=$(now)
    printf -v "$wv" '%s' "$(elapsed "$t0" "$t1")"
    return $rc
}

cmp_files() { # label a b ; writes diff file, returns 0 when identical
    local label=$1 a=$2 b=$3 d=$out/diff-$1.txt
    if diff -u "$a" "$b" >"$d" 2>&1; then
        say "$label: IDENTICAL ($(wc -l <"$a") lines)"; rm -f "$d"; return 0
    else
        say "$label: DIFFERENT ($(grep -c '^[-+][^-+]' "$d") changed lines, see $d)"; return 1
    fi
}

case $mode in
equiv)
    binary=${binary:-build/w2048-recomp}; need_bin
    n=${blocks:-100000000}; rc=0
    a=(--blocks "$n" --spin-limit 0 --slice 0 --quiet)
    run_guest "$out/equiv-block.stdout" "$out/equiv-block.stderr" w1 "${tmo:-600}" W2048_FN_DISPATCH=0 -- "${a[@]}"; r1=$?
    run_guest "$out/equiv-fn.stdout" "$out/equiv-fn.stderr" w2 "${tmo:-600}" W2048_FN_DISPATCH=1 -- "${a[@]}"; r2=$?
    say "blocks $n; block path ${w1}s (exit $r1), fn dispatch ${w2}s (exit $r2)"
    norm_edge() { sed -E -e 's/^(blocks run +: ).*/\1EDGE/' -e 's/^(IR instructions : ).*/\1EDGE/' -e 's/^(final pc +: ).*/\1EDGE/' \
        -e 's/(running +)[0-9]+ blocks \(pc=0x[0-9a-f]+/\1EDGE blocks (pc=EDGE/' -e 's/now=[0-9]+/now=EDGE/g' "$1"; }
    norm_edge "$out/equiv-block.stderr" >"$out/equiv-block.norm"; norm_edge "$out/equiv-fn.stderr" >"$out/equiv-fn.norm"
    for f in block fn; do
        o=$(sed -n 's/^blocks run *: \([0-9]*\).*/\1/p' "$out/equiv-$f.stderr" | head -n1)
        say "$f path: blocks run $o, overshoot $(( ${o:-0} - n ))"
        if [[ $f == block ]]; then lim=0; else lim=16; fi
        if [[ -z $o ]] || (( o - n < 0 || o - n > lim )); then say "FAIL: $f overshoot outside 0..$lim"; rc=1; fi
    done
    cmp_files block-vs-fn "$out/equiv-block.norm" "$out/equiv-fn.norm" || rc=1
    if [[ -n $baseline ]]; then
        [[ -f $baseline/equiv-block.stderr ]] || { say "baseline $baseline/equiv-block.stderr missing"; rc=1; }
        [[ -f $baseline/equiv-block.stderr ]] && { norm_edge "$baseline/equiv-block.stderr" >"$out/baseline.norm"; cmp_files fn-vs-baseline "$out/baseline.norm" "$out/equiv-fn.norm" || rc=1; }
    fi
    tail -n 12 "$out/equiv-fn.stderr" | sed 's/^/  | /' | tee -a "$sumfile" >/dev/null
    [[ $r1 -eq 0 && $r2 -eq 0 ]] || { say "FAIL: nonzero exit"; rc=1; }
    say "G3 $([[ $rc -eq 0 ]] && echo PASS || echo FAIL)"; exit $rc;;

long)
    binary=${binary:-build/w2048-recomp}; need_bin
    n=${blocks:-${BLOCKS:-9000000000}}; rc=0
    run_guest "$out/long.stdout" "$out/long.stderr" w "${tmo:-7200}" W2048_FN_DISPATCH=1 -- --blocks "$n" --rand-seed 43 --spin-limit 0 --quiet; r=$?
    say "long: blocks $n, wall ${w}s, exit $r"
    tail -n 12 "$out/long.stderr" | sed 's/^/  | /' | tee -a "$sumfile" >/dev/null
    if [[ -n $baseline ]]; then cmp_files long-vs-baseline "$baseline/long.stderr" "$out/long.stderr" || rc=1; fi
    [[ $r -eq 0 ]] || rc=1
    say "G4 $([[ $rc -eq 0 ]] && echo PASS || echo FAIL)"; exit $rc;;

tput)
    binary=${binary:-build/w2048-recomp}; need_bin
    n=${blocks:-100000000}; best=""
    for i in $(seq 1 "$runs"); do
        run_guest "$out/tput-$i.stdout" "$out/tput-$i.stderr" w "${tmo:-300}" W2048_FN_DISPATCH=1 -- --blocks "$n" --spin-limit 0 --quiet
        say "run $i: ${w}s"
        if [[ -z $best ]] || awk -v a="$w" -v b="$best" 'BEGIN{exit !(a<b)}'; then best=$w; fi
    done
    bps=$(awk -v n="$n" -v w="$best" 'BEGIN{printf "%.0f", n/w}')
    say "tput: blocks $n, min wall ${best}s, $bps blocks/s (min of $runs)"
    say "reference (docs/notes/performance.md 2026-11-02): 0.427 s, 234,192,037 blocks/s"
    awk -v b="$bps" 'BEGIN{printf "G6 recorded: %.1f%% of the 2026-11-02 reference\n", 100*b/234192037}' | tee -a "$sumfile"
    # Whole-wall includes process start and load; blocks/s is wall-based and so is the reference.
    exit 0;;

race-offline)
    binary=${binary:-build/w2048-recomp}; need_bin
    n=${blocks:-1500000000}; rc=0
    # Run 1 (the compared one): function dispatch, stderr is what G4b diffs. W2048_TRACE_FN_FROM beyond
    # any budget silences the per-chain lines (an unbounded trace was 5 GB at 2 B blocks) but keeps
    # the end-of-run report, which counts calls only for overlays.
    run_guest "$out/race-offline.stdout" "$out/race-offline.stderr" w "${tmo:-1800}" \
        W2048_FN_DISPATCH=1 W2048_TRACE_RACE=1 W2048_TRACE_FN=1 W2048_TRACE_FN_FROM=999999999999 -- \
        --blocks "$n" --attract-timeout 5 --rand-seed 43 --spin-limit 0 --quiet; r=$?
    say "race-offline: budget $n blocks, fn dispatch wall ${w}s, exit $r"
    grep -ah 'race:' "$out/race-offline.stdout" "$out/race-offline.stderr" | sort -u | head -n 8 | cut -c1-200 | sed 's/^/  | /' | tee -a "$sumfile"
    if grep -aq 'race:.*track=' "$out/race-offline.stdout" "$out/race-offline.stderr"; then say "reached race: YES"; else say "reached race: NO (raise --blocks)"; rc=1; fi
    # Run 2: exact per-function call counts. Generated functions are not counted by W2048_TRACE_FN
    # (only overlays are), so the block path runs the same budget under W2048_TRACE_CALLGRAPH and the
    # counts are the summed `call` edges arriving at each entry. Skipped with --no-callgraph via CG=0.
    if [[ ${CG:-1} != 0 ]]; then
        run_guest "$out/callgraph.stdout" "$out/callgraph.stderr" w2 "${tmo:-1800}" \
            W2048_TRACE_CALLGRAPH="$out/callgraph.csv" -- \
            --blocks "$n" --attract-timeout 5 --rand-seed 43 --spin-limit 0 --quiet; r2=$?
        say "callgraph run (block path): wall ${w2}s, exit $r2"
        [[ $r2 -eq 0 ]] || rc=1
        python3 - "$out/callgraph.csv" "${require:-$CENSUS_LIST}" "${require:+strict}" "$out/fn-calls.txt" <<'PY' | tee -a "$sumfile"
import csv, sys, collections
path, want, strict, outp = sys.argv[1:5]
calls = collections.Counter()
for row in csv.DictReader(open(path)):
    if row['kind'] == 'call':
        calls[int(row['callee_entry_pc'], 16)] += int(row['count'])
with open(outp, 'w') as f:
    for a, c in calls.most_common(): f.write(f"0x{a:08x} {c}\n")
print(f"call counts: {len(calls)} callee entries (all in fn-calls.txt)")
zero = []
for w in want.split(','):
    a = int(w, 16); c = calls.get(a, 0)
    print(f"  0x{a:08x} calls {c}")
    if c == 0: zero.append(w)
if zero:
    print(("FAIL" if strict else "NOTE") + ": zero calls for " + ",".join(zero) + " (the gate cannot judge them)")
    sys.exit(1 if strict else 0)
PY
        [[ ${PIPESTATUS[0]} -eq 0 ]] || rc=1
    fi
    [[ $r -eq 0 ]] || rc=1
    grep -a '^  overlay\|^function chains\|^blocks run' "$out/race-offline.stderr" > "$out/overlay-calls.txt"
    say "overlay call counts from the fn run: overlay-calls.txt ($(grep -c overlay "$out/overlay-calls.txt") overlays)"
    if [[ -n $baseline && -f $baseline/race-offline.stderr ]]; then
        # an overlay legitimately changes the dispatcher statistics and the overlay table: drop the
        # "function chains" line, the "overlays" summary line and every "  overlay 0x..." row from BOTH
        # sides before the strict diff (blocks run, IR instructions, imports and every guest-visible line stay strict)
        norm_ov() { grep -av -e '^function chains' -e '^overlays ' -e '^  overlay 0x' "$1"; }
        norm_ov "$baseline/race-offline.stderr" >"$out/race-baseline.norm"; norm_ov "$out/race-offline.stderr" >"$out/race-offline.norm"
        cmp_files race-vs-baseline "$out/race-baseline.norm" "$out/race-offline.norm" || rc=1
    fi
    say "G4b $([[ $rc -eq 0 ]] && echo PASS || echo FAIL)"; exit $rc;;

race|profile|race-paced)
    t=${tmo:-300}
    ps=(); navx=(); TFPS=${TARGET_FPS:-60}
    # profile: the profiler report is written only on the runtime's clean exit (main.c, after the
    # run loop), never when timeout kills the run. W2048_LIVE_QUIT_TEST=<n> asks the live loop for a
    # clean quit at guest frame n (title -> InGame2048 is ~frame 1830 under nav.py with the intro
    # skipped, so 6700 = ~80 s of the first attract race, which lasts ~8200 frames).
    [[ $mode == profile ]] && { ps=(W2048_PROFILE_FN=${PROFILE_FN:-1} ${PROFILE_RACE_ONLY:+W2048_PROFILE_RACE_ONLY=1} W2048_LIVE_QUIT_TEST=${PROFILE_QUIT_FRAME:-6700}); t=${tmo:-420}; }
    [[ $mode == race-paced ]] && { ps=(W2048_LIVE_QUIT_TEST=${PACED_QUIT_FRAME:-6700} W2048_TRACE_THREAD_TIME=1); navx=(--windowed --target-fps "$TFPS"); t=${tmo:-420}; }
    # task-116: the live port's default present mode is now the stock one (Fifo here); a 120 Hz gate on a 60 Hz display
    # would be capped at 60 by it, so the 120 gate keeps the old Immediate unless the caller set the variable.
    [[ $mode == race-paced && $TFPS -gt 60 ]] && export W2048_V3K_IMMEDIATE_PRESENT=${W2048_V3K_IMMEDIATE_PRESENT:-1}
    rm -f work/profile-fn.txt   # a stale report must never be mistaken for this run's
    run_start=$(mktemp -p "${TMPDIR:-/tmp}" perf-bench-start.XXXXXX)
    nb=${W2048_LIVE_BINARY:-build/w2048-recomp-live}   # nav.py honours W2048_LIVE_BINARY (task 19: release profile)
    # a -release binary: keep the pacing log submit/guest fields comparable with the reference profile
    [[ $nb == *-release* ]] && export W2048_SUBMIT_TIMER=${W2048_SUBMIT_TIMER:-1}
    say "binary: $nb ($(stat -c '%y' "$nb" | cut -d. -f1)) git $(git rev-parse --short HEAD) diff-md5 $(git diff | md5sum | cut -c1-12)"
    [[ -n $binary ]] && say "note: --binary ignored, nav.py runs build/w2048-recomp-live unless W2048_LIVE_BINARY is set"
    # host CPU frequency policy (read-only): a 1-2 % paced tail >= 22 ms was DVFS drops under powersave (docs/notes/frame-pacing.md)
    say "cpu0 governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo n/a), EPP: $(cat /sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference 2>/dev/null || echo n/a)"
    t0=$(now); r=0
    if [[ ${REPARSE:-0} != 1 ]]; then   # REPARSE=1: only re-read pacing.log/race.stdout in --out DIR
    rm -rf "$out/frames"; mkdir -p "$out/frames"
    # setsid: the run gets its own session/process group (pgid == $rpid), so the cleanup below kills
    # only what THIS run started and never a game the user has open (no pattern kill).
    env W2048_PACING_LOG="$out/pacing.log" W2048_TRACE_RACE=1 W2048_FN_DISPATCH=1 "${ps[@]}" \
        setsid -w timeout -k 360 "$t" python3 tools/nav.py run recipe_attract_loop --attract-timeout 5 --rand-seed 43 \
        --dump-dir "$out/frames" "${navx[@]}" >"$out/race.stdout" 2>"$out/race.stderr" &
    rpid=$!
    wait "$rpid"; r=$?
    fi
    say "$mode: wall $(elapsed "$t0" "$(now)")s of timeout ${t}s, exit $r (race: 124 = cut by timeout, the recipe runs several races; profile: 1 is expected, nav.py loses its socket when the runtime quits cleanly)"
    # nav.py stops the runner with the timeout's SIGTERM chain; make sure nothing survives (rule 37).
    [[ ${REPARSE:-0} != 1 ]] && kill -KILL -- "-$rpid" 2>/dev/null || true   # only this run's process group
    if [[ $mode == profile && ${REPARSE:-0} != 1 ]]; then
        if [[ -s work/profile-fn.txt && work/profile-fn.txt -nt $run_start ]]; then cp work/profile-fn.txt "$out/profile-fn.txt"
        else say "FAIL: work/profile-fn.txt missing or not newer than this run's start (the runtime did not exit cleanly?); see $out/race.stderr"; rm -f "$run_start"; exit 1; fi
    fi
    rm -f "$run_start"
    python3 - "$out/pacing.log" "$out/race.stdout" "$out/race.stderr" "$RACE_DRAWS" "$SKIP_INTERVALS" "$TFPS" "$mode" <<'PY' | tee -a "$sumfile"
import re, sys, statistics as st
log, so, se, race_draws, skip = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5])
tfps, pmode = int(sys.argv[6]), sys.argv[7]
try: lines = open(log, errors='replace').read().splitlines()
except OSError: print("no pacing log"); sys.exit(1)
fps_rx = re.compile(r'\[fps\] frame (\d+): ([\d.]+) fps \| avg: ([\d.]+) ms \(min: ([\d.]+), max: ([\d.]+)\).*?guest: ([\d.]+) ms, submit: ([\d.]+) ms, flush: ([\d.]+) ms, vblank_wait: ([\d.]+) ms.*?\| draws: (\d+) \| stutters: (\d+)')
vb_rx = re.compile(r'\[fps\] frame (\d+):.*?vblanks: ([\d.]+)/frame')
st_rx = re.compile(r'\[stutter\] frame (\d+): ([\d.]+) ms.*?guest: ([\d.]+) ms, submit: ([\d.]+) ms.*?\| draws: (\d+) \| screen: "([^"]*)"( \[RACE\])?')
fps = [tuple(map(float, m.groups())) for l in lines if (m := fps_rx.search(l))]   # 0 frame 1 fps 2 avg 3 min 4 max 5 guest 6 submit 7 flush 8 vwait 9 draws 10 stutters
stu = []
for l in lines:
    m = st_rx.search(l)
    if m: stu.append((int(m.group(1)), float(m.group(2)), float(m.group(3)), float(m.group(4)), int(m.group(5)), m.group(6), bool(m.group(7))))
print(f"pacing log: {len(lines)} lines, {len(fps)} [fps] intervals, {len(stu)} [stutter] frames")
if not fps: print("FAIL: no [fps] lines (never reached 60 frames?)"); sys.exit(1)
last = fps[-1]
print(f"final [fps]: frame {int(last[0])}, draws {int(last[9])}; final [stutter]: " + (f"frame {stu[-1][0]} screen \"{stu[-1][5]}\"{' [RACE]' if stu[-1][6] else ''}" if stu else "none"))
start = None
for f in (so, se):
    for l in open(f, errors='replace'):
        if 'Final telemetry' in l: print("  nav:", l.strip()[:160])
        if 'Screen change' in l:
            print("  nav:", l.strip()[:120])
            m = re.search(r"-> 'InGame2048' \(Frame (\d+)\)", l)
            if m and start is None: start = int(m.group(1))
if start is None:
    rs = [s_[0] for s_ in stu if s_[6]]
    start = rs[0] if rs else None
if start is None: print("FAIL: never reached a race (no InGame2048 screen change, no [RACE] stutter line)"); sys.exit(1)
end = next((s_[0] for s_ in stu if s_[0] > start and not s_[6]), None) or int(fps[-1][0])
lo = start + 60*skip
steady = [r for r in fps if lo <= r[0] <= end]
print(f"race window: frames {start}..{end}; steady = frames {lo}..{end} (skipped first {skip} intervals)")
if not steady: print(f"FAIL: no steady-race intervals (race shorter than {skip+1} intervals)"); sys.exit(1)
def pct(v, p):
    v = sorted(v); k = (len(v)-1)*p/100; lo_ = int(k); hi = min(lo_+1, len(v)-1)
    return v[lo_] + (v[hi]-v[lo_])*(k-lo_)
frames = 60*len(steady)
print(f"steady race: {len(steady)} intervals = {frames} frames")
print("interval means      median     p95     max")
for name, idx in (("frame ms", 2), ("guest ms", 5), ("submit ms", 6), ("flush ms", 7), ("vblank_wait", 8)):
    v = [r[idx] for r in steady]
    print(f"  {name:<11}     {st.median(v):7.2f} {pct(v,95):7.2f} {max(v):7.2f}")
print(f"  worst single frame of any interval (max col): {max(r[4] for r in steady):.1f} ms; mean fps {1000/st.mean([r[2] for r in steady]):.1f}; median draws(last frame) {int(st.median([r[9] for r in steady]))}")
over = sum(int(r[10]) for r in steady)
print(f"frames over 22 ms (stutters, incl. >=2 vblank skips): {over} of {frames} = {100*over/frames:.2f} %  (target < 1 %)")
win = [s_ for s_ in stu if lo <= s_[0] <= end]
print(f"[stutter] lines in the steady window: {len(win)}" + (": " + ", ".join(f"f{s_[0]}={s_[1]:.1f}ms" for s_ in win[:12]) + (" ..." if len(win) > 12 else "") if win else ""))
if pmode == "race-paced":
    bud = 1000.0/tfps
    print(f"--- paced gate: target {tfps} fps, budget {bud:.2f} ms (the log has no per-frame line: exact counts exist only for frames >= 1.333 x budget = {1.333*bud:.1f} ms, the [stutter] threshold) ---")
    print(f"intervals with mean frame ms over budget (+2%): {sum(1 for r in steady if r[2] > bud*1.02)} of {len(steady)}; mean of means {st.mean([r[2] for r in steady]):.2f} ms")
    print(f"frames >= {1.333*bud:.1f} ms (stutter threshold, exact): {over} of {frames} = {100*over/frames:.2f} %")
    w22 = [s_ for s_ in win if s_[1] >= 22.0]
    print(f"frames >= 22 ms (exact, from [stutter] lines; at 120 fps the threshold is 11.1 ms so all >= 22 ms are logged): {len(w22)} of {frames} = {100*len(w22)/frames:.2f} %  (target < 1 %)")
    print(f"frames >= 33 ms: {sum(1 for s_ in win if s_[1] >= 33.0)}; >= 50 ms: {sum(1 for s_ in win if s_[1] >= 50.0)}; worst logged: {max([s_[1] for s_ in win], default=0):.1f} ms")
    # missed vblanks: the [fps] vblanks/frame field (display vblanks per presented frame); the [stutter] "+N vblanks" counts per frame.
    vb = [(int(m.group(1)), float(m.group(2))) for l in lines if (m := vb_rx.search(l))]
    vbs = [v for f_, v in vb if lo <= f_ <= end]
    if vbs: print(f"vblanks/frame (interval): median {st.median(vbs):.2f}, p95 {pct(vbs,95):.2f}, max {max(vbs):.2f}  (vblank = the runtime's guest tick, 16.67 ms at 60 / 8.33 ms at 120; 1.00 = one tick per frame, i.e. on budget)")
    ex = 0
    for l in lines:
        m = re.search(r'\[stutter\] frame (\d+): .*?\(\+(\d+) vblanks', l)
        if m and lo <= int(m.group(1)) <= end: ex += max(0, int(m.group(2)) - (1 if tfps <= 60 else 0))
    print(f"vblanks skipped beyond 1 per frame, summed over the steady [stutter] lines: {ex}")
    for f_ in (so, se):
        for l in open(f_, errors='replace'):
            if 'Present mode' in l or 'swapchain' in l.lower() and 'image' in l.lower(): print("  renderer log:", l.strip()[:160])
    # present time (ANOM-057): from the [fps] lines
    pr = [float(m.group(2)) for l in lines if (m := re.search(r'\[fps\] frame (\d+):.*?present: ([\d.]+) ms', l)) and lo <= int(m.group(1)) <= end]
    if pr: print(f"present ms (interval means): median {st.median(pr):.2f}, p95 {pct(pr,95):.2f}, max {max(pr):.2f}; intervals < 0.5 ms: {sum(1 for x in pr if x<0.5)}, > 1.5 ms: {sum(1 for x in pr if x>1.5)} of {len(pr)}  (ANOM-057 flips 0.1 <-> 2.2)")
    # thread-time buckets: interval lines "[thread-time] frame N: K frames, ms/frame: guest X, gxm ..." and slow-frame lines.
    bk = {}
    for l in lines:
        m = re.match(r'\[thread-time\] frame (\d+): (\d+) frames, ms/frame:(.*)', l)
        if m and lo <= int(m.group(1)) <= end:
            for n_, v_ in re.findall(r'(\w+) ([\d.]+)', m.group(3)): bk.setdefault(n_, []).append(float(v_))
    if bk: print("thread-time ms/frame, steady intervals (median / p95 / max): " + "; ".join(f"{k} {st.median(v):.2f}/{pct(v,95):.2f}/{max(v):.2f}" for k, v in bk.items()))
    sl = {}; nsl = 0
    for l in lines:
        m = re.match(r'\[thread-time\] frame (\d+): ([\d.]+) ms \|(.*?)\| threads:', l)
        if m and lo <= int(m.group(1)) <= end and float(m.group(2)) >= 22.0:
            nsl += 1
            for n_, v_ in re.findall(r'(\w+): ([\d.]+)', m.group(3)): sl.setdefault(n_, []).append(float(v_))
    if sl:
        tot = {k: sum(v) for k, v in sl.items()}
        print(f"over-22 ms frames with a [thread-time] line: {nsl}; mean bucket ms in them: " + ", ".join(f"{k} {tot[k]/nsl:.1f}" for k in sorted(tot, key=tot.get, reverse=True)))
PY
    exit ${PIPESTATUS[0]};;

framehash)
    binary=${binary:-build/w2048-recomp-live}; need_bin
    FH_FROM=${FH_FROM:-10560}; FH_TO=${FH_TO:-12000}; rc=0
    fe=(W2048_FRAME_HASH_FROM="$FH_FROM" W2048_FRAME_HASH_TO="$FH_TO" W2048_LIVE_QUIT_TEST="$FH_TO")
    [[ -n ${FH_SKIP_INDICES:-} ]] && fe+=(W2048_SKIP_DRAW_INDICES="$FH_SKIP_INDICES")
    n=${FH_RUNS:-2}
    t0=$(now); pids=()
    for i in $(seq 1 "$n"); do
        ( env "${fe[@]}" W2048_FRAME_HASH="$out/framehash-$i.txt" timeout -k 10 "${tmo:-400}" "$binary" "$eboot" --assets "$assets" \
            --headless --deterministic --attract-timeout 5 --rand-seed 43 >"$out/framehash-$i.stdout" 2>"$out/framehash-$i.stderr" ) &
        pids+=($!)
    done
    for p in "${pids[@]}"; do wait "$p" || rc=1; done
    say "framehash: $n runs in parallel, frames $FH_FROM..$FH_TO, wall $(elapsed "$t0" "$(now)")s"
    for i in $(seq 1 "$n"); do say "run $i: $(wc -l <"$out/framehash-$i.txt" 2>/dev/null || echo 0) frame lines; final: $(tail -n 1 "$out/framehash-$i.txt" 2>/dev/null | cut -c1-90)"; done
    tail -n 1 "$out/framehash-1.stderr" | cut -c1-160 | sed 's/^/  | /' | tee -a "$sumfile" >/dev/null
    if [[ $n -ge 2 ]]; then
        python3 tools/frame_hash_diff.py "$out/framehash-1.txt" "$out/framehash-2.txt" >"$out/diff-repeat.txt"; r=$?
        sed 's/^/  | /' "$out/diff-repeat.txt" | head -n 14 | tee -a "$sumfile" >/dev/null
        say "repeatability (run 1 vs run 2): $([[ $r -eq 0 ]] && echo IDENTICAL || echo DIFFERENT)"; [[ $r -eq 0 ]] || rc=1
    fi
    if [[ -n $baseline ]]; then
        [[ -f $baseline/framehash-1.txt ]] || { say "baseline $baseline/framehash-1.txt missing"; exit 1; }
        python3 tools/frame_hash_diff.py "$baseline/framehash-1.txt" "$out/framehash-1.txt" >"$out/diff-baseline.txt"; r=$?
        sed 's/^/  | /' "$out/diff-baseline.txt" | head -n 14 | tee -a "$sumfile" >/dev/null
        say "vs baseline: $([[ $r -eq 0 ]] && echo IDENTICAL || echo DIFFERENT)"; [[ $r -eq 0 ]] || rc=1
    fi
    say "framehash $([[ $rc -eq 0 ]] && echo PASS || echo FAIL)"; exit $rc;;

fuzz)
    rc=0; t0=$(now)
    JOBS=2 timeout -k 10 "${tmo:-3600}" bash tests/opcode-fuzz/build.sh >"$out/fuzz-build.log" 2>&1 || { say "fuzz build FAILED, see $out/fuzz-build.log"; exit 1; }
    say "fuzz build: $(elapsed "$t0" "$(now)")s"
    t0=$(now)
    timeout -k 10 "${tmo:-3600}" build/opcode-fuzz/fuzz --iterations 16 >"$out/fuzz.out" 2>&1; r=$?
    say "fuzz run: $(elapsed "$t0" "$(now)")s exit $r"
    # fuzz.txt = the body of the "=== mismatches" section (one line per mismatching opcode), sorted.
    awk '/^=== mismatches/{f=1;next} /^=== /{f=0} f && NF && !/mismatching opcodes:/' "$out/fuzz.out" | sort -u > "$out/fuzz.txt"; grep -m1 'mismatching opcodes:' "$out/fuzz.out" | sed 's/^ *//' >> "$sumfile"
    say "mismatching-opcode lines: $(wc -l <"$out/fuzz.txt") (fuzz.txt)"
    head -n 12 "$out/fuzz.txt" | sed 's/^/  | /' | tee -a "$sumfile" >/dev/null
    tail -n 3 "$out/fuzz.out" | sed 's/^/  > /' | tee -a "$sumfile" >/dev/null
    if [[ -n $baseline ]]; then cmp_files fuzz-vs-baseline "$baseline/fuzz.txt" "$out/fuzz.txt" || rc=1; fi
    say "G2 $([[ $rc -eq 0 ]] && echo "OK (set $( [[ -n $baseline ]] && echo equals baseline || echo recorded))" || echo FAIL)"; exit $rc;;

buildcost)
    dir=${pos[0]:-build}
    mapfile -t tf < <(find "$dir" -name '*.time' 2>/dev/null | sort)
    if [[ ${#tf[@]} -eq 0 ]]; then
        say "no *.time files under $dir. Produce them with (full rebuild of the batch, ~12 min, ~10 GB):"
        say "  rm -f build/fn-parts-24-d-y1-c1-e1-b1/*.o ; /usr/bin/time -v make -j4 TIME_UNITS=1   # then rerun buildcost"
        exit 1
    fi
    python3 - "${tf[@]}" <<'PY' | tee -a "$sumfile"
import re, sys, os
rows = []
for p in sys.argv[1:]:
    t = open(p, errors='replace').read()
    rss = re.search(r'Maximum resident set size \(kbytes\): (\d+)', t)
    wall = re.search(r'Elapsed \(wall clock\) time.*?: (?:(\d+):)?(\d+):([\d.]+)', t)
    usr = re.search(r'User time \(seconds\): ([\d.]+)', t)
    if not (rss and wall): continue
    w = (int(wall.group(1) or 0))*3600 + int(wall.group(2))*60 + float(wall.group(3))
    rows.append((os.path.basename(p)[:-5], int(rss.group(1))/1024, w, float(usr.group(1)) if usr else 0))
print(f"{len(rows)} units timed")
for n, r, w, u in rows: print(f"  {n:<28} peak RSS {r:8.0f} MB  wall {w:7.1f} s  user {u:7.1f} s")
if rows:
    print(f"max peak RSS {max(r[1] for r in rows):.0f} MB; sum of unit RSS {sum(r[1] for r in rows):.0f} MB; "
          f"worst 4 concurrent {sum(sorted((r[1] for r in rows), reverse=True)[:4]):.0f} MB (of ~15000 MB at -j4)")
    print(f"sum of unit wall {sum(r[2] for r in rows):.0f} s (sum of user {sum(r[3] for r in rows):.0f} s)")
PY
    exit 0;;

gencheck)
    [[ ${#pos[@]} -eq 2 ]] || { echo "usage: perf_bench.sh gencheck DIR_A DIR_B" >&2; exit 2; }
    if diff -rq --exclude='.emitted-fn*' "${pos[0]}" "${pos[1]}" >"$out/gencheck.diff" 2>&1; then say "gencheck: IDENTICAL (${pos[0]} vs ${pos[1]})"; exit 0; fi
    say "gencheck: DIFFERENT ($(wc -l <"$out/gencheck.diff") files differ/only-in, see $out/gencheck.diff)"
    head -n 8 "$out/gencheck.diff" | sed 's/^/  | /' | tee -a "$sumfile" >/dev/null; exit 1;;

*) usage;;
esac
