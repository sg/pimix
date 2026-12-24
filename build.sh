#!/bin/sh
set -e

cd "$(dirname "$0")"
PICOCALC_DIR=$(cd .. && pwd)

# all of these can be overridden from the environment
PICO_SDK_PATH=${PICO_SDK_PATH:-$PICOCALC_DIR/pico-sdk}
# the SDK clones and builds its matching picotool here once, instead of in every build dir
PICOTOOL_FETCH_FROM_GIT_PATH=${PICOTOOL_FETCH_FROM_GIT_PATH:-$PICOCALC_DIR/picotool}
PIMIX_BOARD=${PIMIX_BOARD:-plus2w}
case $PIMIX_BOARD in
    plus2w) IMAGE=pimix-pim2w; default_dir=build ;;
    *)      IMAGE=pimix-$PIMIX_BOARD; default_dir=build-$PIMIX_BOARD ;;
esac
BUILD_DIR=${BUILD_DIR:-$default_dir}
# for the tests
export PIMIX_BOARD

usage() {
    echo "Usage: $0 [build|all|clean|test|card]"
    echo ""
    echo "  build  - configure if needed and build $BUILD_DIR/$IMAGE.uf2 (the default)"
    echo "  all    - build for every board there is, each in a directory of its own"
    echo "  clean  - remove $BUILD_DIR"
    echo "  test   - build, then run the host tests and the simulator tests"
    echo "  card   - make $BUILD_DIR/card.img, an SD card image for picocalc-sim's --card or a real"
    echo "           card, with the C compiler and what it needs"
    echo ""
    echo "Set PIMIX_BOARD to pico2w to build for the Raspberry Pi Pico 2 W, in build-pico2w."
    echo "Set DEPLOY to a directory to have the UF2 copied there after a build."
    exit 1
}

build() {
    if [ ! -f "$BUILD_DIR/Makefile" ]; then
        PICO_SDK_PATH="$PICO_SDK_PATH" cmake \
            -DPICOTOOL_FETCH_FROM_GIT_PATH="$PICOTOOL_FETCH_FROM_GIT_PATH" \
            -DPIMIX_BOARD="$PIMIX_BOARD" -B "$BUILD_DIR" -S .
    fi
    make -j"$(nproc)" -C "$BUILD_DIR"
    if [ -n "$DEPLOY" ]; then
        mkdir -p "$DEPLOY"
        cp "$BUILD_DIR/$IMAGE.uf2" "$DEPLOY/$IMAGE.uf2"
        echo "copied to $DEPLOY/$IMAGE.uf2"
    fi
}

build_all() {
    images=
    for board in boards/*/; do
        board=$(basename "$board")
        # a directory from the environment would have one board's build on top of the other's
        env -u BUILD_DIR PIMIX_BOARD="$board" "./$(basename "$0")" build
        images="$images $(env -u BUILD_DIR PIMIX_BOARD="$board" "./$(basename "$0")" image)"
    done
    echo "built:"
    ls -l $images
}

# The compiler that runs on Pimix, with its headers and libraries, laid out in $BUILD_DIR/card
# as they go on the SD card's ext2 partition, which Pimix mounts at /mnt/sd and uses as /usr.
card_tree() {
    build
    make -C "$BUILD_DIR" pimix_card_tree
    mkdir -p "$BUILD_DIR/card/home" "$BUILD_DIR/card/usr/bin" "$BUILD_DIR/card/var"
}

# The tests of the programs that make and check file systems and partition tables, and of the
# linker and ar, each of which says a line for every case: shown only for one that fails.
tools_tests() {
    for script in tests/tools/*.sh; do
        name=$(basename "$script" .sh)
        if "$script" > "$BUILD_DIR/tools-$name.log" 2>&1; then
            echo "tools $name: ok"
        else
            cat "$BUILD_DIR/tools-$name.log"
            echo "tools $name: FAILED"
            exit 1
        fi
    done
}

case "${1:-build}" in
    build) build ;;
    all)   build_all ;;
    image) echo "$BUILD_DIR/$IMAGE.uf2" ;;
    clean) rm -rf "$BUILD_DIR" ;;
    test)  card_tree; tests/host/run.sh; tools_tests; tests/sh/run.sh; python3 -m unittest discover -s tests/sim -v ;;
    card)  card_tree; tools/mkcard --system "$BUILD_DIR/user/stage" "$BUILD_DIR/card.img" "$BUILD_DIR/card" ;;
    *)     usage ;;
esac
