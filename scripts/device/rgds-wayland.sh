#!/bin/sh
# Source this script, then call fnv_wayland. Keep Sway running on RG DS.
fnv_wayland() {
    if [ -z "${XDG_RUNTIME_DIR:-}" ]; then
        for runtime in /var/run/0-runtime-dir "/run/user/$(id -u)"; do
            [ -d "$runtime" ] || continue
            for socket in "$runtime"/wayland-*; do
                [ -S "$socket" ] || continue
                XDG_RUNTIME_DIR=$runtime
                break 2
            done
        done
    fi
    if [ -n "${WAYLAND_DISPLAY:-}" ]; then
        case "$WAYLAND_DISPLAY" in
            /*) socket=$WAYLAND_DISPLAY ;;
            *) socket=${XDG_RUNTIME_DIR:-/nonexistent}/$WAYLAND_DISPLAY ;;
        esac
        [ -S "$socket" ] || {
            printf 'RG DS: Wayland socket not found: %s\n' "$socket" >&2
            return 1
        }
    elif [ -n "${XDG_RUNTIME_DIR:-}" ]; then
        for socket in "$XDG_RUNTIME_DIR"/wayland-*; do
            [ -S "$socket" ] || continue
            if [ -n "${WAYLAND_DISPLAY:-}" ]; then
                printf 'RG DS: multiple Wayland sockets in %s; set WAYLAND_DISPLAY explicitly.\n' "$XDG_RUNTIME_DIR" >&2
                return 1
            fi
            WAYLAND_DISPLAY=${socket##*/}
        done
    fi
    if [ -z "${WAYLAND_DISPLAY:-}" ]; then
        printf 'RG DS: no active Wayland socket; start the ROCKNIX frontend first.\n' >&2
        return 1
    fi
    SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-wayland}
    export XDG_RUNTIME_DIR WAYLAND_DISPLAY SDL_VIDEODRIVER
}
