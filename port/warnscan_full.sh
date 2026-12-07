#!/bin/bash
# Debug aid: compile every game file with one extra warning enabled and list
# the hits. Usage: warnscan.sh -Warray-bounds   (or -Wtype-limits, ...)
cd /w
W="${1:--Warray-bounds}"
CC=$DEVKITARM/bin/arm-none-eabi-gcc
eval "$(grep '^FLAGS=' port/compile_check.sh)"
FLAGS="${FLAGS/ -w / }"
find src -name '*.c' | grep -v '^src/libultra' | grep -v chraidata | sort | while read f; do
  $CC $FLAGS -I src/game $W -S -o /dev/null "$f" 2>&1
done | grep -E "warning:" | sort -u
