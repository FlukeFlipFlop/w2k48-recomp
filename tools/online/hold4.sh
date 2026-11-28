#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors

# hold4.sh - a four-instance online session with a fixed event, held long, for a piloted (and optionally recorded) race (online-51, online-52).
#
#   tools/online/hold4.sh [EVENT]                EVENT = --online-event value (ID[:SEED]); default $EVENT or 0xc63f (Capital Reach, Race)
#   MANUAL=1 tools/online/hold4.sh [EVENT]       MANUAL mode (below)
# env: HOLD=900        seconds each instance is held (timeout -k) - default 15 min
#      GAP=35          seconds between instance starts in the scripted mode (host first, joiners 2..4 staggered)
#      RECORD=1        scripted mode: start the host through `nav.py record --after recipe_online_login` so the user's input is saved (session
#                      under $D/record); F10 twice in the host window finishes and saves. Without RECORD the host is `nav.py run --windowed`
#      HOSTPRE=3600    RECORD=1: frames the scripted prefix holds after the EULA before the user gets the pad (lobby reached ~3000)
#      HOSTREPLAY=<dir> scripted mode: the host replays a recorded session (`nav.py replay <dir>`, from boot; build one from a MANUAL run's
#                      record1 with the screen gates of a generated replay script) instead of recipe_online_login;
#                      the session dir is copied to $D/hostreplay first (a replay writes into its session); use GAP=12 so the joiners reach
#                      the lobby while the host is still in its menus (online-53)
#      HOSTRECIPE=<file> scripted mode: the host's menus are recipe_online_login's (NAV_LOGIN_FRAMES=1), then this recipe file's in-race part
#                      (online-53: a recipe file screen-gated on InGame2048); the from-boot
#                      HOSTREPLAY drifted in the menus (stuck on the EULA) and is not recommended
#      D=<dir>         run dir (default build/logs/hold4-<time>)
#      HOSTENV="A=1 B=2"  extra environment for the host instance only (e.g. W2048_LIVE_INPUT_PUSHKEYS for a scripted check)
#      SERVERS=0       do not start/stop the servers (they are already up)
#      LAYOUT=0        do not place the windows (default: a 2x2 grid of 960x544 client areas at WIN_X0,WIN_Y0 (0,0), pitch WIN_DX,WIN_DY
#                      (970,600): host top-left, #2 top-right, #3 bottom-left, #4 bottom-right; needs 1940x1200 of desktop)
#                      Placement is a request: COSMIC (Wayland) ignores it for XWayland windows, drag them apart by hand there.
#      SDL_VIDEODRIVER on a Wayland desktop a client cannot place its own window; this script then runs the instances on XWayland
#                      (SDL_VIDEODRIVER=x11) unless you set it. SDL_VIDEODRIVER=wayland keeps native Wayland (placement ignored).
# Instance 1 = the host (127.0.0.2, name W2048, default save, REAL audio). Instances 2-4 (127.0.0.3.., W2048B/C/D, own save copies) are
# windowed too and always `--audio-backend null`. Scripted mode: instances 2-4 get W2048_LIVE_NO_GAMEPAD=1 (no real pad), only the host reads the pad
# (while focused); the keyboard reaches whichever window has focus. Every instance gets the same --online-event (W2048_ONLINE_EVENT), traces
# W2048_TRACE_LOBBY, dumps every ~270 frames into $D/dumps<i>/. Server logs are copied to $D at the end.
# MANUAL=1: servers + four plain windows started together, no scripted prefix: YOU drive each one (skip video, EULA, ONLINE CAMPAIGN; the host
#      first). Each instance runs under `nav.py record --after none --session $D/record<i>` (from boot), so its menu inputs are saved
#      separately; press F10 TWICE (within 2 s) in a window to save that instance's recording and close it. The real pad drives only the
#      window that has focus (W2048_LIVE_GAMEPAD_FOCUS=1 on all four); the keyboard already follows focus. How to turn a recording into a
#      replayable per-instance menu segment: docs/notes/multiplayer-online.md "online-52".
# Cleanup (online-52): the instances run in their own process groups (setsid); on Ctrl-C, SIGTERM, SIGHUP (terminal closed), an error or a
# normal end the trap copies the server logs into $D, kills every instance's whole group (nav.py + timeout + w2048-recomp-live), stops the
# servers and prints pgrep (must be empty).
# Run from w2048-recomp/. Never passes --rand-seed (refused with --online, D63).
set -u
R=$(cd "$(dirname "$0")/../.." && pwd)
S=${S_DIR:-$R/../w2048-online-server}
EV=${1:-${EVENT:-0xc63f}}
HOLD=${HOLD:-900}; GAP=${GAP:-35}; RECORD=${RECORD:-0}; HOSTPRE=${HOSTPRE:-3600}; MANUAL=${MANUAL:-0}
LAYOUT=${LAYOUT:-1}; WIN_X0=${WIN_X0:-0}; WIN_Y0=${WIN_Y0:-0}; WIN_DX=${WIN_DX:-970}; WIN_DY=${WIN_DY:-600}
D=${D:-$R/build/logs/hold4-$(date +%Y%m%d-%H%M%S)}; mkdir -p "$D"
FR=$(( HOLD * 60 ))                       # frames to hold: more than the timeout allows; timeout -k ends the run
NAMES=(W2048 W2048B W2048C W2048D)
[ "$MANUAL" = 1 ] && GAP=0
# a Wayland client cannot place its window: run on XWayland unless the user chose
if [ -z "${SDL_VIDEODRIVER:-}" ] && [ -n "${WAYLAND_DISPLAY:-}" ] && [ -n "${DISPLAY:-}" ] && [ "$LAYOUT" != 0 ]; then export SDL_VIDEODRIVER=x11; fi
echo "hold4: event=$EV hold=${HOLD}s gap=${GAP}s record=$RECORD manual=$MANUAL layout=$LAYOUT video=${SDL_VIDEODRIVER:-default} dir=$D" | tee "$D/hold4.txt"

PGIDS=(); CLEANED=0
cleanup() {
  [ "$CLEANED" = 1 ] && return; CLEANED=1
  trap '' INT TERM HUP
  echo "hold4: cleaning up"
  # server logs first (the servers' own logs survive their stop, but the copy is what the run dir keeps)
  if [ "${SERVERS:-1}" != 0 ]; then
    cp "$S/run/horizon.log" "$D/horizon.log" 2>/dev/null; cp "$S/run/svo.log" "$D/svo.log" 2>/dev/null
  fi
  local g
  for g in "${PGIDS[@]}"; do kill -TERM -- "-$g" 2>/dev/null; done
  # nav.py needs a moment to export a recording on SIGTERM; then the whole groups die
  for _ in 1 2 3 4 5 6; do
    local alive=0
    for g in "${PGIDS[@]}"; do pgrep -g "$g" >/dev/null 2>&1 && alive=1; done
    [ $alive = 0 ] && break; sleep 0.5
  done
  for g in "${PGIDS[@]}"; do kill -KILL -- "-$g" 2>/dev/null; done
  if [ "${SERVERS:-1}" != 0 ]; then "$S/tools/server.sh" stop >/dev/null 2>&1; fi
  echo "hold4: done; leftover processes (must be empty):"
  pgrep -fa "[w]2048-recomp-live|[d]otnet|[l]obby.py|[n]av.py" | head
}
trap cleanup EXIT
trap 'echo "hold4: interrupted"; exit 130' INT
trap 'echo "hold4: terminated"; exit 143' TERM
trap 'echo "hold4: hangup"; exit 129' HUP
nap() { sleep "$1" & wait $!; }          # a trap runs at once instead of after a foreground sleep

if [ "${SERVERS:-1}" != 0 ]; then
  "$S/tools/server.sh" stop >/dev/null 2>&1; "$S/tools/server.sh" start all > "$D/server.txt" 2>&1
  nap 12
fi
COMMON="W2048_ONLINE_EVENT=$EV W2048_TRACE_LOBBY=1 W2048_TRACE_ONLINE=1 W2048_TRACE_NET=1 W2048_TRACE_NET_BYTES=64 W2048_ENGINE_LOGS=1 W2048_TRACE_BOOT_TASKS=1"
ONL="--online --online-muis 127.0.0.1 --online-svo 127.0.0.1"   # online-56: enable + both names to the local servers (no host DNS)
cd "$R"
for i in 1 2 3 4; do
  name=${NAMES[$((i-1))]}
  PER="W2048_ADHOC_ADDR=127.0.0.$((i+1))"; UN=""
  if [ "$LAYOUT" != 0 ]; then
    PER="$PER W2048_WINDOW_POS=$(( WIN_X0 + ((i-1) % 2) * WIN_DX )),$(( WIN_Y0 + ((i-1) / 2) * WIN_DY ))"
  fi
  if [ $i -gt 1 ]; then
    rm -rf "$D/save$i"; cp -r "$R/build/game/savedata" "$D/save$i"
    PER="$PER W2048_SAVEDATA_DIR=$D/save$i"; UN="--online-username $name --audio-backend null"
    [ "$MANUAL" = 1 ] || PER="$PER W2048_LIVE_NO_GAMEPAD=1"
  else
    PER="$PER ${HOSTENV:-}"
  fi
  [ "$MANUAL" = 1 ] && PER="$PER W2048_LIVE_GAMEPAD_FOCUS=1"
  [ $i -eq 1 ] && [ "$MANUAL" != 1 ] && PER="$PER W2048_LIVE_GAMEPAD_FOCUS=1"
  # joiners log in 'GAP*(i-1)' seconds later; they stop when HOLD is over for the host, so shorten their timeout accordingly
  TMO=$(( HOLD - GAP * (i - 1) + 60 ))
  # setsid: the instance is its own process group, so cleanup() can kill nav.py, timeout and the live binary together
  if [ "$MANUAL" = 1 ]; then
    setsid env $COMMON $PER timeout -k 15 $TMO python3 tools/nav.py record --after none --attract-timeout 5 --session "$D/record$i" $ONL $UN \
      > "$D/nav$i.log" 2>&1 &
  elif [ $i -eq 1 ] && [ -n "${HOSTRECIPE:-}" ]; then
    setsid env $COMMON $PER NAV_LOGIN_FRAMES=1 \
      timeout -k 15 $TMO python3 tools/nav.py run "$HOSTRECIPE" --attract-timeout 5 --windowed --dump-dir "$D/dumps$i" $ONL $UN \
      > "$D/nav$i.log" 2>&1 &
  elif [ $i -eq 1 ] && [ -n "${HOSTREPLAY:-}" ]; then
    rm -rf "$D/hostreplay"; cp -r "$HOSTREPLAY" "$D/hostreplay"
    setsid env $COMMON $PER \
      timeout -k 15 $TMO python3 tools/nav.py replay "$D/hostreplay" --windowed --dump-dir "$D/dumps$i" $ONL \
      > "$D/nav$i.log" 2>&1 &
  elif [ $i -eq 1 ] && [ "$RECORD" = 1 ]; then
    setsid env $COMMON $PER NAV_LOGIN_FRAMES=$HOSTPRE \
      timeout -k 15 $TMO python3 tools/nav.py record --after recipe_online_login --attract-timeout 5 --session "$D/record" $ONL \
      > "$D/nav$i.log" 2>&1 &
  else
    setsid env $COMMON $PER NAV_LOGIN_FRAMES=$FR \
      timeout -k 15 $TMO python3 tools/nav.py run recipe_online_login --attract-timeout 5 --windowed --dump-dir "$D/dumps$i" $ONL $UN \
      > "$D/nav$i.log" 2>&1 &
  fi
  PGIDS+=("$!")
  [ $i -lt 4 ] && [ "$GAP" != 0 ] && nap "$GAP"
done
[ "$MANUAL" = 1 ] && echo "hold4: MANUAL - four windows: host (W2048) top-left, W2048B top-right, W2048C bottom-left, W2048D bottom-right. F10 twice saves+closes a window; Ctrl-C here stops everything."
wait
exit 0
