#!/bin/bash
# Package port/out/ge007.elf as a .cia and .3dsx (inside the local/daed3ds container).
set -e
cd /w/port/pkg
# icon.smdh and banner.bnr are committed; regenerate them when bannertool is installed.
if command -v bannertool >/dev/null; then
  bannertool makesmdh -s "GoldenEye 007" -l "GoldenEye 007 (native 3DS port, test)" -p "N64 decomp port" -i icon.png -o icon.smdh >/dev/null
  bannertool makebanner -i banner.png -a audio_silent.wav -o banner.bnr >/dev/null
fi
makerom -f cia -o ../out/GoldenEye007-native.cia -target t -exefslogo -elf ../out/ge007.elf -rsf native.rsf -icon icon.smdh -banner banner.bnr
ls -la ../out/*.cia
# .3dsx is not produced: it cannot hold the absolute ROM-offset symbols.
