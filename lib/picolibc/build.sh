#!/bin/sh
# Builds picolibc for Pimix programs and installs it into a sysroot directory.
set -e

cd "$(dirname "$0")/../.."
SRC=third_party/picolibc
BUILD_DIR=${BUILD_DIR:-build}
case "$BUILD_DIR" in
    /*) ;;
    *) BUILD_DIR=$(pwd)/$BUILD_DIR ;;
esac
BUILD=$BUILD_DIR/picolibc
SYSROOT=$BUILD_DIR/sysroot

if command -v meson >/dev/null; then
    MESON=meson
else
    MESON="python3 third_party/meson/meson.py"
fi

# the options below count only for a build directory that is made afresh
if [ lib/picolibc/build.sh -nt "$BUILD/build.ninja" ]; then
    rm -rf "${BUILD:?}"
fi
if [ ! -f "$BUILD/build.ninja" ]; then
    # single-thread, atomic-ungetc and thread-local-storage are set so that the library
    # contains no LDREX/STREX, which never succeed on PSRAM
    $MESON setup "$BUILD" "$SRC" \
        --cross-file lib/picolibc/cross-pimix.txt \
        --prefix "$SYSROOT" --libdir lib --includedir include \
        --buildtype minsize \
        -Dmultilib=false \
        -Dpicocrt=false \
        -Dsemihost=false \
        -Dtests=false \
        -Dspecsdir=none \
        -Dposix-console=true \
        -Dio-long-long=true \
        -Dstdio-exit-flush=true \
        -Dsingle-thread=true \
        -Datomic-ungetc=false \
        -Dthread-local-storage=false \
        -Dnewlib-global-errno=true \
        -Denable-malloc=false
fi
ninja -C "$BUILD" install
