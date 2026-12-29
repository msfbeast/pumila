#!/bin/sh
# SPDX-License-Identifier: MIT
# Runs at every start as root, in place of DumpPanic (launchd won't let anyone switch that off). Reports to the console.
# It also runs every line typed on the serial console as root, which is how qemu.py asks and clicks. A Pi's screen has no
# way to type into it, but anyone with a cable on the serial pins has a root shell.
exec >/dev/console 2>&1
(while :; do while read -r l; do (eval "$l") & done </dev/console; sleep 1; done) &
# Free idle services at once: there is 1 GB of memory
sysctl kern.memorystatus.sysprocs_idle_delay_time_ns=900 kern.memorystatus.apps_idle_delay_time_ns=900
# The Pi has no clock that runs without power: go on from the last time seen, or from when this disk was made
C=/System/Volumes/Data/private/var/db/malum_clock
i=0; while [ ! -d ${C%/*} ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
O=$(cat $C 2>/dev/null); case $O in ''|*[!0-9]*) O=@NOW@;; esac
[ $(date +%s) -lt $O ] && date $(date -r $((O+60)) +%m%d%H%M%Y)
(while :; do sleep 60; date +%s > $C.new && mv $C.new $C; done) &
n=0
while :; do
  echo "@@ $(date +%s) round $n"
  vm_stat | sed 's/  */ /g' | tr '\n' ';'; echo
  sysctl -n vm.swapusage kern.memorystatus_level | tr '\n' ' '; echo
  ps -Aceo pid,uid,rss,%cpu,time,comm -r | head -16
  echo "@@ procs $(ps -A | wc -l)"
  n=$((n+1)); sleep 600
done
