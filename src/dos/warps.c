/* The cheat menu's places (cheats.c): on each world map those that lead
 * somewhere, and the Warp Zone's pipe to each world, worked out at start
 * from the world maps' tables in the ROM's data (loaded from SMB3.BIN), as
 * tools/warptab.py works them out from the disassembly (its --list prints
 * the same).
 *
 * Each world's tables (bank 12, through the pointer tables the game's
 * Map_PrepareLevel uses) list the places on the map that lead somewhere:
 * the row and tileset (ByRowType), the screen and column (ByScrCol), the
 * level's layout. The game finds the entry for Mario's position by
 * searching from the screen's first entry (ByXHi_InitIndex) for the first
 * one in his row, then on from there for the first one in his column, so
 * an entry whose position finds another entry first cannot be reached:
 * left out. What the menu calls each place comes from the map tile there
 * (the map's screens of 9 rows of 16 tiles, ended by $FF): the level
 * panels 1-10, fortresses, Toad houses, spade panels and the like; places
 * under map objects (World 7's piranha plants, World 8's tanks and ships)
 * by their layout. Worlds 1-7's airships are not in the tables: the game
 * enters one through Map_EnterViaID 2, the menu putting Mario on the
 * king's castle. Only the tables' addresses are in the program
 * (routines.h, from gen_c.py). */
#include "cpu.h"
#include "routines.h"
#include "warps.h"

struct warp_place WARPFAR warp_places[WARP_MAX];
uint8_t warp_first[9];
uint8_t WARPFAR warp_pipes[8][3];

#define MAP_BANK 12
#define ENT_MAX 64                          /* (World 6 has 57) */
#define TILE_KINGS_CASTLE 0xC9

struct ent { uint8_t y, x, xhi, type, reach; int tile; uint16_t layout; };

static unsigned rb(uint16_t a)
{
    return rom_bank_byte(MAP_BANK, a);
}

static unsigned rw(uint16_t a)
{
    return rb(a) | rb((uint16_t) (a + 1)) << 8;
}

/* World w's (0-8) entries */
static int entries(int w, struct ent *e)
{
    unsigned rows = rw((uint16_t) (SYM_Map_ByRowType + 2 * w)), cols = rw((uint16_t) (SYM_Map_ByScrCol + 2 * w));
    unsigned init = rw((uint16_t) (SYM_Map_ByXHi_InitIndex + 2 * w));
    unsigned lays = rw((uint16_t) (SYM_Map_LevelLayouts + 2 * w)), tiles = rw((uint16_t) (SYM_Map_Tile_Layouts + 2 * w));
    int n = (int) (cols - rows), i, j, screens = 0, s;
    for (s = 1; s <= 4 && !screens; s++)        /* (the screens: up to the $FF) */
        if (rb((uint16_t) (tiles + 144 * s)) == 0xFF)
            screens = s;
    if (n > ENT_MAX)
        n = ENT_MAX;
    for (i = 0; i < n; i++) {
        unsigned r = rb((uint16_t) (rows + i)), c = rb((uint16_t) (cols + i));
        int k;
        e[i].y = (uint8_t) (r & 0xF0);
        e[i].x = (uint8_t) ((c & 0x0F) << 4);
        e[i].xhi = (uint8_t) (c >> 4);
        e[i].type = (uint8_t) (r & 0x0F);
        /* the game's search for this position */
        j = e[i].xhi < 4 ? (int) rb((uint16_t) (init + e[i].xhi)) : 0;
        while (j < n && (rb((uint16_t) (rows + j)) & 0xF0) != e[i].y)
            j++;
        while (j < n && rb((uint16_t) (cols + j)) != c)
            j++;
        e[i].reach = (uint8_t) (j == i);
        k = e[i].xhi * 144 + ((e[i].y >> 4) - 2) * 16 + (int) (c & 0x0F);
        e[i].tile = k >= 0 && k < screens * 144 ? (int) rb((uint16_t) (tiles + k)) : -1;
        e[i].layout = (uint16_t) (w < 8 ? rw((uint16_t) (lays + 2 * i)) : 0);
    }
    return n;
}

static int kind_of(const struct ent *e)
{
    static const uint16_t lay[6] = {SYM_W7I1L, SYM_W7I2L, SYM_W8T1L, SYM_W8T2L, SYM_W8BSL, SYM_W8AirshipL};
    static const uint8_t lay_kind[6] = {WK_PLANT, WK_PLANT, WK_TANK, WK_TANK, WK_NAVY, WK_AIRSHIP};
    int i;
    for (i = 0; i < 6; i++)
        if (e->layout == lay[i])
            return lay_kind[i];
    if (e->tile >= 0x03 && e->tile <= 0x0C)
        return WK_PANEL;
    switch (e->tile) {
    case 0x67: case 0xEB: return WK_FORT;
    case 0x50: case 0xE0: return WK_TOAD;
    case 0xE8: return WK_SPADE;
    case 0x5F: return WK_TOWER;
    case 0x68: return WK_QUICKSAND;
    case 0x69: return WK_PYRAMID;
    case 0xCC: return WK_CASTLE;
    case 0xE6: return WK_HAND;
    }
    return -1;
}

/* the menu's order: by kind, the panels by number, then by map position */
static int before(const struct warp_place WARPFAR *a, const struct warp_place WARPFAR *b)
{
    if (a->kind != b->kind)
        return a->kind < b->kind;
    if (a->num != b->num)
        return a->num < b->num;
    if (a->xhi != b->xhi)
        return a->xhi < b->xhi;
    if (a->x != b->x)
        return a->x < b->x;
    return a->y < b->y;
}

void warps_init(void)
{
    struct ent e[ENT_MAX];                  /* (on the stack: once, at start) */
    unsigned count = 0;
    int w, n, i, j, d;
    for (w = 0; w < 8; w++) {
        unsigned first = count, per[WK_SPADE + 1];
        warp_first[w] = (uint8_t) count;
        n = entries(w, e);
        for (i = 0; i < n && count < WARP_MAX - 1; i++) {
            int k = kind_of(&e[i]);
            unsigned p;
            if (!e[i].reach || k < 0)
                continue;
            for (p = first; p < count; p++)     /* (a position once) */
                if (warp_places[p].y == e[i].y && warp_places[p].x == e[i].x && warp_places[p].xhi == e[i].xhi)
                    break;
            if (p < count)
                continue;
            warp_places[count].y = e[i].y;
            warp_places[count].x = e[i].x;
            warp_places[count].xhi = e[i].xhi;
            warp_places[count].kind = (uint8_t) k;
            warp_places[count].num = (uint8_t) (k == WK_PANEL ? e[i].tile - 2 : 0);
            warp_places[count].via = 0;
            count++;
        }
        if (w < 7)                              /* the airship: Mario on the king's castle */
            for (i = 0; i < n; i++)
                if (e[i].tile == TILE_KINGS_CASTLE) {
                    warp_places[count].y = e[i].y;
                    warp_places[count].x = e[i].x;
                    warp_places[count].xhi = e[i].xhi;
                    warp_places[count].kind = WK_AIRSHIP;
                    warp_places[count].num = 0;
                    warp_places[count].via = 2;
                    count++;
                    break;
                }
        for (i = (int) first + 1; i < (int) count; i++) {   /* (insertion sort: stable) */
            struct warp_place t = warp_places[i];
            for (j = i; j > (int) first && before(&t, &warp_places[j - 1]); j--)
                warp_places[j] = warp_places[j - 1];
            warp_places[j] = t;
        }
        /* the kinds other than panels numbered 1, 2... by that order; a
           kind there is one of: no number */
        for (i = 0; i <= WK_SPADE; i++)
            per[i] = 0;
        for (i = (int) first; i < (int) count; i++)
            if (warp_places[i].kind != WK_PANEL)
                warp_places[i].num = (uint8_t) ++per[warp_places[i].kind];
        for (i = (int) first; i < (int) count; i++)
            if (warp_places[i].kind != WK_PANEL && per[warp_places[i].kind] == 1)
                warp_places[i].num = 0;
    }
    warp_first[8] = (uint8_t) count;
    /* the Warp Zone: its reachable entry of each type (the world) */
    n = entries(8, e);
    for (d = 0; d < 8; d++)
        for (i = 0; i < n; i++)
            if (e[i].reach && e[i].type == d) {
                warp_pipes[d][0] = e[i].y;
                warp_pipes[d][1] = e[i].x;
                warp_pipes[d][2] = e[i].xhi;
                break;
            }
}
