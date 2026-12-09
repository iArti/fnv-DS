#!/bin/sh
# Runs ON THE DEVICE. Graphics run: stops EmulationStation (Sway keeps running), starts the game as a Wayland
# client, takes grim screenshots at the given seconds after start, then stops the game and gives the screen back.
# usage: devgfx.sh <tag> <binary> "<seconds ...>" [ENV=value ...]; screenshots: /tmp/shot_<tag>_<s>.png, log /tmp/fnv_<tag>.log
TAG=$1; B=$2; SHOTS=$3; shift; shift; shift
[ -z "$DEVBENCH_LOCKED" ] && exec env DEVBENCH_LOCKED=1 flock /tmp/devbench.lock sh "$0" "$TAG" "$B" "$SHOTS" "$@"
cd /storage/roms/ports/fnv
. ./rgds-wayland.sh
fnv_wayland || exit 1
systemctl stop essway.service || exit 1
rm -f /tmp/fnv_$TAG.log /tmp/shot_${TAG}_*.png
env FNV_START=${FNV_START:-quick} "$@" timeout 600 $B --exe /storage/roms/ports/fnv/FalloutNV.exe --docs /storage/roms/ports/fnv/docs --log /tmp/fnv_$TAG.log >/tmp/fnv_${TAG}.out 2>&1 &
PID=$!
T0=$(date +%s)
for s in $SHOTS; do
  while [ $(( $(date +%s) - T0 )) -lt $s ]; do
    sleep 1
    kill -0 $PID 2>/dev/null || break
  done
  kill -0 $PID 2>/dev/null || { echo "game exited at $(( $(date +%s) - T0 )) s"; break; }
  grim /tmp/shot_${TAG}_$s.png && echo "shot at $s s"
done
kill $PID 2>/dev/null; sleep 1; pkill -f "$B --exe" 2>/dev/null
sleep 2; pkill -9 -f "$B --exe" 2>/dev/null   # a deadlocked game ignores SIGTERM and would hold the lock
[ "$(pgrep -f 'flock /tmp/devbench.lock' | wc -l)" -le 1 ] && systemctl start essway.service
grep -E "\[gfx\]|signal|stopping" /tmp/fnv_$TAG.log | head -40
exit 0
