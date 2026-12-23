#!/bin/sh
# Clones the third-party sources Pimix builds from, each at a fixed release: picolibc, sbase for
# the utilities, and the C compiler that runs on Pimix, which is also built to run on this
# machine, for the parts of it that are compiled with it.
#
#   third_party/fetch.sh
set -e

cd "$(dirname "$0")"

fetch() {
    name=$1 url=$2 tag=$3 commit=$4
    if [ ! -d "$name" ]; then
        git clone --quiet --depth 1 --branch "$tag" "$url" "$name"
    fi
    found=$(git -C "$name" rev-parse HEAD)
    if [ "$found" != "$commit" ]; then
        echo "$name is at $found, expected $commit ($tag)" >&2
        exit 1
    fi
    echo "$name $tag"
}

fetch picolibc https://github.com/picolibc/picolibc.git 1.8.12 2ae376c6cdf4fef90ca2388ecf7a07457fa63cff
# Its getopt took a dash by itself, which stands for the standard input, for an option.
if git -C picolibc apply --check ../patches/picolibc.patch 2>/dev/null; then
    git -C picolibc apply ../patches/picolibc.patch
fi

# picolibc is built with meson; the system's is used when there is one
if ! command -v meson >/dev/null; then
    fetch meson https://github.com/mesonbuild/meson.git 1.12.1 70598bb7825f0f804fb31ec2795de5e79e7692a0
fi

# The fork has no releases, so it is held to the commit that trial B was run with.
fetch_commit() {
    name=$1 url=$2 commit=$3
    if [ ! -d "$name" ]; then
        git init --quiet "$name"
        git -C "$name" fetch --quiet --depth 1 "$url" "$commit"
        git -C "$name" checkout --quiet FETCH_HEAD
    fi
    found=$(git -C "$name" rev-parse HEAD)
    if [ "$found" != "$commit" ]; then
        echo "$name is at $found, expected $commit" >&2
        exit 1
    fi
    echo "$name $commit"
}

# sbase has no releases either. The patch is the little that its tools need changed to build
# for Pimix, and faults put right: od's -t refused a type with a size, as in x1; ls printed
# device numbers wrongly; grep -c left out the files' names when given several; make passed over
# a makefile given with -f that it could not open, and its -t touched the prerequisites as well
# as the target. It also gives ls and grep --color. One that is already applied no longer applies,
# and is left alone.
fetch_commit sbase https://git.suckless.org/sbase c546c3a5724c81cee9a11d816a38ccdf17472129
if git -C sbase apply --check ../patches/sbase.patch 2>/dev/null; then
    git -C sbase apply ../patches/sbase.patch
fi

# The compiler's patch lets it be built as a Pimix program, which cannot run what it compiles
# in its own memory, and silences a message it printed on every compile.
fetch_commit tinycc https://github.com/matgla/tinycc.git c79fd485c2daab3c70707d5b20f49447d809d3e0
if git -C tinycc apply --check ../patches/tinycc.patch 2>/dev/null; then
    git -C tinycc apply ../patches/tinycc.patch
fi
if [ ! -x tinycc/armv8m-tcc ] || [ tinycc/source/driver/libtcc.c -nt tinycc/armv8m-tcc ]; then
    # it does not build outside its own source directory
    (cd tinycc && ./configure --enable-cross >/dev/null && make cross >/dev/null)
fi
echo "tinycc/armv8m-tcc built"
