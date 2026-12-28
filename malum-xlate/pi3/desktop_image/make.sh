#!/bin/sh
# SPDX-License-Identifier: MIT
# make.sh OUT: build/lite/work.img -> trimmed clone -> build/lite/OUT.img, 12 GiB. The source is only read.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
lite=$here/../../../build/lite
[ ! -e "$lite/$1.img" ] || { echo "$1.img exists"; exit 1; }
rm -f "$lite/trimtmp.img"
cp -c "$lite/work.img" "$lite/trimtmp.img"
python3 "$here/trim.py" "$lite/trimtmp.img"
python3 "$here/shrink.py" "$lite/trimtmp.img" "$lite/$1.img"
rm "$lite/trimtmp.img"
shasum -a 256 "$lite/$1.img"
