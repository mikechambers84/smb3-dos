/* Cheats for the DOS game: the cheat keys and the cheat menu (cheats.c). */
#ifndef CHEATS_H
#define CHEATS_H

#include <stdint.h>
#include "mx.h"

/* The keyboard (dosmain.c): keys held down, by scan code; and keys that
   went down since their entry was cleared (not the key's repeats) */
extern volatile uint8_t kb_down[128], kb_hit[128];

/* Each frame, before the game's (pc: where the game waits for the frame):
   the cheat keys, the cheats that last (invincibility, a P-Wing waiting
   for the raccoon suit) and a warp under way */
void cheat_frame(uint16_t pc);

/* The buttons the game gets: the player's, or the warp's own while one is
   under way */
uint8_t cheat_pad(uint8_t pad);

/* The menu, over the picture shown (view, in page 'page'), until it is
   closed; sound: the AdLib is playing (silenced while the menu is open).
   keys: scripted menu keys (U D L R, E Enter, X Esc, S save the picture;
   closed when they run out), or 0 for the keyboard. */
void cheat_menu(const struct mx_view *view, int page, int sound, const char *keys);

/* The VGA palette slots the menu draws with, and the NES colours that
   stand for them in saved pictures */
#define CHEAT_SLOT0 40
#define CHEAT_SLOTS 5
uint8_t cheat_nes_colour(uint8_t slot);

/* dosmain.c: save the picture shown (Snnnnn.IDX) */
void dos_save_shot(void);

#endif
