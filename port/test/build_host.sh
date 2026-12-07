#!/bin/bash
# Build the host test driver for port/src/asset_swap.c (runs on the build machine).
cd "$(dirname "$0")/../.."
OUT=port/test/out; mkdir -p $OUT
gcc -c -O1 -w -std=gnu89 -fms-extensions -fplan9-extensions -funsigned-char -I . -I include -I include/PR -I src -I port/include \
    -DVERSION_US -DLANG_US -DTARGET_3DS -DNONMATCHING -D_LANGUAGE_C -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 -D_MIPS_SZPTR=32 \
    -Dsizepropdef=sizepropdef_game port/src/asset_swap.c -o $OUT/asset_swap.o || exit 1
gcc -O1 -w port/test/host_stubs.c port/test/host_convert.c $OUT/asset_swap.o -o $OUT/host_convert
