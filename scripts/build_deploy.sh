#!/bin/sh
# Developer helper: build the ARM64 GLES binary and sync it to an existing RG DS install.
# Set FNV_DEVICE to the SSH host, e.g. root@rgds. Does not copy any game files.
set -eu
P=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DEV=${FNV_DEVICE:?set FNV_DEVICE to an SSH host}
cd "$P/recomp"
FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=a64gfx python3 -B tools/recomp_build_linux.py
D=out/recomp/linux_aarch64_a64gfx
llvm-objcopy --strip-debug "$D/fnv_linux" "$D/fnv_linux.stripped"
ROOT=/storage/roms/ports
rsync -t --no-perms "$P/scripts/device/Fallout New Vegas.sh" "$DEV:$ROOT/"
rsync -t --no-perms "$P/scripts/device/play.sh" "$P/scripts/device/rgds-wayland.sh" "$DEV:$ROOT/fnv/"
rsync -t --no-perms "$D/fnv_linux.stripped" "$DEV:$ROOT/fnv/fnv_a64gfx"
