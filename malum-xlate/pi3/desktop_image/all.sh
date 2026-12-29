#!/bin/sh
# SPDX-License-Identifier: MIT
# make desktop: from Apple's images to a card image with the desktop. Each step is left out if its result is there, so
# run it again to go on after a stop. To repeat a step, move its result and everything after it out of the way.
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
step() { echo; echo "== $1"; }
have() { [ -e "$1" ] && echo "$1 is there already"; }

step "Kernels for one core and four"
{ have "$work/desktop1.img" && have "$work/desktop4.img"; } || make desktop-kernels
step "Metal plug-in that draws with the CPU"
have build/malum-metal-cpu/CDHASHES.txt || make metal-cpu
step "Disk from Apple's images"
have $lite/raw.img || "$PYTHON" $here/create.py disk
step "Setup inside macOS, in QEMU"
have $lite/ready.img || "$PYTHON" $here/create.py setup --kc "$work/desktop1.img"
step "First login, in QEMU"
have $lite/base.img || "$PYTHON" $here/create.py login --kc "$work/desktop4.img" --cpus 4
step "Shared libraries, compressed"
have $lite/work.img || "$PYTHON" malum-xlate/pi3/desktop_cache.py $lite/base.img $systemos $lite/work.img
step "12 GiB image"
have $lite/desktop.img || {
    sh $here/make.sh desktop
    "$PYTHON" $here/verify.py $lite/desktop.img || { mv $lite/desktop.img $lite/desktop.failed.img; exit 1; }
}
step "Table of the libraries' atomic instructions"
have $lite/atomics.bin || "$PYTHON" $here/create.py atomics $lite/atomics.bin
step "Card image"
have $lite/card.img || "$PYTHON" malum-xlate/pi3/build_card_pi3.py $lite/desktop.img $lite/card.img \
    --kc "$work/desktop1.img" --kc4 "$work/desktop4.img" --trustcache $lite/desktop.tc --root-volume $lite/desktop.uuid \
    --library-atomics $lite/atomics.bin
echo
echo "Try it: $PYTHON $here/qemu.py card try $lite/card.img --four"
