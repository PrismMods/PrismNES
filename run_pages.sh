#!/bin/sh
# Runs the AccuracyCoin suite and prints every result page as text.
for pg in $(seq 1 20); do
  s="60:start,4000:start"; f=4060
  i=2; while [ $i -le $pg ]; do s="$s,$f:right"; f=$((f+60)); i=$((i+1)); done
  ./prism roms/AccuracyCoin.nes --headless $((f+40)) --hold 2 --script "$s" \
      --text --png out/page$pg.png 2>/dev/null | grep -v '^$'
done
