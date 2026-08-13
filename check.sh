#!/bin/sh
# Runs the whole AccuracyCoin suite and prints the score plus failing tests.
make -s 2>&1 | grep -E "error|warning" && exit 1
./prism roms/AccuracyCoin.nes --headless 4000 --script "60:start" --text --png out/score.png 2>/dev/null \
  | grep -E "TESTS PASSED"
for pg in $(seq 1 20); do
  s="60:start,4000:start"; f=4060
  i=2; while [ $i -le $pg ]; do s="$s,$f:right"; f=$((f+60)); i=$((i+1)); done
  ./prism roms/AccuracyCoin.nes --headless $((f+40)) --hold 2 --script "$s" --text \
      --png out/page$pg.png 2>/dev/null | grep FAIL
done
