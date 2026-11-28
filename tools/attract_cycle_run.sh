#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# attract_cycle_run.sh OUTDIR RECIPE FRAMES TIMEOUT [extra env K=V ...]
# One bounded windowed nav.py run (seed 43, attract-timeout 5) with the long-run instruments on; used for the ANOM-067 load-count
# and clock-offset experiments, e.g.  tools/attract_cycle_run.sh work/x recipe_attract_cycle 17000 600 NAV_CYCLE_LOADS=16
# or  ... recipe_attract_cycle 5000 300 NAV_CYCLE_LOADS=4 W2048_CLOCK_OFFSET_US=1200000000   (SHOT_EVERY=n env sets W2048_SHOT_EVERY)
cd "$(dirname "$0")/.." || exit 1
out=$1; recipe=$2; frames=$3; tmo=$4; shift 4
mkdir -p $out/shots $out/nav-dumps $out/corrupt
env W2048_PACING_LOG=$out/pacing.log W2048_TRACE_RACE=1 W2048_FN_DISPATCH=1 \
  W2048_LIVE_QUIT_TEST=$frames NAV_HOLD_FRAMES=$((frames+20000)) W2048_FLIGHT_LOG=$out/flight.log W2048_FLIGHT_HASH_EVERY=600 \
  W2048_SHOT_EVERY=${SHOT_EVERY:-1000} W2048_SHOT_DIR=$out/shots W2048_CORRUPT_DIR=$out/corrupt W2048_TRACE_MEMLIFE=1 W2048_AUDIO_OUT_LEGACY=1 "$@" \
  setsid -w timeout -k 30 $tmo python3 tools/nav.py run $recipe --attract-timeout 5 --rand-seed 43 --dump-dir $out/nav-dumps --windowed --target-fps 60 \
  >$out/run.stdout 2>$out/run.stderr
echo "exit $?" > $out/exit.txt
