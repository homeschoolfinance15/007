#!/bin/bash
# Compile every game C file for the 3DS CPU (syntax/type check only) and tally errors.
cd /w
CC=$DEVKITARM/bin/arm-none-eabi-gcc
FLAGS="-O2 -w -fno-toplevel-reorder -fno-zero-initialized-in-bss -fms-extensions -fplan9-extensions -funsigned-char -fno-short-enums -std=gnu89 -march=armv6k -mtune=mpcore -mfloat-abi=hard -I . -I include -I include/ultra64 -I include/PR -I src -I src/game -I src/inflate -I port/include -DVERSION_US -DLANG_US -DREFRESH_NTSC -DLEFTOVERDEBUG -DLEFTOVERSPECTRUM -DBUGFIX_R0 -DTARGET_3DS ${EXTRA_DEFS} -DNONMATCHING -D_LANGUAGE_C -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 -D_MIPS_SZPTR=32 -DosGetTime=n64_osGetTime"
rm -rf /w/port/errs && mkdir -p /w/port/errs
# Files whose IDO-only macros are replaced by generated equivalents (see port/tools/)
SUBST_src_game_chraidata_c=port/gen/chraidata.c
find src -name '*.c' | grep -v '^src/libultra' | sort | while read f; do
  key=SUBST_$(echo $f | tr '/.' '__'); [ -n "${!key}" ] && f=${!key}
  out=/w/port/errs/$(echo $f | tr / _).txt
  mkdir -p /w/port/obj; $CC $FLAGS -I src/game -c "$f" -o /w/port/obj/$(basename $f .c).o > "$out" 2>&1 || echo "$f" >> /w/port/errs/_failed.list
  [ -s "$out" ] || rm -f "$out"
done
echo "files: $(find src -name '*.c' | grep -v '^src/libultra' | wc -l)  failed: $(cat /w/port/errs/_failed.list 2>/dev/null | wc -l)"
cat /w/port/errs/*.txt 2>/dev/null | grep -E "error:" | sed -E 's/^[^:]+:[0-9]+:[0-9]+: //' | sed -E "s/'[^']*'/'X'/g" | sort | uniq -c | sort -rn | head -40
