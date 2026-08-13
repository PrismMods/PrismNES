#!/bin/sh
make -s 2>&1 | grep -E "error|warning"
./prism roms/AccuracyCoin.nes --headless 4000 --script "60:start" --text --png out/score.png 2>/dev/null | grep "TESTS PASSED"
