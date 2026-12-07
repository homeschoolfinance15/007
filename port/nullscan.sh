#!/bin/bash
# Debug aid: show where GCC finds a guaranteed null dereference / undefined
# behaviour (it compiles those paths to a trap instruction).
cd /w
CC=$DEVKITARM/bin/arm-none-eabi-gcc
eval "$(grep '^FLAGS=' port/compile_check.sh)"
FLAGS="${FLAGS/ -w / }"
for f in "$@"; do
  case $f in
    port/src/*) eval "$(grep '^COMMON=\|^N64=' port/compile_port.sh)"; F="$COMMON $N64";;
    src/libultra/*) eval "$(grep '^FLAGS=' port/compile_libultra.sh)"; F="${FLAGS/ -w / }";;
    *) F="$FLAGS -I src/game";;
  esac
  $CC $F -Wnull-dereference -Warray-bounds -c "$f" -o /dev/null 2>&1 | grep -E "warning:.*(null-dereference|array-bounds)" -A3
done
