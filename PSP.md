# PSPURP – AGS player for PSP

**AGS adventure games on PSP.** Play Adventure Game Studio (AGS) point-and-click adventure games on a
custom firmware PSP with a new port of the AGS 3.6.3 engine and a hardware-accelerated PSP GE renderer.
PSP homebrew, tested on real hardware.

This file documents the `psp` branch of [cosh03/pspurp-ags](https://github.com/cosh03/pspurp-ags/tree/psp),
a fork of [adventuregamestudio/ags](https://github.com/adventuregamestudio/ags) at v3.6.3.17. The rest of
the repository is upstream AGS (see [README.md](README.md)). Note: [PSP/README.md](PSP/README.md) is
upstream's documentation of the *old* AGS 3.2-era PSP port (MinPSPW, Allegro 4) and does not describe
this port.

## Part of PSPURP

PSPURP (PSP Ultimate Revival Project) turns a custom-firmware PSP into a pocket player for indie and
homebrew game engines. The desktop app imports games (folders, zips, itch.io downloads), converts them
for the PSP and syncs them to the Memory Stick; on the PSP a cover launcher starts each game in the right
player and comes back when you quit. Website: **https://pspurp.quire-studio.com**

| Component | Repo |
|---|---|
| Desktop app (Windows/Linux) | [cosh03/pspurp](https://github.com/cosh03/pspurp) |
| PSP cover launcher | [cosh03/pspurp-launcher](https://github.com/cosh03/pspurp-launcher) |
| HOME-menu plugin (PRO/ARK) | [cosh03/pspurp-menu](https://github.com/cosh03/pspurp-menu) |
| RPG Maker 2000/2003 (EasyRPG Player fork) | [cosh03/Player, branch psp-pspurp](https://github.com/cosh03/Player/tree/psp-pspurp) |
| PICO-8 (FAKE-08 fork) | [cosh03/fake-08, branch psp](https://github.com/cosh03/fake-08/tree/psp) |
| TIC-80 | [cosh03/pspurp-tic80](https://github.com/cosh03/pspurp-tic80) |
| LÖVE (love2d) | [cosh03/pspurp-love](https://github.com/cosh03/pspurp-love) |
| Bitsy | [cosh03/pspurp-bitsy](https://github.com/cosh03/pspurp-bitsy) |
| Adventure Game Studio (AGS fork) | [cosh03/pspurp-ags, branch psp](https://github.com/cosh03/pspurp-ags/tree/psp) |
| GBA/GB/GBC/NES via RetroArch | [cosh03/pspurp-retro](https://github.com/cosh03/pspurp-retro) |
| PSPLink fork (USB debugging) | [cosh03/psplinkusb, branch pspurp](https://github.com/cosh03/psplinkusb/tree/pspurp) |
| Community backend | [cosh03/pspurp-community](https://github.com/cosh03/pspurp-community) |

Most people never build this repo: the PSPURP app ships a tested build and installs it on the Memory
Stick for you. Download the app from the [PSPURP releases](https://github.com/cosh03/pspurp/releases).

In PSPURP the app imports an AGS game (the Windows `.exe` or a data file), takes the game data out of the
executable, repacks the sprites for the PSP and syncs it to the card; the cover launcher starts it in the
shared player `PSP/GAME/PSPURP/players/ags/`. A per-game EBOOT with its own XMB icon also works.

## Status and compatibility

Honest summary as of December 2026: **early, but real games run on hardware.**

- **Tested on real hardware** (PSP Street E1000, 64 MB, PRO CFW): *I Only Arrive When Not 4 Today*
  (IOAWN4T) runs at 31–59 fps with the GE renderer after the app's import-time sprite repack
  (885 MB → 67 MB on the card). An out-of-memory crash after about 6 minutes was an upstream managed-object
  slot leak, now fixed here.
- **Emulator only (PPSSPP)** so far: Buccaneer, Grandad, Jammer, Berthold's Return, Black Sect 2,
  Bear in Venice (1280x720) at about 39–40 fps, Don't Give Up the Cat at about 28 fps.
- A 64 MB PSP (2000/3000/Street/Go) is needed for most games; the PSP-1000 has too little memory.
- 32-bit games run in 16-bit colour (`AGS_FORCE_16BIT`); alpha sprites are blended with dithering.
  High-resolution games are downscaled (screen modes: Nearest, Sharp, Pixel-perfect, Smooth, Stretch).
- Ogg Vorbis music costs CPU on a 333 MHz PSP (the Media Engine cannot decode Vorbis); Tremor is used.
- Plugins: only AGS's built-in plugin replacements; games that need other `ags*.dll` plugins may fail.
- Not done yet / open: hardware fps of more games, some title-screen GUI buttons not reachable with
  L/R, tint is an approximation.
- Not yet merged here: a round of changes built and tested off-tree (game files reopened after
  sleep/resume, ARGB4444 sprite format for the app's repack v5, soft-alpha glows on 16-bit surfaces,
  smaller audio decode bursts, PSPURP remote input, themed error screen, triple-buffered flips).

### Controls

| PSP | AGS |
|---|---|
| Analog stick | mouse cursor (with acceleration) |
| D-pad | fine cursor moves |
| Cross / Circle | left / right mouse button |
| Square / Triangle | Space / Enter |
| Select + Square / Select + Triangle | F5 (save) / F7 (restore) |
| Start / Select | Esc (game menu) / Tab (inventory in many games) |
| L / R | jump the cursor to the previous / next clickable thing in the room |
| Select + L | next screen mode |
| L + R + Start (hold 1 s) | quit to the launcher or the XMB |

A `psp.cfg` in the game folder (same ini format as `acsetup.cfg`) overrides settings, for example
`[graphics] driver=Software`.

## What this fork changes

All PSP work is in these places (see `git log` of the `psp` branch for every change):

- `Engine/platform/psp/`: the platform driver (`acplpsp.cpp`, forced config), module info, heap and
  333 MHz setup, HOME/power callbacks, a single `psp_leave()` exit path, PSPURP launch protocol
  (`argv[1]` = game folder, `argv[2]` = EBOOT to return to, `pspurp-return=<reason>`), `lastrun.log`,
  a virtual mouse (`psp_input.cpp`), sprite prefetch thread, a big-block allocator, a crash logger
  (`PSP/exception/` kernel module that writes EPC/BadVAddr/stack to `lastrun.log`).
- `Engine/gfx/ali3dpsp.*`: **PSPGE renderer**, modelled on the OpenGL renderer: sprites in 64-texel
  strips, 5650/5551/4444 and paletted textures, VRAM cache with LRU, native-resolution render target
  then a scaled blit. The software renderer (SDL2) still works.
- Memory for big games: half-size room masks and textures, streamed 32-bit backgrounds, paged font glyph
  cache, sprite cache sized from free heap, room arena.
- Audio: SDL2 + mojoAL + SDL_sound at 44.1 kHz, fixed-point resampling, Tremor, decoding outside the
  global lock, PCM cache for short clips.
- Upstream-worthy fixes: strict alignment (`AGS_STRICT_ALIGNMENT` in WFN font and LZW reads, which power
  the PSP off on unaligned access), and the `IndexedObjectPool::Free` slot leak.
- `PSP/`: build, import check, test and benchmark scripts for this port.

## Building

Needs the [pspdev](https://github.com/pspdev/pspdev) toolchain (with its SDL2 port) and CMake on a Linux
build host.

```sh
PSPDEV=/path/to/pspdev PSP/build.sh      # CMake configure (pspdev.cmake), build, import check, exception.prx
```

Output: `build-psp/EBOOT.PBP` and `build-psp/exception.prx` (copy both next to each other). The build
forces `int32_t` to `int` (newlib makes it `long`), uses `--wrap` for exit/abort/assert and checks that
every import stub is in exactly one library (`PSP/check-imports.py`). `PSP/badstubs.sh` relinks an
unstripped ELF for `psp-addr2line`. `PSP/sync.sh` is our helper to copy a working tree to a build host.

Standalone use: put `EBOOT.PBP` and `exception.prx` in `ms0:/PSP/GAME/<name>/` and the game data next to
them (the PSPURP app does the data extraction and sprite repack for you).

## Testing

- **PPSSPP:** `PSP/test.sh`, `PSP/gametest.sh <dir> <name>` and `PSP/bench.sh <tag> <PSPGE|Software>`
  drive PPSSPP under Xvfb. Use the PSP-2000 model (large memory). PPSSPP allows unaligned access and is
  faster than hardware, so always confirm on a PSP.
- **Host build with UBSan** (system SDL2, `-fsanitize=alignment`) finds unaligned reads before they
  power off a real PSP.
- **Hardware with PSPLink:** the [PSPURP PSPLink fork](https://github.com/cosh03/psplinkusb/tree/pspurp);
  `lastrun.log` in the game folder shows startup milestones, stats and the crash address. A file named
  `debuglog` in the game folder enables `agsdebug.log`.

## Based on / credits

- **[Adventure Game Studio](https://github.com/adventuregamestudio/ags)** — engine created by Chris Jones
  and developed by the AGS team and contributors ([adventuregamestudio.co.uk](https://www.adventuregamestudio.co.uk)).
  This is their engine; the PSP port adds a platform layer and a renderer.
- The earlier AGS PSP port by JJS (documented in [PSP/README.md](PSP/README.md)) showed the way.
- [pspdev](https://github.com/pspdev) toolchain, PSPSDK and its SDL2 port; mojoAL, SDL_sound, Tremor
  and the other libraries listed in [Copyright.txt](Copyright.txt).
- Play and support the games' authors: AGS games are their work and are not distributed here.

## License

Artistic License 2.0, the same as upstream AGS: see [License.txt](License.txt) and
[Copyright.txt](Copyright.txt) for third-party components. The PSP changes are Copyright (c) 2026 PSPURP
contributors, under the same licence; upstream copyright notices are unchanged.
