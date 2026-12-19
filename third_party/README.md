# Third-party code

| Folder | Source | Version | License |
|---|---|---|---|
| `agnes` | https://github.com/kgabis/agnes | commit 0e4220b084c467e39c04805d955e78c463feadd0 (agnes 0.2.0) | MIT, see `agnes/LICENSE` |

`agnes` is the reference NES emulator for the PC test tools only (the
lockstep check runs the original ROM in it); it is never part of the DOS
game. It is used unmodified: `src/pc/agnes_ref.c` includes `agnes.c`, after
renaming its struct field `interrupt`, which is a keyword in Open Watcom C.
Only `agnes.c` and `agnes.h` are here, with its license and readme: not its
tests, examples and screenshots.
