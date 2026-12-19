/* The cheat menu's places, worked out at start from the ROM's data
   (warps.c). */
#ifndef WARPS_H
#define WARPS_H

#include <stdint.h>

#if defined(__I86__) || defined(_M_I86)
#define WARPFAR __far
#else
#define WARPFAR
#endif

/* kinds of places, in the order the menu lists them */
enum { WK_PANEL, WK_FORT, WK_TOWER, WK_QUICKSAND, WK_PYRAMID, WK_PLANT, WK_HAND, WK_TANK, WK_NAVY, WK_AIRSHIP,
       WK_CASTLE, WK_TOAD, WK_SPADE };

/* Mario's map position; the kind of place; the panel's number, or 1, 2...
   of a kind (0: the only one); Map_EnterViaID (2: the world's airship) */
struct warp_place { uint8_t y, x, xhi, kind, num, via; };

#define WARP_MAX 160
extern struct warp_place WARPFAR warp_places[WARP_MAX];
extern uint8_t warp_first[9];               /* each world's first place in warp_places; [8]: the end */
extern uint8_t WARPFAR warp_pipes[8][3];    /* the Warp Zone (World 9) pipe to each world: y, x, xhi */

/* Work them out, once the ROM's data is loaded */
void warps_init(void);

#endif
