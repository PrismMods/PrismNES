#!/bin/sh
# page.sh <page> - list one menu page from a fresh boot
pg=$1; s=""; f=60
i=2; while [ $i -le $pg ]; do s="$s${f}:right,"; f=$((f+60)); i=$((i+1)); done
./prism roms/AccuracyCoin.nes --headless $((f+60)) --hold 3 --script "${s%,}" --text --png /dev/null 2>/dev/null
