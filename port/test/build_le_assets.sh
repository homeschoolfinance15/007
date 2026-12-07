#!/bin/bash
# Test ground truth: compile data-only asset sources (setups, ...) for ARM
# little-endian and link them at 0, like the N64 build does for MIPS.
# Output: port/test/le/<kind>/<name>.bin
cd /w
CC=$DEVKITARM/bin/arm-none-eabi-gcc
FLAGS="-O1 -w -std=gnu89 -fms-extensions -fplan9-extensions -funsigned-char -fno-short-enums -fno-common -fno-toplevel-reorder -fno-zero-initialized-in-bss -march=armv6k -mfloat-abi=hard -I . -I include -I include/PR -I src -I src/game -I port/include -DVERSION_US -DLANG_US -DTARGET_3DS -DNONMATCHING -D_LANGUAGE_C -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 -D_MIPS_SZPTR=32"
kind=$1; shift
mkdir -p port/test/le/$kind
for f in "$@"; do
  n=$(basename $f .c)
  # Models are all named Model.c: use <prefix><dir>Z like the ROM file names.
  if [ "$n" = Model ]; then
    d=$(basename $(dirname $f))
    case $kind in chr) n=C${d}Z;; prop) n=P${d}Z;; gun) n=G${d}Z;; esac
  fi
  $CC $FLAGS -c $f -o port/test/le/$kind/$n.o 2> port/test/le/$kind/$n.err || { echo "FAIL $n"; continue; }
  $DEVKITARM/bin/arm-none-eabi-ld -T port/test/le_data.ld port/test/le/$kind/$n.o -o port/test/le/$kind/$n.elf 2>>port/test/le/$kind/$n.err || { echo "LINKFAIL $n"; continue; }
  $DEVKITARM/bin/arm-none-eabi-objcopy -O binary port/test/le/$kind/$n.elf port/test/le/$kind/$n.bin
done
ls port/test/le/$kind/*.bin | wc -l
