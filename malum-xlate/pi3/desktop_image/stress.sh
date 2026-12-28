#!/bin/sh
# SPDX-License-Identifier: MIT
# In the guest, as root: SECONDS of work on processors, memory and disk, each result checked. One line a round.
limit=${1:-1800}
dir=/private/var/tmp/malum_stress
begin=$(date +%s)
round=0
mkdir -p $dir
dd if=/dev/urandom of=$dir/seed bs=1048576 count=12 2>/dev/null
sum=$(/sbin/md5 -q $dir/seed)
work() {
    a=$(printf %262144s x)
    [ ${#a} = 262144 ] || return 1
    i=0 s=0
    while [ $i -lt 6000 ]; do i=$((i + 1)) s=$((s + i)); done
    [ $s = 18003000 ] || return 1
    cp $dir/seed "$dir/c$1" && sync && [ "$(/sbin/md5 -q "$dir/c$1")" = "$sum" ]
    ok=$?
    rm -f "$dir/c$1"
    return $ok
}
while [ $(($(date +%s) - begin)) -lt "$limit" ]; do
    round=$((round + 1)) pids=
    for n in 1 2 3 4 5 6; do work $n & pids="$pids $!"; done
    for p in $pids; do wait "$p" || { echo "STRESS-""BAD round $round"; rm -rf $dir; exit 1; }; done
    echo "STRESS-""ROUND $round $(($(date +%s) - begin))s"
done
rm -rf $dir
echo "STRESS-""PASSED $round rounds $(($(date +%s) - begin))s"
