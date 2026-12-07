#!/bin/bash
# Compile the port's own runtime (port/src) for the 3DS.
cd /w
CC=$DEVKITARM/bin/arm-none-eabi-gcc
COMMON="-O2 -Wall -Wno-unused-function -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -D__3DS__ ${PORT_DEFS}"
N64="-std=gnu89 -fms-extensions -fplan9-extensions -funsigned-char -fno-short-enums -I . -I include -I include/PR -I src -I port/include -DVERSION_US -DLANG_US -DREFRESH_NTSC -DLEFTOVERDEBUG -DLEFTOVERSPECTRUM -DBUGFIX_R0 -DTARGET_3DS ${EXTRA_DEFS} -DNONMATCHING -D_LANGUAGE_C -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 -D_MIPS_SZPTR=32 -DosGetTime=n64_osGetTime"
mkdir -p port/obj_port port/obj_port/gen; rc=0
# Vertex shader: picasso -> binary -> assembly with the bytes -> object
$DEVKITPRO/tools/bin/picasso -o port/obj_port/gen/n64.shbin port/shaders/n64.v.pica || rc=1
( cd port/obj_port/gen && $DEVKITPRO/tools/bin/bin2s -H n64_shbin.h n64.shbin > n64_shbin.s ) || rc=1
$CC -c port/obj_port/gen/n64_shbin.s -o port/obj_port/n64_shbin.o || rc=1
for f in port/src/*.c; do
  case $f in *plat_3ds.c|*gfx_c3d.c) FLAGS="$COMMON -I $DEVKITPRO/libctru/include -I port/obj_port/gen";; *) FLAGS="$COMMON $N64";; esac
  $CC $FLAGS -c $f -o port/obj_port/$(basename $f .c).o 2>&1 | grep -E "error|warning" | head -20 || true
  [ -f port/obj_port/$(basename $f .c).o ] || rc=1
done
ls port/obj_port
exit $rc
