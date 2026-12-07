#!/bin/bash
# Expand a game C file with the N64 compiler's own preprocessor (IDO), for files whose
# macros only IDO understands. Keeps just the file's own expanded content and puts the
# original #include lines back on top, so GCC compiles it against the shared headers.
# usage (inside local/ge007 container, from repo root): ido_preprocess.sh src/game/x.c out.c
set -e
src=$1; out=$2; tmp=port/.ido_tmp_$(basename "$src")
# Same PRINT() string rewrite the N64 Makefile applies to chraidata.c
sed -E -e ':loop s/PRINT\("(..*?)(.)"/PRINT\("\1",\x27\2\x27/g; tloop; s/(PRINT\(.*?)\x27\\\x27,\x27(.)\x27(.*)\)/\1\x27\\\2\x27\3\)/g; s/(PRINT\()"(.)"(.*)\)/\1\x27\2\x27\3\)/g; s/PRINT\((.*)\)/PRINT\(\1,\x27\\0\x27\,)/g; s/PRINT\((.*)\)/AI_PRINT,\1/g' "$src" > "$tmp"
tools/ido5.3_recomp/cc -E -Xcpluscomm -woff 609,649,709,712,807,838,763 \
  -I . -I include -I include/PR -I src -I src/game -I src/inflate -mips2 -32 \
  -DVERSION_US -DLANG_US -DREFRESH_NTSC -DLEFTOVERDEBUG -DLEFTOVERSPECTRUM -DBUGFIX_R0 -DBYTEMATCH -DTARGET_N64 \
  "$tmp" > "$tmp.i"
{
  echo "/* Generated from $src by port/tools/ido_preprocess.sh. Do not edit. */"
  grep -E '^#include' "$src"
  awk -v f="$tmp" '$0 ~ "^# [0-9]+ \"" f "\"" {keep=1; next} /^# [0-9]+ "/ {keep=0} keep' "$tmp.i" | grep -v '^#pragma region\|^#pragma endregion'
} > "$out"
rm -f "$tmp" "$tmp.i"
echo "$out: $(wc -l < "$out") lines"
