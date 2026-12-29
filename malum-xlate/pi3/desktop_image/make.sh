#!/bin/sh
# SPDX-License-Identifier: MIT
# Keep failed clones for inspection. Never remove a possibly attached image on error.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
lite=$here/../../../build/lite
case "${1:-}" in
    ''|*[!a-zA-Z0-9_-]*) echo "Expected an output name without a path or extension" >&2; exit 1 ;;
esac
out=$lite/$1.img
[ ! -e "$out" ] && [ ! -L "$out" ] || { echo "$out already exists" >&2; exit 1; }
[ -f "$lite/work.img" ] || { echo "Missing compressed checkpoint work.img" >&2; exit 1; }
mkdir -p "$lite/work"
# The trim stage owns shared mount points and verification manifests.
lock=$lite/work/trim.lock
mkdir "$lock" || { echo "Check for an active trim or stale lock at $lock" >&2; exit 1; }
trap 'rmdir "$lock"' EXIT
token=$(python3 -c 'import secrets; print(secrets.token_hex(12))')
clone=$lite/trim-$token.img
[ ! -e "$clone" ] && [ ! -L "$clone" ] || exit 1
echo "Working copy: $clone"
cp -cn "$lite/work.img" "$clone"
python3 "$here/trim.py" "$clone"
python3 "$here/shrink.py" "$clone" "$out"
rm "$clone"
shasum -a 256 "$out"
