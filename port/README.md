# GoldenEye 007 — native Nintendo 3DS port

This is a native port of the [GoldenEye 007 decompilation](https://github.com/n64decomp/007) to the Nintendo 3DS family, including the Old 3DS and 2DS. It is **not an emulator**. The game's C code from the decompilation is compiled for the 3DS ARM11 CPU. The N64-specific parts are replaced with small 3DS layers:

| N64 part | 3DS replacement |
| --- | --- |
| RSP graphics microcode (Fast3D + GoldenEye's `G_TRI4`) | `port/src/gfx_f3d.c` walks the display lists. `gfx_c3d.c` draws them with the PICA200 GPU through citro3d. |
| RSP audio microcode | `port/src/audio_hle.c` is a CPU implementation of the audio commands. Output goes to the DSP through NDSP. |
| libultra threads, messages, timers, VI | `port/src/os_thread.c` runs a small cooperative scheduler with the same semantics. |
| Controller, EEPROM saves | `port/src/os_io.c` and `plat_3ds.c`. Saves go to the SD card. |
| Big-endian game data | `port/src/asset_swap.c` byte-swaps each file once, when it is loaded from the ROM. |

All game-code changes are guarded with `#ifdef TARGET_3DS`. The N64 build is unchanged and still prints `MATCH!`.

> **No game data is included in this repository.** You need your own legally dumped US GoldenEye 007 ROM. The build reads assets from it, and the `.cia` you build contains it. Do not share the `.cia` you build.

## Status

**Tested in the Azahar emulator in Old 3DS mode:**
- All 19 solo missions boot and play for 3.5 minutes each with no crashes.
- All 9 multiplayer stages run with 4 players.
- The weapon model, watch menu, HUD and sound all work.
- It runs in the Old 3DS's 64 MB app memory mode with plenty to spare.

**Testing on real hardware (a 2DS with Luma3DS) is in progress.** Frame rate, sound and controls on hardware have not been confirmed yet.

The bottom screen shows a live readout: fps (current and lowest over 30 s), CPU use by graphics and audio, free memory, and whether sound is on.

## Controls (Old 3DS / 2DS)

| 3DS | N64 | In game |
| --- | --- | --- |
| Circle Pad | Stick | Move / turn |
| D-Pad | C buttons | Look up/down, strafe |
| X / Y | C-up / C-down | Look up/down (right hand) |
| L | Z | Fire |
| R | R | Aim |
| A | A | Change weapon |
| B | B | Action / open doors |
| SELECT | L | |
| START | START | Pause / watch menu |

New 3DS extras: C-stick = C buttons, ZL = Z, ZR = R. The original game has no jump.

## Sound

The 3DS DSP needs its firmware dump at `sdmc:/3ds/dspfirm.cdc`. Create it once with the [DSP1](https://github.com/zoogie/DSP1) homebrew. Without it, the game runs silently and the bottom screen says `sound: OFF`.

## Building

You need [Podman](https://podman.io/) (or Docker) and your own US ROM. Run everything from the repository root.

1. **Build the N64 ROM first.** This extracts the assets from your ROM, and the port's generators need its outputs.
   ```sh
   cp /path/to/your/goldeneye.z64 baserom.u.z64
   podman build -t local/ge007 -f port/container/n64-build.Containerfile .
   podman run --rm -v "$PWD":/w:Z -w /w local/ge007 make -j8    # ends with: MATCH!
   ```
   For other setups, see [docs/SetupGuide.md](../docs/SetupGuide.md).

2. **Put the ROM where the 3DS build packs it:**
   ```sh
   mkdir -p port/pkg/romfs/rom && cp baserom.u.z64 port/pkg/romfs/rom/game.z64
   ```
   You can also skip this step and copy the ROM to `sdmc:/3ds/GoldenEye007/game.z64` on the SD card. The game looks in the `.cia` first and then on the SD card.

3. **Build the 3DS toolchain container and the port.** The container has devkitARM, libctru, citro3d and makerom, and works on x86-64 and ARM64.
   ```sh
   podman build -t local/daed3ds -f port/container/3ds-build.Containerfile port/container
   podman run --rm -v "$PWD":/w:Z local/daed3ds bash /w/port/build.sh
   ```
   The output is `port/out/GoldenEye007-native.cia`. Install it with FBI or another CIA manager. Its title ID is `000400000F700800`.

### Debug options

`EXTRA_DEFS` passes `-D` flags to the game code, and `PORT_DEFS` passes them to the port code:

| Flag | Use |
| --- | --- |
| `PORT_DEFS=-DPORT_BOOT_LEVEL=<id>` | Boot straight into a level |
| `PORT_DEFS=-DPORT_AUTOPLAY=<sec>` | Press buttons automatically, for soak tests |
| `PORT_DEFS="-DPORT_BOOT_MP=4" EXTRA_DEFS=-DPORT_BOOT_MP_HOOK` | Boot a 4-player multiplayer match |
| `PORT_DEFS=-DPORT_AUDIO_PROF` | Per-command audio timings |
| `EXTRA_DEFS="-fstack-protector-all -g"` | Find stack overruns |

`port/test/` has host-side checks that compare the byte-swapped assets with little-endian builds of the decomp's asset sources.

## Porting notes

These were the bugs that mattered most:
- **Byte order:** display-list commands are host-order words. Byte and halfword reads of them use `GFX_BYTE_INDEX()` / `GFX_HALF_INDEX()` from `include/PR/gbi.h`.
- **ABI:** the game is built with `-fno-short-enums` (N64 enums are 4 bytes) and `-funsigned-char`. Bit-fields are declared in reverse on little-endian.
- **IDO frame padding:** the N64 compiler's stack padding hid several small array overruns. They are enlarged on 3DS only.
- **`-fno-zero-initialized-in-bss`:** some code relies on zero-initialized globals staying next to their neighbours in `.data`, as IDO laid them out. Without this flag, the gun model was invisible.
- **NULL reads:** reading address 0 is harmless on the N64 but faults on the 3DS. A few places are guarded.

## Credits

- The [n64decomp/007](https://github.com/n64decomp/007) decompilation team, whose work makes this port possible.
- devkitPro (devkitARM, libctru, citro3d) and 3DSGuy's makerom.
- 3DS port code in `port/` and the `TARGET_3DS` changes were written with Claude Code.

GoldenEye 007 is © its rights holders. This project is not affiliated with or endorsed by them.
