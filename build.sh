#!/usr/bin/env bash
# Turns YOUR Steam copy of Fallout: New Vegas into the files for the handheld, on an x86-64 Linux PC
# (on Windows, build.bat runs this script in WSL). Steps:
#   1. downloads the tools (Arm GNU toolchain, Steamless, fnv_decomp, etcpak, capstone, Debian arm64 SDL2/GLES libraries)
#   2. removes the Steam DRM wrapper from a copy of FalloutNV.exe (Steamless, under Wine; natively on Windows/WSL)
#   3. recompiles the exe to C++ and builds the aarch64 binary
#   4. makes the ETC2 texture pack and the shrunk texture/sound archives
#   5. writes output/: "Fallout New Vegas.sh" and fnv/, which you copy to roms/ports on the SD card yourself
#
# usage: ./build.sh ["<Fallout New Vegas folder>"] [<out folder, default ./output>]
#        Without a folder it looks in your Steam libraries, then asks.
# env:   FNV_JOBS (compile jobs; default: cores, limited to one per ~1.5 GB of RAM), FNV_SKIP_DATA=1 (binary only)
# Nothing from the game ever leaves your machine; everything generated stays in git-ignored folders.
set -euo pipefail

R=$(cd "$(dirname "$0")" && pwd)

find_game() {   # the game in any Steam library on this PC (native, ~/.steam or Flatpak Steam)
  local root lib
  for root in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
    [ -f "$root/steamapps/libraryfolders.vdf" ] || continue
    while IFS= read -r lib; do
      if [ -f "$lib/steamapps/common/Fallout New Vegas/FalloutNV.exe" ]; then
        echo "$lib/steamapps/common/Fallout New Vegas"; return 0
      fi
    done < <(echo "$root"; sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$root/steamapps/libraryfolders.vdf")
  done
  return 0
}

CHECK=0
case "${1:-}" in
  --check) CHECK=1; shift ;;
  -h|--help)
    printf '%s\n' 'Usage: ./build.sh [GAME_DIRECTORY] [OUTPUT_DIRECTORY]' '       ./build.sh --check [GAME_DIRECTORY]'
    exit 0 ;;
esac
if [ "$CHECK" = 1 ] && [ "$#" -gt 1 ]; then
  echo 'usage: ./build.sh --check [GAME_DIRECTORY]' >&2; exit 2
fi
IN_WSL=0
grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null && IN_WSL=1   # Windows Subsystem for Linux

# ---- pinned inputs --------------------------------------------------------------------------------------------------
STEAM_EXE_SHA=3a87f92f011e5dc9179ddf733cf08be2b39ea6e5b7a8a9e3a9a72dafcc1b104d     # Steam FalloutNV.exe 1.4.0.525
UNPACKED_EXE_SHA=84503f801595d4413b7ea0770e9aa372afdb8b02538448bbba050914d889869f  # the same after Steamless
TC_URL=https://developer.arm.com/-/media/Files/downloads/gnu/15.2.rel1/binrel/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu.tar.xz
TC_DIR=toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-aarch64-none-linux-gnu
STEAMLESS_URL=https://github.com/atom0s/Steamless/releases/download/v3.1.0.5/Steamless.v3.1.0.5.-.by.atom0s.zip
DECOMP_URL=https://github.com/momusdigital/fnv_decomp
DECOMP_REV=2b07cb3
ETCPAK_URL=https://github.com/wolfpld/etcpak
ETCPAK_REV=3d716e1550023dc5ff8b602636af8b76584e0b66
CAPSTONE=capstone==5.0.9

step() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---- 0. checks ------------------------------------------------------------------------------------------------------
missing=
TOOLS="clang clang++ ld.lld llvm-objcopy python3 git curl unzip xz tar sha256sum"
[ $IN_WSL = 1 ] || TOOLS="$TOOLS wine"                                  # WSL runs Steamless on Windows itself
for t in $TOOLS; do
  command -v $t >/dev/null || missing="$missing $t"
done
[ -z "$missing" ] || die "missing tools:$missing (see README.md, Requirements)"
echo '#include <zlib.h>' | clang -E -x c - >/dev/null 2>&1 || die "zlib headers missing (zlib1g-dev / zlib)"
python3 -c 'import venv' 2>/dev/null || die "python3 venv module missing (python3-venv)"
[ "$(uname -m)" = x86_64 ] || die "the build machine must be x86-64 Linux"
if [ "$CHECK" = 1 ] && [ "$#" = 0 ]; then
  echo 'Host checks passed (x86-64, tools and headers); no game files checked.'
  exit 0
fi
GAME=${1:-}
if [ -z "$GAME" ]; then
  FOUND=$(find_game)
  [ -t 0 ] || GAME=$FOUND
  if [ -z "$GAME" ] && [ -t 0 ]; then
    echo "Where is Fallout: New Vegas installed? (Steam: right-click the game > Manage > Browse local files)"
    [ -n "$FOUND" ] && echo "Found: $FOUND  (press Enter to use it)"
    read -r -p "Fallout New Vegas folder: " GAME || true
    GAME=${GAME:-$FOUND}
    GAME=${GAME%\"}; GAME=${GAME#\"}; GAME=${GAME%\'}; GAME=${GAME#\'}   # pasted with quotes
  fi
fi
[ -n "$GAME" ] || { echo "usage: ./build.sh \"<Fallout New Vegas folder>\" [out folder]" >&2; exit 1; }
[ -d "$GAME" ] || { echo "error: no such folder: $GAME" >&2; exit 1; }
GAME=$(cd "$GAME" && pwd)
[ -f "$GAME/FalloutNV.exe" ] && [ -f "$GAME/Data/FalloutNV.esm" ] || die "$GAME is not a Fallout New Vegas folder"
[ "$(sha256sum < "$GAME/FalloutNV.exe" | cut -d' ' -f1)" = "$STEAM_EXE_SHA" ] ||
  die 'FalloutNV.exe is not the supported unmodified Steam 1.4.0.525 executable'
if [ "$CHECK" = 1 ]; then
  echo 'Host checks and Steam executable validation passed; no build was started.'
  exit 0
fi
OUT=$(mkdir -p "${2:-$R/output}" && cd "${2:-$R/output}" && pwd)
echo "game:   $GAME"
echo "output: $OUT"
MEM_JOBS=$(awk '/^MemTotal:/ { j = int(($2 / 1024 - 2048) / 1536); print (j < 1 ? 1 : j) }' /proc/meminfo)
JOBS=${FNV_JOBS:-$(( $(nproc) < MEM_JOBS ? $(nproc) : MEM_JOBS ))}

cd "$R"
mkdir -p dl toolchains game work

# ---- 1. tools -------------------------------------------------------------------------------------------------------
step "tools"
if [ ! -x "$TC_DIR/bin/aarch64-none-linux-gnu-g++" ]; then
  echo "Arm GNU toolchain 15.2 (aarch64)"
  curl -fL --progress-bar -o dl/armtc-aarch64.tar.xz "$TC_URL"
  tar -xf dl/armtc-aarch64.tar.xz -C toolchains
fi
if [ ! -d fnv_decomp/.git ]; then git clone -q "$DECOMP_URL" fnv_decomp; fi
git -C fnv_decomp checkout -q "$DECOMP_REV"
if [ ! -d dl/etcpak/.git ]; then git clone -q "$ETCPAK_URL" dl/etcpak; fi
git -C dl/etcpak checkout -q "$ETCPAK_REV"
if [ ! -f dl/steamless/Steamless.CLI.exe ]; then
  curl -fL --progress-bar -o dl/steamless.zip "$STEAMLESS_URL"
  rm -rf dl/steamless && mkdir -p dl/steamless && unzip -q dl/steamless.zip -d dl/steamless
fi
[ -x venv/bin/python ] || python3 -m venv venv
venv/bin/python -c 'import capstone' 2>/dev/null || venv/bin/pip install -q "$CAPSTONE"
[ -f sysroot-aarch64-panfrost/lib/libSDL2-2.0.so.0 ] || python3 -I setup/fetch_sysroot.py sysroot-aarch64-panfrost

# ---- 2. the exe without the Steam wrapper ---------------------------------------------------------------------------
step "FalloutNV.exe"
if [ ! -f game/FalloutNV.exe ] || [ "$(sha256sum < game/FalloutNV.exe | cut -d' ' -f1)" != $UNPACKED_EXE_SHA ]; then
  cp "$GAME/FalloutNV.exe" game/FalloutNV.steam.exe
  rm -f game/FalloutNV.steam.exe.unpacked.exe
  if [ $IN_WSL = 1 ]; then
    # Windows runs Steamless (.NET Framework 4, part of Windows) from its temp folder: .NET does not load plugins from
    # the \\wsl$ network path the Linux files would have
    WT=${FNV_WINTMP:-$(cd /mnt/c 2>/dev/null; cmd.exe /c 'echo %TEMP%' 2>/dev/null | tr -d '\r')}
    [ -n "$WT" ] || die "cannot find the Windows temp folder (is WSL interop enabled?)"
    SL="$(wslpath -a "$WT")/fnv-steamless"
    rm -rf "$SL" && mkdir -p "$SL" && cp -r dl/steamless/. "$SL/" && cp game/FalloutNV.steam.exe "$SL/" && chmod +x "$SL/Steamless.CLI.exe"
    ( cd "$SL" && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      echo "running Steamless on Windows"
      ./Steamless.CLI.exe --quiet "$(wslpath -w "$SL/FalloutNV.steam.exe")" ) || true
    [ -f "$SL/FalloutNV.steam.exe.unpacked.exe" ] ||
      die "Steamless produced no output (needs .NET Framework 4.x; antivirus may have blocked it: see README.md)"
    mv "$SL/FalloutNV.steam.exe.unpacked.exe" game/FalloutNV.exe
    rm -rf "$SL"
  else
    ( cd dl/steamless && cp -f Plugins/Steamless.API.dll Plugins/SharpDisasm.dll . 2>/dev/null || true
      export WINEPREFIX="$R/wineprefix" WINEDEBUG=-all
      echo "running Steamless under Wine (a first run creates the Wine prefix; accept the Wine Mono install if asked)"
      wine Steamless.CLI.exe --quiet "$(winepath -w "$R/game/FalloutNV.steam.exe" 2>/dev/null)" )
    [ -f game/FalloutNV.steam.exe.unpacked.exe ] || die "Steamless produced no output (is Wine Mono installed?)"
    mv game/FalloutNV.steam.exe.unpacked.exe game/FalloutNV.exe
  fi
  [ "$(sha256sum < game/FalloutNV.exe | cut -d' ' -f1)" = $UNPACKED_EXE_SHA ] || die "the unpacked exe is not the expected one"
fi
echo "ok: game/FalloutNV.exe"

# ---- 3. recompile and build -----------------------------------------------------------------------------------------
step "recompiling FalloutNV.exe to C++ (a few minutes)"
cd "$R/recomp"
export FNV_DECOMP="$R/fnv_decomp"
mkdir -p out/recomp
# lift again when the exe, the lifter or its hook/fix-up lists changed (a new hook renames the lifted body: stale
# sources then fail to link with a duplicate symbol)
if [ ! -f out/recomp/recomp_63.cpp ] || [ out/recomp/recomp_63.cpp -ot "$R/game/FalloutNV.exe" ] ||
   [ -n "$(find tools/recomp.py port/recomp -maxdepth 1 -name '*.py' -o -maxdepth 1 -name '*.txt' 2>/dev/null | while read f; do [ "$f" -nt out/recomp/recomp_63.cpp ] && echo "$f"; done)" ]; then
  "$R/venv/bin/python" -B tools/recomp.py --exe "$R/game/FalloutNV.exe" --shards 64
fi
"$R/venv/bin/python" -B tools/gen_import_table.py --exe "$R/game/FalloutNV.exe"
cp -f port/pregen/com_tables.inc port/pregen/d3d9_caps.inc out/recomp/

step "building the aarch64 binary ($JOBS jobs)"
PGO_ENV=
if [ -f "$R/profiles/a64gfx.profdata" ] && [ -d "$R/toolchains/aarch64-clang-rt/lib" ]; then
  PGO_ENV="FNV_PGO=use=$R/profiles/a64gfx.profdata"
fi
# -O3: +3.7% in a busy interior, same elsewhere (device A/B, 2026-12-10)
env FNV_JOBS=$JOBS FNV_OPT=-O3 FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=a64gfx $PGO_ENV python3 -B tools/recomp_build_linux.py
cd "$R"

[ "${FNV_SKIP_DATA:-0}" = 1 ] && { echo "binary: recomp/out/recomp/linux_aarch64_a64gfx/fnv_linux"; exit 0; }

# ---- 4. texture pack and shrunk archives ----------------------------------------------------------------------------
BSAS=()
for b in "Fallout - Textures.bsa" "Fallout - Textures2.bsa" "Update.bsa" \
         "DeadMoney - Main.bsa" "HonestHearts - Main.bsa" "OldWorldBlues - Main.bsa" "LonesomeRoad - Main.bsa" \
         "GunRunnersArsenal - Main.bsa" "CaravanPack - Main.bsa" "ClassicPack - Main.bsa" "MercenaryPack - Main.bsa" \
         "TribalPack - Main.bsa"; do
  [ -f "$GAME/Data/$b" ] && BSAS+=("$GAME/Data/$b")
done
if [ ! -f work/textures.etc2pack ]; then
  step "ETC2 texture pack (20-60 min)"
  OUT="$R/work/texpack-tool" sh recomp/tools/texpack/build.sh
  work/texpack-tool/texpack --out work/textures.etc2pack.part --jobs "$JOBS" "${BSAS[@]}"
  mv work/textures.etc2pack.part work/textures.etc2pack
fi
if [ ! -f "work/mobile/Fallout - Sound.bsa" ]; then
  step "shrunk texture and sound archives"
  venv/bin/python -B recomp/tools/mobile_archives.py --game "$GAME" --cap 256 --out work/mobile.part
  rm -rf work/mobile && mv work/mobile.part work/mobile
fi

# ---- 5. the ports folder --------------------------------------------------------------------------------------------
step "assembling $OUT"
F="$OUT/fnv"
mkdir -p "$F/Data" "$F/docs/My Games/FalloutNV" "$F/docs/FalloutNV"
llvm-objcopy --strip-debug recomp/out/recomp/linux_aarch64_a64gfx/fnv_linux "$F/fnv_a64gfx"
cp -f game/FalloutNV.exe "$GAME/Fallout_default.ini" "$F/"
cp -f scripts/device/play.sh scripts/device/rgds-wayland.sh "$F/"
cp -f "scripts/device/Fallout New Vegas.sh" "$OUT/Fallout New Vegas.sh"
chmod +x "$F/fnv_a64gfx" "$F/play.sh" "$OUT/Fallout New Vegas.sh"
copy() { cp -f --reflink=auto "$1" "$2"; }
for f in "$GAME"/Data/*; do
  n=$(basename "$f")
  case "$n" in
    Video|*.txt) ;;                                           # Bink videos are not supported
    "Fallout - Textures.bsa"|"Fallout - Textures2.bsa"|"Fallout - Sound.bsa") copy "work/mobile/$n" "$F/Data/$n" ;;
    *) if [ -d "$f" ]; then cp -rf --reflink=auto "$f" "$F/Data/"; else copy "$f" "$F/Data/$n"; fi ;;
  esac
done
copy work/textures.etc2pack "$F/textures.etc2pack"
P="$F/docs/FalloutNV/plugins.txt"
if [ ! -f "$P" ]; then
  : > "$P"
  for e in FalloutNV DeadMoney HonestHearts OldWorldBlues LonesomeRoad GunRunnersArsenal \
           CaravanPack ClassicPack MercenaryPack TribalPack; do
    [ -f "$F/Data/$e.esm" ] && printf '%s.esm\r\n' "$e" >> "$P"
  done
fi
step "done"
du -sh --apparent-size "$F" | sed 's/\t.*//; s/^/size: /'
cat <<EOF

Finished. Now copy these two items to the SD card yourself, into the roms/ports folder of the games partition
(the same place as other PortMaster-style ports):

  $OUT/Fallout New Vegas.sh   ->  roms/ports/Fallout New Vegas.sh
  $OUT/fnv/                   ->  roms/ports/fnv/

Then put the card back in the device, refresh the game list (or restart it) and start "Fallout New Vegas" from Ports.
README.md, "Copy to the SD card", has the details. Do not share these files: they are made from your copy of the game.
EOF
