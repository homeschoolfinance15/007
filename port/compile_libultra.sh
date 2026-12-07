#!/bin/bash
# Compile the portable parts of libultra (math, audio, libc) for the 3DS.
cd /w
CC=$DEVKITARM/bin/arm-none-eabi-gcc
FLAGS="-O2 -w -std=gnu89 -fms-extensions -fplan9-extensions -funsigned-char -fno-short-enums -march=armv6k -mtune=mpcore -mfloat-abi=hard -I . -I include -I include/PR -I src -I src/libultrare -I src/libultra -I port/include -DVERSION_US -DLANG_US -DREFRESH_NTSC -DLEFTOVERDEBUG -DLEFTOVERSPECTRUM -DBUGFIX_R0 -DNDEBUG -DTARGET_3DS -DNONMATCHING -D_LANGUAGE_C -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 -D_MIPS_SZPTR=32 -DosGetTime=n64_osGetTime"
mkdir -p port/obj_ultra port/errs_ultra; rm -f port/errs_ultra/*
for f in $(find src/libultra/gu src/libultra/audio src/libultra/libc src/libultrare/audio src/libultrare/libc -name '*.c' | sort); do
  out=port/errs_ultra/$(echo $f | tr / _).txt
  $CC $FLAGS -c "$f" -o port/obj_ultra/$(basename $f .c).o > "$out" 2>&1 || echo "$f" >> port/errs_ultra/_failed.list
  [ -s "$out" ] || rm -f "$out"
done
echo "files: $(find src/libultra/gu src/libultra/audio src/libultra/libc src/libultrare/audio src/libultrare/libc -name '*.c' | wc -l) failed: $(cat port/errs_ultra/_failed.list 2>/dev/null | wc -l)"
cat port/errs_ultra/*.txt 2>/dev/null | grep "error:" | sed -E 's/^([^:]+:[0-9]+):[0-9]+: error: /\1 | /' | cut -c1-150 | sort -u | head -30
