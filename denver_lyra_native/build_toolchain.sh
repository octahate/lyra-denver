#!/bin/sh
# Build an isolated GNU compiler for Denver's little-endian OpenRISC variant.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work="$root/.toolchain"
prefix="$work/denver-or1k"
sources="$work/sources"
jobs=${DENVER_BUILD_JOBS:-8}
brew_prefix=${DENVER_BREW_PREFIX:-/opt/homebrew}
mkdir -p "$sources" "$work/build-binutils" "$work/build-gcc"

fetch() {
    archive=$1 url=$2 checksum=$3
    if [ ! -f "$sources/$archive" ]; then
        curl -fLsS --retry 2 "$url/$archive" -o "$sources/$archive.part"
        mv "$sources/$archive.part" "$sources/$archive"
    fi
    printf '%s  %s\n' "$checksum" "$sources/$archive" | shasum -a 256 -c -
    if [ ! -f "$sources/${archive%.tar.xz}/configure" ]; then
        tar -xf "$sources/$archive" -C "$sources"
    fi
}

fetch binutils-2.44.tar.xz https://ftp.gnu.org/gnu/binutils ce2017e059d63e67ddb9240e9d4ec49c2893605035cd60e92ad53177f4377237
fetch gcc-14.3.0.tar.xz https://ftp.gnu.org/gnu/gcc/gcc-14.3.0 e0dc77297625631ac8e50fa92fffefe899a4eb702592da5c32ef04e2293aca3a

python3 "$root/configure_denver_abi.py" "$sources"
export PATH="$prefix/bin:$PATH"
(
    cd "$work/build-binutils"
    if [ ! -f Makefile ]; then
        "$sources/binutils-2.44/configure" --target=or1k-elf --prefix="$prefix" \
            --disable-nls --disable-werror --disable-gdb --disable-sim \
            --disable-gprofng --with-system-zlib --without-zstd --without-debuginfod
    fi
    make -j"$jobs" MAKEINFO=true
    make MAKEINFO=true install
)
(
    cd "$work/build-gcc"
    if [ ! -f Makefile ]; then
        "$sources/gcc-14.3.0/configure" --target=or1k-elf --prefix="$prefix" \
            --enable-languages=c,c++ --without-headers --disable-nls --with-system-zlib \
            --disable-multilib --disable-threads --disable-shared \
            --with-gmp="$brew_prefix/opt/gmp" --with-mpfr="$brew_prefix/opt/mpfr" \
            --with-mpc="$brew_prefix/opt/libmpc" \
            --with-as="$prefix/bin/or1k-elf-as" --with-ld="$prefix/bin/or1k-elf-ld"
    fi
    make -j"$jobs" MAKEINFO=true all-gcc
    make MAKEINFO=true install-gcc
)

"$prefix/bin/or1k-elf-gcc" --version | sed -n '1p'
printf 'Compiler prefix: %s\n' "$prefix"
