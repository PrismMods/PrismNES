#!/bin/sh
# runtest.sh <page 1-20> <row 0-9> [frames]  - run one test and print every screen
pg=$1; row=$2; frames=${3:-1200}
s=""; f=60
i=2; while [ $i -le $pg ]; do s="$s$f:right,"; f=$((f+40)); i=$((i+1)); done
i=0; while [ $i -le $row ]; do s="$s$f:down,"; f=$((f+40)); i=$((i+1)); done
s="$s$((f+40)):a"
./prism roms/AccuracyCoin.nes --headless $frames --hold 3 --script "$s" --watch --png /dev/null 2>/dev/null
