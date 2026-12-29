#!/bin/sh
# SPDX-License-Identifier: MIT
# make desktop: from Apple's images to a card image with the desktop. Resume with the same inputs.
# For changed inputs or code, start with a clean build directory.
# Needs: make xlate, and the images of "extract_ipsw.py --images --decrypt". Never writes to a card.
set -eu
cd "$(dirname "$0")/../../.."
PYTHON=${PYTHON:-python3}
work=${WORK:-build/work}
here=malum-xlate/pi3/desktop_image
lite=build/lite
rootfs=build/macos27-rootfs
systemos=$rootfs/141-12293-176.dmg
mkdir -p "$lite"
lock=$lite/desktop.lock
mkdir "$lock" || { echo "Check for an active desktop build or stale lock at $lock" >&2; exit 1; }
trap 'rmdir "$lock"' EXIT
step() { echo; echo "== $1"; }
have() {
    if [ -L "$1" ] || { [ -e "$1" ] && { [ ! -f "$1" ] || [ ! -s "$1" ]; }; }; then
        echo "Invalid checkpoint: $1" >&2
        exit 1
    fi
    [ -f "$1" ] && echo "$1 is there already"
}

# These outputs can exist before their command has succeeded. Never trust a partial build.
matches() {
    stamp=$1
    shift
    if [ ! -f "$stamp" ] || [ -L "$stamp" ]; then
        echo "Missing completion record: $stamp. Move the incomplete stage and later outputs aside." >&2
        exit 1
    fi
    sums=$(shasum -a 256 "$@") || exit 1
    [ "$sums" = "$(cat "$stamp")" ] || { echo "Changed inputs or outputs at $stamp" >&2; exit 1; }
}
record() {
    stamp=$1
    shift
    tmp=$(mktemp "$lite/.checksums.XXXXXXXX")
    shasum -a 256 "$@" > "$tmp"
    mv "$tmp" "$stamp"
}

step "Kernels for one core and four"
set -- "$lite/kernels.sha256" "$work/vma2_arm64_pi3.img" "$work/desktop1.img" "$work/desktop4.img"
if have "$work/desktop1.img" || have "$work/desktop4.img"; then
    matches "$@"
else
    make desktop-kernels
    record "$@"
fi
step "Metal plug-in that draws with the CPU"
hashes=build/malum-metal-cpu/CDHASHES.txt
if have "$hashes"; then
    matches "$lite/metal.sha256" "$hashes"
else
    make metal-cpu
    record "$lite/metal.sha256" "$hashes"
fi
step "Disk from Apple's images"
have $lite/raw.img || "$PYTHON" $here/create.py disk
step "Setup inside macOS, in QEMU"
have $lite/ready.img || "$PYTHON" $here/create.py setup --kc "$work/desktop1.img"
step "First login, in QEMU"
have $lite/base.img || "$PYTHON" $here/create.py login --kc "$work/desktop4.img" --cpus 4
step "Shared libraries, compressed"
have $lite/work.img || "$PYTHON" malum-xlate/pi3/desktop_cache.py $lite/base.img $systemos $lite/work.img
step "12 GiB image"
if have "$lite/desktop.img"; then
    "$PYTHON" "$here/verify.py" "$lite/desktop.img"
else
    sh "$here/make.sh" desktop
fi
step "Table of the libraries' atomic instructions"
if have "$lite/atomics.bin"; then
    matches "$lite/atomics.sha256" "$lite/atomics.bin"
else
    "$PYTHON" "$here/create.py" atomics "$lite/atomics.bin"
    record "$lite/atomics.sha256" "$lite/atomics.bin"
fi
step "Card image"
set -- "$lite/card.sha256" "$lite/desktop.img" "$lite/card.img" "$lite/card.json" "$lite/desktop.tc" "$lite/desktop.uuid" \
    "$lite/atomics.bin" "$work/desktop1.img" "$work/desktop4.img"
if have "$lite/card.img"; then
    matches "$@"
else
    "$PYTHON" malum-xlate/pi3/build_card_pi3.py $lite/desktop.img $lite/card.img \
        --kc "$work/desktop1.img" --kc4 "$work/desktop4.img" --trustcache $lite/desktop.tc --root-volume $lite/desktop.uuid \
        --library-atomics $lite/atomics.bin
    record "$@"
fi
echo
echo "Try it: $PYTHON $here/qemu.py card try $lite/card.img --four"
