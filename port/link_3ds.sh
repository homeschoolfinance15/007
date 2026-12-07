#!/bin/bash
# Link game + libultra + port runtime into a 3DS executable (port/out/ge007.elf).
cd /w
set -e
CC=$DEVKITARM/bin/arm-none-eabi-gcc
mkdir -p port/out
$CC -specs=3dsx.specs -g -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft \
    -Wl,-Map,port/out/ge007.map -Wl,--no-enum-size-warning \
    port/obj/*.o port/obj_ultra/*.o port/obj_port/*.o port/gen/n64_symbols.ld \
    -L$DEVKITPRO/libctru/lib -lcitro3d -lctru -lm \
    -o port/out/ge007.elf 2> port/out/link.log || { grep -E "undefined reference|multiple definition|error" port/out/link.log | sed -E "s/.*(undefined reference to|multiple definition of) .([^'\`]+).*/\1 \2/" | sort | uniq -c | sort -rn | head -40; exit 1; }
$DEVKITARM/bin/arm-none-eabi-size port/out/ge007.elf
