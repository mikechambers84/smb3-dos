# Super Mario Bros 3 for DOS

Super Mario Bros. 3 (NES, US version, PRG1) as a 16-bit real-mode DOS
program, for VGA and for CGA, with AdLib sound.

It is not an emulator. A translator turns the 6502 code of Southbird's
disassembly into 8086 assembly (or C) when the program is built, and the
port draws the picture from the game's own state: VGA Mode X with hardware
scrolling, or CGA's 320x200 in 4 colours. The translation is checked
against the original ROM, frame by frame, in all 180 levels.

The programs hold none of the ROM's levels, music or graphics. **You need
your own ROM**: `MKBIN` makes the data file the game reads from it.

| | | |
|:---:|:---:|:---:|
| <img src="screenshots/title.png" width="256" alt="The title screen on VGA"> | <img src="screenshots/map.png" width="256" alt="The World 1 map on VGA"> | <img src="screenshots/airship.png" width="256" alt="World 1's airship on VGA"> |
| Title screen | World 1 map | Airship |
| <img src="screenshots/level.png" width="256" alt="World 1-1 on VGA"> | <img src="screenshots/level-cga.png" width="256" alt="The same moment of World 1-1 in CGA's four colours"> | <img src="screenshots/cheats.png" width="256" alt="The cheat menu over World 1-1"> |
| World 1-1, VGA | The same frame, CGA | The cheat menu |

## What it needs

| | `SMB3.EXE` (VGA) | `SMB3CGA.EXE` |
|---|---|---|
| Graphics | VGA | CGA, or a card that has its modes (EGA, VGA) |
| Free conventional memory | 540 KB; 580 KB recommended | 580 KB |
| CPU | any from the 8088 up; see below | the same |

Both also need DOS, about 1.1 MB on a hard disk (code is loaded from the EXE
during play) and, for sound, an AdLib or compatible card. `MEM` shows the
free memory as the "largest executable program size"; with too little the
program does not start, and within a few KB of the limit it quits without a
message. `DOS=HIGH` and loading drivers high help. A disk cache helps on a
slow disk.

Note: Certain VGA cards may not work properly with the hardware scrolling,
but it seems to be rare.

What to expect from the CPU:

| CPU | |
|---|---|
| 386SX, 25 MHz | full speed, on a 386SX-25 |
| 286, 16 MHz | plays well, often around 30-40 FPS; some frames are skipped in busy scenes |
| 8088, V20 | runs, but too slow to play |

## Playing

Put `SMB3.EXE` (or `SMB3CGA.EXE`), `MKBIN.EXE` and your ROM, named
`SMB3.NES`, in one folder, then:

    MKBIN
    SMB3

`MKBIN` writes `SMB3.BIN` and is needed only once; `MKBIN ROM BIN` takes
other names. The ROM must be the US version, revision PRG1, as an iNES file
(CRC-32 `0B742B33`, or `2E6301ED` without the 16-byte header). Any other is
refused.

| Key | |
|---|---|
| Arrows | move |
| X, Z | A (jump), B (run, fire) |
| Enter, Right Shift | Start, Select |
| Alt+Q | quit to DOS |
| P | next palette (CGA) |

Cheats:

| Key | |
|---|---|
| Alt+C | the cheat menu: suits, Starman, P-Wing, lives, items, and a warp to any world or level |
| 0-6, in a level | suit: small, big, fire, raccoon, frog, tanooki, hammer |
| I, in a level | invincibility on and off |
| J, in a level | jumping in the air on and off |

Options (`-h` lists them all):

| Option | |
|---|---|
| `-q` | no sound |
| `-e N` | VGA: draw every Nth frame (1-6), so that motion is even; try 3 or 4 on a 286 |
| `-k N` | skip at most N frames in a row (default 9); 0 draws every frame and slows the game down instead |
| `-N` | VGA: do not load a scene's code and graphics in advance |
| `-p N` | CGA: start with palette 1, 2 or 3 |
| `-P` | print where the time went on exit |

## Building

On Windows, with:

- [Open Watcom 2.0](https://github.com/open-watcom/open-watcom-v2) in
  `C:\WATCOM` (or set `WATCOM`), with its 16-bit DOS and 32-bit Windows
  libraries;
- Python 3, with no extra packages.

Keep the repository in a path **without spaces**: the build does not work in
one that has them.

    python tools/xlat/gen_c.py --asm all --out build/genall
    python tools/build_dos.py --gen build/genall smb3 smb3cga mkbin

The first translates the game into `build/genall`, the second writes
`SMB3.EXE`, `SMB3CGA.EXE` and `MKBIN.EXE` to `build/dos`. No ROM is needed
for this. (Without `--asm all` the translator writes C, which the PC tools
below use; a DOS build from it is bigger and slower.)

`src/render/mxa.asm` is generated too, and is in the repository: after a
change to `tools/mxagen.py` or `tools/mxa_sprite.asm`, run
`python tools/mxagen.py`.

## Testing

The tests run on the PC and need the ROM as `smb3.nes` in the repository's
root (it is ignored by git).

    python tools/xlat/gen_c.py
    python tools/build_pc.py

| Command | |
|---|---|
| `python tools/xlat/check_asm.py` | the translator's model of the source, byte for byte against the ROM |
| `build\pc\lockstep smb3.nes 3600` | the translated game beside the original ROM in an emulator: memory compared each frame |
| `python tools/levelruns.py --lockstep-args "-V 1 -X"` | the same in all 180 levels, with the Mode X picture compared too (`-V 1 -C`: CGA) |
| `python tools/dosrun.py 286 DIR "SMB3 -q"` | run a DOS program from `DIR` in DOSBox-X at a chosen speed |
| `python tools/doscheck.py` | the DOS build against the PC build (needs `build_dos.py smb3dos`) |

The last two need [DOSBox-X](https://dosbox-x.com) in `C:\DOSBox-X` (or set
`DOSBOX_X` to its EXE). The PC tools cannot run the 8086 drawing routines;
check those in DOSBox-X or on a real machine, with pictures saved by `-S`.

## What is where

| Path | |
|---|---|
| `smb3.asm`, `PRG/` | the disassembly: what the translator reads |
| `tools/xlat/` | the translator: assembler model, analysis, C and 8086 back ends |
| `src/core/` | what the translated code runs on: memory, bank switching, sound state, AdLib |
| `src/render/` | the Mode X and CGA renderers |
| `src/dos/` | the DOS program: keyboard, timing, loading, cheats |
| `src/pc/` | the PC test programs, and two files the DOS games share with them |
| `tools/` | the build, test and measuring scripts |
| `third_party/` | agnes, the NES emulator the tests compare with; not used in the game |

## The disassembly

`smb3.asm` and `PRG/` are the program part of Southbird's disassembly of
Super Mario Bros. 3 (US, PRG1), kept because the translator reads them. The
graphics (`CHR/`) are not here, so this repository does not assemble into a
ROM; nor are the files for Southbird's level editor and music tool.

## Credits

- The disassembly: Southbird.
- [agnes](https://github.com/kgabis/agnes) by Krzysztof Gabis (MIT): the
  reference emulator in the tests; see
  [third_party/README.md](third_party/README.md).

Super Mario Bros. 3 is Nintendo's. This project is unofficial and has no
connection with Nintendo.
