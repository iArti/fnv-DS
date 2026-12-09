#!/bin/sh
# Run on RG DS under ROCKNIX; leave Sway up and restore EmulationStation on exit.
D=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 1
cd "$D" || exit 1
exec >"$D/play.out" 2>&1
. "$D/rgds-wayland.sh"
fnv_wayland || exit 1
printf '[rgds] runtime=%s wayland=%s video=%s display_index=%s\n' \
    "${XDG_RUNTIME_DIR:-}" "$WAYLAND_DISPLAY" "$SDL_VIDEODRIVER" "${FNV_DISPLAY_INDEX:-auto}"
[ -f ./fnv_a64gfx ] && [ -r ./FalloutNV.exe ] && [ -r ./Data/FalloutNV.esm ] || {
    echo 'RG DS: incomplete port folder (binary, FalloutNV.exe or Data/FalloutNV.esm missing).' >&2
    exit 1
}
chmod +x ./fnv_a64gfx || exit 1
es_stopped=0
game_pid=
restore_es() {
    if [ "$es_stopped" -eq 1 ]; then
        systemctl start essway.service || echo 'RG DS: could not restart EmulationStation.' >&2
    fi
}
stop_game() {
    if [ -n "$game_pid" ]; then
        kill "$game_pid" 2>/dev/null || :
        wait "$game_pid" 2>/dev/null || :
    fi
    exit 1
}
trap restore_es EXIT
trap stop_game HUP INT TERM
if systemctl is-active --quiet essway.service; then
    es_stopped=1
    systemctl stop essway.service || exit 1
fi
./fnv_a64gfx --exe "$D/FalloutNV.exe" --docs "$D/docs" --log "$D/play.log" &
game_pid=$!
wait "$game_pid"
exit $?
