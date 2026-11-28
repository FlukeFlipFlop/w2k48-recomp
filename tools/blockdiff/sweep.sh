#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# Sample the differential at a list of addresses: capture the run's own state at each
# address, then chain that state through dynarmic's JIT and the compiled C and report
# where the two first disagree (or that they do not).
#
# A chain stops at the first import call, because the runtime answers those with the HLE
# layer while the JIT would run the image's own stub - so the useful numbers are "how many
# blocks matched before that", not "the address was reached".
#
# Usage: tools/blockdiff/sweep.sh [--blocks N] [--trail N] ADDR [ADDR...]
#        ADDR is a block's PC without its Thumb bit, as the dispatcher sees it.
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
cd "$root"

blocks=200
trail=48
while [[ ${1:-} == --* ]]; do
    case $1 in
    --blocks) blocks=$2; shift 2 ;;
    --trail) trail=$2; shift 2 ;;
    *) echo "usage: sweep.sh [--blocks N] [--trail N] ADDR [ADDR...]" >&2; exit 2 ;;
    esac
done
if (($# == 0)); then
    echo "usage: sweep.sh [--blocks N] [--trail N] ADDR [ADDR...]" >&2
    exit 2
fi

elf=${ELF:-game/eboot.elf}
runtime=./build/w2048-recomp
diff=./build/blockdiff/blockdiff
run_blocks=${RUN_BLOCKS:-8000000}
mkdir -p build/sweep

printf '| capture at | chain | result |\n|---|---|---|\n'
for address in "$@"; do
    snapshot=build/sweep/state-$address.txt
    log=$($runtime "$elf" --assets build/game/data --blocks "$run_blocks" --spin-limit 0 \
        --snapshot-at "0x$address" --snapshot-file "$snapshot" --snapshot-trail "$trail" 2>&1)
    matches=$(sed -n 's/^snapshot        : \([0-9]*\) matches.*/\1/p' <<<"$log")
    if [[ ${matches:-0} == 0 || ! -f $snapshot ]]; then
        printf '| 0x%s | - | never reached in %s blocks |\n' "$address" "$run_blocks"
        rm -f "$snapshot"
        continue
    fi
    out=$($diff "$snapshot" --blocks "$blocks" 2>&1)
    compared=$(sed -n 's/^blocks compared   : \([0-9]*\) matched, \([0-9]*\) diverged/\1 matched, \2 diverged/p' <<<"$out")
    stop=$(sed -n 's/^stopped           : //p' <<<"$out" | cut -c1-90)
    verdict=$(sed -n 's/^verdict           : //p' <<<"$out")
    printf '| 0x%s | %s | %s |\n' "$address" "$compared" "${verdict:-$stop}"
    rm -f "$snapshot"
done
