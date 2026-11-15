#!/bin/sh
# Build target libraries. The host compiler and binutils come from build_toolchain.sh.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work="$root/.toolchain"
prefix="$work/denver-or1k"
sources="$work/sources"
jobs=${DENVER_BUILD_JOBS:-8}
archive=newlib-4.5.0.20241231.tar.gz
export PATH="$prefix/bin:$PATH"
flags="-Os -fPIC -ffunction-sections -fdata-sections -fno-delayed-branch -include $root/denver_target.h"
if [ ! -f "$sources/$archive" ]; then
    curl -fLsS --retry 2 "https://sourceware.org/pub/newlib/$archive" -o "$sources/$archive.part"
    mv "$sources/$archive.part" "$sources/$archive"
fi
printf '%s  %s\n' 33f12605e0054965996c25c1382b3e463b0af91799001f5bb8c0630f2ec8c852 "$sources/$archive" | shasum -a 256 -c -
test -d "$sources/${archive%.tar.gz}" || tar -xf "$sources/$archive" -C "$sources"
gcc_machine="$sources/gcc-14.3.0/libgcc/config/or1k"
cp "$root/denver_libgcc_si.c" "$gcc_machine/denver-si.c"
python3 - "$gcc_machine/t-or1k" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
text = p.read_text()
old = "LIB1ASMSRC = or1k/lib1funcs.S\nLIB1ASMFUNCS = __mulsi3 __udivsi3 __divsi3 __umodsi3 __modsi3"
new = "LIB2ADD += $(srcdir)/config/or1k/denver-si.c"
if old in text:
    p.write_text(text.replace(old, new))
elif new not in text:
    raise SystemExit("Unexpected OpenRISC libgcc source list")
PY

# Newlib does not need the simulator's libgloss startup or syscall stubs.
mkdir -p "$work/build-newlib"
(
    cd "$work/build-newlib"
    if [ ! -f Makefile ]; then
        "$sources/${archive%.tar.gz}/configure" --target=or1k-elf --prefix="$prefix" \
            --disable-multilib --disable-nls --disable-newlib-multithread \
            --disable-newlib-supplied-syscalls --enable-newlib-reent-small \
            --enable-newlib-io-long-long
    fi
    make -j"$jobs" MAKEINFO=true CFLAGS_FOR_TARGET="$flags" all-target-newlib
    make MAKEINFO=true CFLAGS_FOR_TARGET="$flags" install-target-newlib
)
(
    cd "$work/build-gcc"
    make -j"$jobs" MAKEINFO=true CFLAGS_FOR_TARGET="$flags" all-target-libgcc
    make MAKEINFO=true CFLAGS_FOR_TARGET="$flags" install-target-libgcc
    make -j"$jobs" MAKEINFO=true CFLAGS_FOR_TARGET="$flags" \
        CXXFLAGS_FOR_TARGET="$flags" all-target-libstdc++-v3
    make MAKEINFO=true CFLAGS_FOR_TARGET="$flags" \
        CXXFLAGS_FOR_TARGET="$flags" install-target-libstdc++-v3
)
