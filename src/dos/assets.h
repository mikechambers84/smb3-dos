/* SMB3.BIN: the ROM's data and graphics, read at start (assets.c). */
#ifndef ASSETS_H
#define ASSETS_H

/* Read the ROM's data arrays from the file (tools/mkbin.c makes it from
   the player's ROM) and leave it open for the graphics (chr_dos.c); 0 on
   success, otherwise -1 after printing why. */
int assets_load(const char *path);

#endif
