#!/usr/bin/env python3
"""Build the Linux version of the whole-game recompiler: out/recomp/recomp_NN.cpp (tools/recomp.py), the portable
runtime + PAL, and port/recomp/host_linux.cpp, targeting aarch64 by default for RG DS; cross-compiled with clang against the Arm GNU toolchain.

The binary is linked above the exe's image (0x00400000-0x0140d000), which host_linux.cpp maps at its own addresses.
A shard whose source, headers and flags are unchanged keeps its object.

env: FNV_ARM_TC   the Arm GNU toolchain folder (arm-gnu-toolchain-*-x86_64-aarch64-none-linux-gnu)
     FNV_OPT      optimisation (default -O2)
     FNV_LTO=1    ThinLTO across shards
     FNV_CC=gcc   compile and link with the Arm GNU toolchain's g++ instead of clang++ (armhf/aarch64; still links with lld)
     FNV_GFX=1    add the SDL2 + GLES front end (host_linux_gfx.cpp), linked against FNV_GFX_SYSROOT libraries
usage: python tools/recomp_build_linux.py [--jobs N] [--out out/recomp/linux_aarch64]
"""
import argparse
import hashlib
import os
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'out/recomp'
# aarch64 is the RG DS target; armhf and i686 are generic development targets.
FNV_TARGET = os.environ.get('FNV_TARGET', 'aarch64')
if FNV_TARGET not in {'aarch64', 'armhf', 'i686'}:
    raise SystemExit('FNV_TARGET must be aarch64, armhf or i686')
I686 = FNV_TARGET == 'i686'
AARCH64 = FNV_TARGET == 'aarch64'
TRIPLE = 'aarch64-none-linux-gnu' if AARCH64 else 'arm-none-linux-gnueabihf'
TC = Path(os.environ.get('FNV_ARM_TC', ROOT.parent / ('toolchains/arm-gnu-toolchain-15.2.rel1-x86_64-' + TRIPLE)))
SYSROOT = TC / TRIPLE / 'libc'
GFX = os.environ.get('FNV_GFX') == '1'
# the device's SDL2/EGL/GLESv2 (copied from it, for linking) and the matching headers; one per userland
# aarch64 links against Mesa's glvnd libEGL.so.1/libGLESv2.so.2 (sysroot-aarch64-panfrost): the same sonames as the Mali
# blob's, so one binary runs on either driver ROCKNIX has active (on the blob, the gl* symbols resolve at run time
# through its libGLESv2 -> libmali-hook -> libmali; measured at full speed). sysroot-aarch64 (the blob's libraries,
# linked with -lmali) still works as FNV_GFX_SYSROOT but then needs the blob.
GFX_SYSROOT = Path(os.environ.get('FNV_GFX_SYSROOT', ROOT.parent / ('sysroot-aarch64-panfrost' if FNV_TARGET == 'aarch64' else 'sysroot-armhf')))
HEADERS = [ROOT / 'port/recomp/fnv_recomp.h', ROOT / 'port/recomp/fnv_recomp_host.h', ROOT / 'port/runtime/fnv_lift_ops.h',
           ROOT / 'port/recomp/pal.h', ROOT / 'port/recomp/pal_com.h', OUT / 'import_table.inc', OUT / 'com_tables.inc',
           ROOT / 'port/recomp/pal_d3d9.h', ROOT / 'port/recomp/pal_sound.h', OUT / 'd3d9_caps.inc']
PORT = ['fnv_recomp_rt.cpp', 'fnv_intrinsics.cpp', 'pal_kernel.cpp', 'pal_fs_std.cpp', 'pal_com.cpp', 'pal_user.cpp',
        'pal_input.cpp', 'pal_start.cpp', 'pal_dsound.cpp', 'pal_d3d9.cpp', 'pal_d3dx.cpp', 'pal_dshow.cpp', 'host_linux.cpp',
        'fnv_hooks.cpp']
if GFX:
    PORT += ['host_linux_gfx.cpp', 'gfx_gles.cpp', 'gfx_d3dbc.cpp']
# the ETC2 encoder for textures missing from the pack (gfx_texpack.h): etcpak (BSD-3) in dl/etcpak, if present
ETCPAK = ROOT.parent / 'dl/etcpak'
EXTRA_SRCS = [ETCPAK / f for f in ('ProcessRGB.cpp', 'Tables.cpp', 'Dither.cpp')] if GFX and (ETCPAK / 'ProcessRGB.cpp').exists() else []
# i686: the same program as a 32-bit x86 Linux process on the build machine, for debugging (fast, local data).
# aarch64: the device's 64-bit userland. Linked low (LDFLAGS --image-base=0x20000000) so host statics and the glibc
# brk heap stay below 4 GB and the guest u32 pointers the PAL stores stay lossless; NEON is baseline on aarch64.
if I686:
    TARGET = ['--target=i686-pc-linux-gnu', '-march=pentium4', '-msse2', '-mfpmath=sse']
elif AARCH64:
    TARGET = ['--target=aarch64-none-linux-gnu', '--sysroot=' + str(SYSROOT), '--gcc-toolchain=' + str(TC),
              '-mcpu=cortex-a55']
else:
    TARGET = ['--target=' + TRIPLE, '--sysroot=' + str(SYSROOT), '--gcc-toolchain=' + str(TC),
              '-march=armv8-a', '-mfpu=neon-fp-armv8', '-mfloat-abi=hard', '-marm']
GCC = os.environ.get('FNV_CC') == 'gcc'
CXX = 'clang++'
if GCC:
    if I686:
        raise SystemExit('FNV_CC=gcc: armhf/aarch64 only')
    if os.environ.get('FNV_PGO'):
        raise SystemExit('FNV_CC=gcc: FNV_PGO uses clang profiles')
    CXX = str(TC / 'bin' / (TRIPLE + '-g++'))      # knows its own sysroot
    TARGET = [f for f in TARGET if not f.startswith(('--target=', '--sysroot=', '--gcc-toolchain='))]
CFLAGS = TARGET + [os.environ.get('FNV_OPT', '-O2'), '-fno-strict-aliasing', '-fwrapv', '-fno-delete-null-pointer-checks',
                   ] + ([] if GCC else ['-fno-strict-float-cast-overflow']) + ['-ffp-contract=off', '-fno-pie', '-fno-stack-protector', '-fno-stack-protector', '-c', '-w', '-pthread',
                   '-std=c++17', '-g1', '-I' + str(ROOT / 'port/recomp')]
CFLAGS += os.environ.get('FNV_CFLAGS', '').split()       # experiments, e.g. FNV_CFLAGS=-mthumb FNV_VARIANT=thumb
if GFX:
    CFLAGS += ['-DFNV_GFX=1', '-isystem', str(GFX_SYSROOT / 'include'), '-isystem', str(GFX_SYSROOT / 'include/SDL2')]
    if EXTRA_SRCS:
        CFLAGS += ['-DFNV_ETCPAK=1', '-isystem', str(ETCPAK)]
LTO = os.environ.get('FNV_LTO') == '1'
# i686 links fully static: the benchmark machine has no 32-bit userland
LDFLAGS = TARGET + ['-fuse-ld=lld', '-no-pie', '-pthread'] + (['-static'] if I686 else ['-static-libstdc++', '-static-libgcc']) + [
                    # above the exe image and the fixed-address area's likely home; shared libraries go high
                    '-Wl,--image-base=0x20000000', '-Wl,-z,noexecstack', '-Wl,--gc-sections', '-Wl,--icf=safe']
# Optional symbol order from an explicitly supplied profile; no board-specific profile is bundled.
ORDER = os.environ.get('FNV_ORDER', '0')
if ORDER != '0' and Path(ORDER).exists() and '--symbol-ordering-file' not in os.environ.get('FNV_LDFLAGS', ''):
    LDFLAGS += ['-Wl,--symbol-ordering-file=' + ORDER]
if LTO:
    CFLAGS.append('-flto=thin')
    LDFLAGS += ['-flto=thin', '-Wl,--thinlto-jobs=%d' % int(os.environ.get('FNV_JOBS', os.cpu_count() or 8))]
else:
    CFLAGS += ['-ffunction-sections']
# PGO. The distro clang ships libclang_rt.profile only for x86_64/i386 and will not fall back to GCC's libgcov
# (verified: -fprofile-generate and --coverage both demand their own runtime even with -rtlib=libgcc), so the aarch64
# runtime is extracted from the official LLVM release (Linux ARM64, version-matched to clang) into a resource-dir
# overlay: toolchains/aarch64-clang-rt (builtin headers symlinked to the system's, lib/<triple>/ holds the runtime).
# FNV_PGO=generate instruments (run on the device with LLVM_PROFILE_FILE to collect .profraw, then llvm-profdata
# merge); FNV_PGO=use[=/path/merged.profdata] consumes it. Re-extract the overlay after a clang upgrade.
PGO = os.environ.get('FNV_PGO', '')
if PGO:
    RTDIR = {'aarch64': ROOT.parent / 'toolchains/aarch64-clang-rt',
             'armhf': ROOT.parent / 'toolchains/armhf-clang-rt'}.get(FNV_TARGET)
    if RTDIR is None or not (RTDIR / 'lib').is_dir():
        raise SystemExit('FNV_PGO: no profiling-runtime overlay for target %r (expected %s; see toolchains/aarch64-clang-rt)'
                         % (FNV_TARGET, RTDIR))
    CFLAGS += ['-resource-dir', str(RTDIR)]
    LDFLAGS += ['-resource-dir', str(RTDIR)]
    if PGO == 'generate':
        CFLAGS += ['-fprofile-generate']
        LDFLAGS += ['-fprofile-generate']
    elif PGO == 'use' or PGO.startswith('use='):
        prof = PGO[4:] if PGO.startswith('use=') else str(OUT / 'merged.profdata')
        CFLAGS += ['-fprofile-use=' + prof, '-fprofile-correction']
    else:
        raise SystemExit('FNV_PGO: use "generate" or "use[=/path/merged.profdata]"')
if GFX:
    LDFLAGS += ['-L' + str(GFX_SYSROOT / 'lib'), '-Wl,-rpath-link,' + str(GFX_SYSROOT / 'lib'),
                '-Wl,--allow-shlib-undefined', '-lSDL2', '-lEGL', '-lGLESv2']
    # the device's aarch64 GLES is the Mali blob behind a thin libGLESv2 (libGLESv2 -> libmali-hook -> libmali): the gl*
    # symbols are defined in libmali only, and lld does not search a library's own dependencies
    if (GFX_SYSROOT / 'lib/libmali.so').exists():
        LDFLAGS += ['-lmali']


def compile_one(args):
    src, obj, key = args
    stamp = Path(str(obj) + '.key')
    if obj.exists() and stamp.exists() and stamp.read_text() == key:
        return src, True, '', 0.0
    t = time.time()
    r = subprocess.run([CXX] + CFLAGS + [str(src), '-o', str(obj)], capture_output=True, text=True, errors='replace')
    if r.returncode:
        return src, False, (r.stdout + r.stderr)[-4000:], 0.0
    stamp.write_text(key)
    return src, True, '', time.time() - t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--jobs', type=int, default=int(os.environ.get('FNV_JOBS', os.cpu_count())))
    ap.add_argument('--out', type=Path, default=OUT / (('linux_i686' if I686 else ('linux_aarch64' if AARCH64 else 'linux_armhf')) +
                                                       ('_' + os.environ['FNV_VARIANT'] if os.environ.get('FNV_VARIANT') else '')))
    ap.add_argument('--only-port', action='store_true', help='compile the runtime/PAL/host only (no shards, no link)')
    a = ap.parse_args()
    t0 = time.time()
    hdr = hashlib.sha1(b''.join(h.read_bytes() for h in HEADERS) + ' '.join(CFLAGS).encode()).hexdigest()
    srcs = [ROOT / 'port/recomp' / p for p in PORT] + EXTRA_SRCS
    if not a.only_port:
        srcs += sorted(OUT.glob('recomp_*.cpp'))
    objdir = a.out / ('obj_lto' if LTO else 'obj')
    objdir.mkdir(parents=True, exist_ok=True)
    jobs = [(s, objdir / (s.stem + '.o'), hashlib.sha1(s.read_bytes()).hexdigest() + hdr) for s in srcs]
    # biggest first, so the long shards do not start last
    jobs.sort(key=lambda j: -j[0].stat().st_size)
    failed, slow = [], []
    with ThreadPoolExecutor(a.jobs) as ex:
        for src, ok, err, dt in ex.map(compile_one, jobs):
            if not ok:
                failed.append(src)
                print('compile failed: %s\n%s' % (src, err), flush=True)
            elif dt > 60:
                slow.append('%s %.0fs' % (src.name, dt))
    if slow:
        print('slow: ' + ', '.join(slow))
    if failed:
        raise SystemExit('%d sources failed' % len(failed))
    print('compiled %d sources in %.0f s' % (len(jobs), time.time() - t0), flush=True)
    if a.only_port:
        return
    exe = a.out / 'fnv_linux'
    objs = sorted(str(j[1]) for j in jobs)
    r = subprocess.run([CXX] + LDFLAGS + os.environ.get('FNV_LDFLAGS', '').split() + objs + ['-o', str(exe)],
                       capture_output=True, text=True, errors='replace')
    if r.returncode:
        print('\n'.join(l[:300] for l in (r.stdout + r.stderr).splitlines()[:60]))
        raise SystemExit('link failed')
    print('linked %s (%.1f MB) in %.0f s total' % (exe, exe.stat().st_size / 1e6, time.time() - t0), flush=True)


if __name__ == '__main__':
    main()
