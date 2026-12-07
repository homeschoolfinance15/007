#!/bin/bash
# Build the 3DS port end to end, inside the 3DS toolchain container:
#   podman run --rm -v "$PWD":/w:Z local/daed3ds bash /w/port/build.sh
# Needs, from the repo root:
#   - the matching N64 build done first (make in the N64 container), which
#     extracts the assets from your baserom and builds build/u/src/game/chraidata.o
#   - your own US ROM copied to port/pkg/romfs/rom/game.z64 (packed into the .cia)
# Output: port/out/GoldenEye007-native.cia
# Optional: EXTRA_DEFS (game code) and PORT_DEFS (port code) add -D flags.
set -e
cd /w
[ -f build/u/src/game/chraidata.o ] || { echo "Run the N64 build (make) first: build/u/src/game/chraidata.o is missing."; exit 1; }
[ -f port/pkg/romfs/rom/game.z64 ] || echo "Note: port/pkg/romfs/rom/game.z64 is missing; the .cia will look for sdmc:/3ds/GoldenEye007/game.z64 instead."
mkdir -p port/pkg/romfs/rom

echo "== generated sources (port/gen)"
mkdir -p port/gen port/obj_tools
python3 -I port/tools/gen_symbols.py port/n64_syms.txt port/undefined.txt port/gen/n64_symbols.ld
python3 -I port/tools/gen_anim_offsets.py
python3 -I port/tools/gen_aidata.py build/u/src/game/chraidata.o port/gen/chraidata.c
eval "$(grep '^CC=' port/compile_check.sh)"; eval "$(grep '^FLAGS=' port/compile_check.sh)"
$CC $FLAGS -g -O0 -c port/tools/layout_types.c -o port/obj_tools/layout_types.o
python3 port/tools/gen_layouts.py port/obj_tools/layout_types.o --c >/dev/null

echo "== libultra";  bash port/compile_libultra.sh
echo "== game code"; bash port/compile_check.sh | head -1
if [ -s port/errs/_failed.list ]; then echo "Game files failed to compile:"; cat port/errs/_failed.list; exit 1; fi
echo "== port code"; bash port/compile_port.sh >/dev/null
echo "== link";      bash port/link_3ds.sh
echo "== package";   bash port/package_3ds.sh
