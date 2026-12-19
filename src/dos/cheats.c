/* Cheats for the DOS game (see cheats.h).
 *
 * Keys, in a level: 0-6 the suit (0 small, 1 big, 2 fire, 3 raccoon, 4
 * frog, 5 tanooki, 6 hammer), I invincibility on and off, J jumps in the
 * air on and off. Alt+C opens the cheat menu, over the picture, while the
 * game waits: those again, the Starman, a P-Wing, 99 lives, a full set of
 * items, and a warp to any world's map or to any place on a map that
 * leads somewhere (levels, fortresses, airships, Toad houses, spade
 * panels...: warps.c, from the ROM's maps). Up and down pick,
 * left and right change the choice, Enter does it and closes the menu,
 * Esc (or Alt+C) closes it.
 *
 * The suit goes through the game's suit queue (Player_QueueSuit, as its
 * items do); the Starman and the P-Wing set what the game sets when a
 * level starts with one used on the map.
 *
 * Invincibility is the game's unused debug flag Player_DebugNoHitFlag,
 * which Player_GetHurt checks (enemies, shots, spikes), plus a stop to the
 * other ways a level kills (Player_Die's callers):
 * - Time: its debug mode flag (Debug_Flag $80) skips the time-up check;
 *   the clock stops at 000. (The flag's other use, Select changing the
 *   suit, is kept from it: Select is masked.)
 * - Pits: the game kills once Mario's sprite is in the band below the
 *   playfield (Player_SpriteY $C0-$CF, from the last frame drawn). Falling
 *   through $B0-$CF he is bounced back up instead (with that Y put back
 *   to $BF if it is past it already).
 * - Lava (fortresses and World 4's giant levels: Player_DoLavaDonutArrow-
 *   Bounce, the lava tile under his feet): if his feet are on it, or will
 *   be after this frame's move, he bounces off (lifted out first if in).
 * Being crushed (pushed off the left edge of an autoscrolling screen
 * against a wall) still kills: there is no safe place to put him.
 *
 * Air jumps: A jumps in the air too. The game lets him while
 * Player_AllowAirJump counts down (a few frames after he walks off a
 * ledge, say); it is set for the frame A goes down in the air, and the
 * jump clears it. (Not for longer: while it is set the game also skips
 * the jump and fall poses and the raccoon's tail wag.)
 *
 * A warp goes through the game's own paths, a step at a time (each frame,
 * warp_frame), so that nothing is restarted and lives, score, items and
 * the map's progress stay as they are:
 * - From a level: the level ends as when Mario dies (Map_ReturnStatus 1,
 *   Level_ExitToMap), with a life added first for the one the map takes;
 *   he keeps his suit and skids back to where he stood before.
 * - To another world: from the map, through the Warp Zone's pipe to it.
 *   With World_Num 8 (World 9) the game takes the place found at Mario's
 *   position as the world to go to (Map_PrepareLevel's World 9 bypass)
 *   and starts that world's map, new, as a warp whistle does.
 * - Into a place: Mario is put on it and presses A, with the map tile
 *   there made a level panel for that frame (World 8's tanks and ships
 *   stand on paths; the Warp Zone's pipes are on another map); the game
 *   then finds the place in the world's table for his position, as
 *   always. Map_EnterViaID 2 makes it the airship, for Worlds 1-7. The
 *   map scroll the game saves for the way back is then set to his screen
 *   (it saved the one shown).
 * - From the title screen: the game's debug menu, with the world chosen
 *   (Start); the debug flag and the debug menu's items are then taken
 *   back, a new game as from the 1P menu.
 */
#include <stdio.h>
#include <string.h>
#include <conio.h>
#include <i86.h>
#include "cpu.h"
#include "mx.h"
#include "vga.h"
#include "vflip.h"
#include "opl.h"
#include "cheats.h"
#include "warps.h"
#ifdef SMB3_CGA
#include "cga.h"
#endif

/* ---- the game's RAM ------------------------------------------------------------- */

#define LEVEL_EXITTOMAP     0x0014
#define MAP_ENTERVIAID      0x001E
#define WORLD_MAP_Y         0x0075      /* (these: + Player_Current) */
#define WORLD_MAP_XHI       0x0077
#define WORLD_MAP_X         0x0079
#define WORLD_MAP_MOVE      0x007B
#define MAP_WARPWIND_FX     0x008B
#define TITLE_STATE         0x00DE      /* (title screen context) */
#define PLAYER_XHI          0x0075      /* (these: level context) */
#define PLAYER_YHI          0x0087
#define PLAYER_X            0x0090
#define PLAYER_Y            0x00A2
#define PLAYER_SPRITEY      0x00B4
#define PLAYER_XVEL         0x00BD
#define PLAYER_YVEL         0x00CF
#define PLAYER_INAIR        0x00D8
#define PLAYER_SUIT         0x00ED
#define PLAYER_ISDYING      0x00F1
#define DEBUG_FLAG          0x0160
#define WORLD_NUM_DEBUG     0x03C8
#define PLAYER_POWER        0x03DD
#define PLAYER_ALLOWAIRJUMP 0x041F      /* (level context) */
#define LEVEL_JCTCTL        0x03DE
#define LEVEL_7VERTICAL     0x03EF
#define SOUND_QPLAYER       0x04F1
#define SOUND_QLEVEL1       0x04F2
#define SOUND_QMUSIC2       0x04F5
#define PLAYER_ABOVETOP     0x0544
#define PLAYER_STARINV      0x0553
#define PLAYER_HALTTICK     0x0556
#define PLAYER_FLYTIME      0x056E
#define PLAYER_QUEUESUIT    0x0578
#define PLAYER_INPIPE       0x058C
#define INVENTORY_OPEN      0x05F2
#define LEVEL_TILESET       0x070A
#define MAP_PAN_COUNT       0x0710
#define MAP_RETURNSTATUS    0x0713
#define MAP_PREV_XOFF       0x0722      /* + Player_Current */
#define MAP_PREV_XHI        0x0724      /* + Player_Current */
#define PLAYER_CURRENT      0x0726
#define WORLD_NUM           0x0727
#define WORLD_ENTERSTATE    0x0728
#define MAP_OPERATION       0x0729
#define PLAYER_LIVES        0x0736      /* + Player_Current */
#define PLAYER_FALLTOKING   0x073C      /* + Player_Current */
#define MAP_PLAYER_SKIDBACK 0x073E      /* + Player_Current */
#define PLAYER_RESCUEPRINCESS 0x078D
#define W_INVENTORY         (0x7D80 - 0x6000)   /* WRAM: Mario's 28 items; Luigi's 35 bytes on */
#define W_INVENTORY2        (0x7DA3 - 0x6000)
#define W_PLAYER_NOHIT      (0x7CFF - 0x6000)

#define SND_POWER   0x20                /* Sound_QLevel1: power-up, 1-up, the lost suit's poof */
#define SND_1UP     0x40
#define SND_POOF    0x80
#define SND_PLAYERJUMP 0x01             /* Sound_QPlayer */
#define MUS2A_INVINCIBILITY 0x0A
#define TILE2_LAVATOP 0x94
#define BOUNCE      0x90                /* Player_YVel -$70: up about 5 tiles */
#define PAD_A       0x01                /* (hw_buttons: A B Select Start Up Down Left Right) */
#define PAD_B       0x02
#define PAD_SELECT  0x04
#define PAD_START   0x08

/* Where the game waits for the frame: in the title screen and its menus;
   on the world map and in levels (GraphicsBuf_Prep_And_WaitVSync) */
#define TITLE_WAIT_PC 0xA81C
#define GAME_WAIT_PC  0x96FB

enum { CTX_OTHER, CTX_TITLE, CTX_MAP, CTX_LEVEL };

static uint16_t last_pc;

/* The title screen, the world map, a level (Level_Tileset 1-14: 15 to 17
   are the spade and card games), or something else */
static int context(void)
{
    uint8_t ts = RAM[LEVEL_TILESET];
    if (last_pc == TITLE_WAIT_PC)
        return CTX_TITLE;
    if (last_pc != GAME_WAIT_PC)
        return CTX_OTHER;
    if (ts == 0)
        return CTX_MAP;
    return ts <= 14 ? CTX_LEVEL : CTX_OTHER;
}

static int player(void)
{
    return RAM[PLAYER_CURRENT] & 1;
}

static int in_level_alive(void)
{
    return context() == CTX_LEVEL && !RAM[PLAYER_ISDYING];
}

/* ---- the cheats ------------------------------------------------------------------ */

static int invincible, air_jumps, pwing_pending;

/* The cheats in a level make a sound: the power-up for a suit, the 1-up
   for invincibility on and for lives, the lost suit's poof for off */
static void level_sound(uint8_t snd)
{
    if (context() == CTX_LEVEL)
        RAM[SOUND_QLEVEL1] |= snd;
}

static void do_suit(int suit)
{
    RAM[PLAYER_QUEUESUIT] = (uint8_t) (suit + 1);
    level_sound(SND_POWER);
}

static void do_invincible(void)
{
    invincible ^= 1;
    level_sound(invincible ? SND_1UP : SND_POOF);
    if (!invincible) {
        WRAM[W_PLAYER_NOHIT] = 0;
        RAM[DEBUG_FLAG] = 0;
    }
}

static void do_air_jumps(void)
{
    air_jumps ^= 1;
    level_sound(air_jumps ? SND_1UP : SND_POOF);
}

static void do_star(void)
{
    RAM[PLAYER_STARINV] = 0xE0;
    RAM[SOUND_QMUSIC2] = MUS2A_INVINCIBILITY;
}

/* The P-Wing: the P-meter full and endless flight (Player_FlyTime $FF),
   in the raccoon suit if he is not a raccoon or a tanooki already (set
   once he is: without a suit that flies the game takes the flight back) */
static void do_pwing(void)
{
    uint8_t s = RAM[PLAYER_SUIT];
    if (s != 3 && s != 5)
        do_suit(3);
    pwing_pending = 1;
}

static void do_lives(void)
{
    RAM[PLAYER_LIVES + player()] = 99;
    level_sound(SND_1UP);
}

/* As the game's debug menu: one of each of the 13 items (and a second
   warp whistle), the rest P-Wings */
static void do_items(void)
{
    unsigned base = player() ? W_INVENTORY2 : W_INVENTORY;
    int i;
    for (i = 0; i < 28; i++)
        WRAM[base + i] = (uint8_t) (i < 13 ? i + 1 : i == 13 ? 12 : 8);
    level_sound(SND_1UP);
}

static void cheat_keys(void)
{
    static const uint8_t suit_key[7] = {0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};   /* 0-6 */
    int i, ok = in_level_alive();
    for (i = 0; i < 7; i++)
        if (kb_hit[suit_key[i]]) {
            kb_hit[suit_key[i]] = 0;
            if (ok)
                do_suit(i);
        }
    if (kb_hit[0x17]) {                         /* I */
        kb_hit[0x17] = 0;
        if (ok)
            do_invincible();
    }
    if (kb_hit[0x24]) {                         /* J */
        kb_hit[0x24] = 0;
        if (ok)
            do_air_jumps();
    }
}

static void bounce(void)
{
    RAM[PLAYER_YVEL] = BOUNCE;
    RAM[SOUND_QPLAYER] |= SND_PLAYERJUMP;
}

/* Invincible: out of a pit (see the top) */
static void no_pit(void)
{
    uint8_t sy = RAM[PLAYER_SPRITEY];
    if (RAM[PLAYER_ABOVETOP] || !RAM[PLAYER_INAIR] || (RAM[PLAYER_YVEL] & 0x80) || sy < 0xB0 || sy >= 0xD0)
        return;
    bounce();
    if (sy >= 0xC0)
        RAM[PLAYER_SPRITEY] = 0xBF;
}

/* The tile at level pixel x, y (a horizontal level: its screens side by
   side in Tile_Mem, $1B0 bytes each, two pages of rows) */
static uint8_t level_tile(unsigned x, unsigned y)
{
    if (x >> 8 >= 15)
        return 0;
    return WRAM[(x >> 8) * 0x1B0u + ((y >> 8) & 1) * 0x100u + ((y & 0xF0) | ((x & 0xF0) >> 4))];
}

/* Invincible: off the lava (see the top). The game looks at the tile at
   Player_X + 8, Player_Y + 32 (his feet); this looks there and where they
   go this frame (X and Y velocities in 1/16 pixels) */
static void no_lava(void)
{
    uint8_t ts = RAM[LEVEL_TILESET];
    unsigned x, y;
    int dx, dy;
    if ((ts != 2 && ts != 11) || RAM[LEVEL_7VERTICAL] || (RAM[PLAYER_YHI] & 0x80))
        return;
    x = RAM[PLAYER_XHI] * 256u + RAM[PLAYER_X] + 8;
    y = RAM[PLAYER_YHI] * 256u + RAM[PLAYER_Y] + 32;
    dx = (int8_t) RAM[PLAYER_XVEL] / 16;
    dy = (int8_t) RAM[PLAYER_YVEL] > 0 ? (int8_t) RAM[PLAYER_YVEL] / 16 + 1 : 0;
    if (level_tile(x, y) == TILE2_LAVATOP) {
        y -= (y & 15) + 1;                      /* in it: up to just above it */
        RAM[PLAYER_Y] = (uint8_t) (y - 32);
        RAM[PLAYER_YHI] = (uint8_t) ((y - 32) >> 8);
        bounce();
    } else if (level_tile(x, y + dy) == TILE2_LAVATOP || level_tile(x + dx, y + dy) == TILE2_LAVATOP)
        bounce();
}

/* The cheats that last: invincibility (the no-hurt flag, which the level
   start clears, so it is set each frame; time, pits, lava) and a P-Wing
   waiting for the suit */
static void lasting(void)
{
    int ctx = context();
    if (invincible && ctx == CTX_LEVEL) {
        WRAM[W_PLAYER_NOHIT] = 1;
        RAM[DEBUG_FLAG] = 0x80;
        if (!RAM[PLAYER_ISDYING] && !RAM[PLAYER_HALTTICK] && !RAM[PLAYER_INPIPE]) {
            no_pit();
            no_lava();
        }
    }
    if (pwing_pending) {
        uint8_t s = RAM[PLAYER_SUIT];
        if (ctx != CTX_LEVEL)
            pwing_pending = 0;
        else if (s == 3 || s == 5) {
            RAM[PLAYER_POWER] = 0x7F;
            RAM[PLAYER_FLYTIME] = 0xFF;
            pwing_pending = 0;
        }
    }
}

/* ---- the warp ------------------------------------------------------------------- */

enum { WARP_NONE, WARP_TITLE, WARP_LEAVE, WARP_WORLD, WARP_PIPE, WARP_ENTER };
#define WARP_TIMEOUT 1800               /* frames a step may take (then the warp is dropped) */

static int warp_state, warp_world, warp_place;     /* warp_place: -1 for the world's map */
static unsigned warp_frames, warp_step;
static int warp_began;                  /* the entry enter_at pressed for has begun */
static uint8_t warp_pad;
static unsigned tile_at;                /* the map tile made a panel (WRAM, Tile_Mem), and what it was */
static uint8_t tile_was;
static int tile_made;                   /* (not put back yet) */

static void warp_next(int state)
{
    warp_state = state;
    warp_frames = 0;
    warp_step = 0;
    warp_began = 0;
}

/* On the world map, waiting for the player: nothing moving, no item
   panel or warp whistle wind */
static int map_idle(void)
{
    return context() == CTX_MAP && RAM[MAP_OPERATION] == 0x0D && !RAM[WORLD_MAP_MOVE + player()] &&
           !RAM[MAP_PAN_COUNT] && !RAM[INVENTORY_OPEN] && !RAM[MAP_WARPWIND_FX];
}

/* Put Mario on the map at y, x, xhi and press A there, on a level panel
   for this frame (the map's tiles: Tile_Mem, each screen $1B0 bytes, its
   rows of 16 from $110, as Map_GetTile reads them) */
static void enter_at(uint8_t y, uint8_t x, uint8_t xhi, uint8_t via)
{
    int p = player();
    RAM[WORLD_MAP_Y + p] = y;
    RAM[WORLD_MAP_X + p] = x;
    RAM[WORLD_MAP_XHI + p] = xhi;
    RAM[MAP_ENTERVIAID] = via;
    tile_at = xhi * 0x1B0u + 0x100u + (((y - 16u) & 0xF0) | (x >> 4));
    tile_was = WRAM[tile_at];
    WRAM[tile_at] = 0x03;                       /* TILE_PANEL1 */
    tile_made = 1;
    warp_pad = PAD_A;
}

static void tile_back(void)
{
    if (tile_made)
        WRAM[tile_at] = tile_was;
    tile_made = 0;
}

/* The frames after enter_at: the tile back; 1 once the entry has begun
   (Map_Operation $10), -1 if the press was missed */
static int entered(void)
{
    warp_step++;
    tile_back();
    if (warp_began || RAM[MAP_OPERATION] >= 0x0F || RAM[LEVEL_TILESET])
        return warp_began = 1;
    return warp_step > 4 ? -1 : 0;
}

static void warp_start(int world, int place)
{
    int ctx = context();
    tile_back();                                /* (a warp that had just pressed A: not now) */
    warp_pad = 0;
    warp_world = world;
    warp_place = place;
    warp_next(ctx == CTX_TITLE ? WARP_TITLE : ctx == CTX_LEVEL ? WARP_LEAVE : WARP_WORLD);
}

static void warp_frame(void)
{
    int p = player(), ctx = context();
    warp_pad = 0;
    if (!warp_state)
        return;
    if (++warp_frames > WARP_TIMEOUT) {
        warp_state = WARP_NONE;
        return;
    }
    switch (warp_state) {
    case WARP_TITLE:
        if (ctx == CTX_MAP) {
            /* a new game, not the debug menu's: no debug flag, no items */
            int i;
            RAM[DEBUG_FLAG] = 0;
            for (i = 0; i < 28; i++)
                WRAM[W_INVENTORY + i] = WRAM[W_INVENTORY2 + i] = 0;
            warp_next(WARP_WORLD);
        } else if (ctx == CTX_TITLE) {
            uint8_t ts = RAM[TITLE_STATE];
            if (ts == 3) {                      /* the 1P/2P menu: to the debug menu */
                RAM[TITLE_STATE] = 7;
                warp_step = 0;
            } else if (ts == 7) {               /* the debug menu: the world, then Start */
                RAM[WORLD_NUM_DEBUG] = (uint8_t) warp_world;
                warp_pad = (uint8_t) (++warp_step & 8 ? PAD_START : 0);
            } else if (ts <= 1)                 /* the opening: Start skips it */
                warp_pad = (uint8_t) (warp_frames & 8 ? PAD_START : 0);
        }
        break;
    case WARP_LEAVE:
        if (ctx == CTX_MAP)
            warp_next(WARP_WORLD);
        else if (ctx == CTX_LEVEL && !warp_step && !RAM[LEVEL_EXITTOMAP] && !RAM[PLAYER_ISDYING] &&
                 !RAM[LEVEL_JCTCTL] && !RAM[PLAYER_FALLTOKING + p] && !RAM[PLAYER_RESCUEPRINCESS]) {
            if (RAM[PLAYER_LIVES + p] < 0x7F)
                RAM[PLAYER_LIVES + p]++;        /* (the map takes it back) */
            RAM[MAP_RETURNSTATUS] = 1;
            RAM[LEVEL_EXITTOMAP] = 1;
            warp_step = 1;
        }
        break;
    case WARP_WORLD:
        if (!map_idle()) {
            if (ctx == CTX_MAP && RAM[INVENTORY_OPEN])
                warp_pad = (uint8_t) (warp_frames & 8 ? PAD_B : 0);     /* close the item panel */
        } else if (RAM[WORLD_NUM] != warp_world) {
            const uint8_t __far *pipe = warp_pipes[warp_world];
            RAM[WORLD_NUM] = 8;
            enter_at(pipe[0], pipe[1], pipe[2], 0);
            warp_next(WARP_PIPE);
        } else if (warp_place < 0)
            warp_state = WARP_NONE;
        else {
            const struct warp_place __far *w = &warp_places[warp_place];
            enter_at(w->y, w->x, w->xhi, w->via);
            warp_next(WARP_ENTER);
        }
        break;
    case WARP_PIPE:                             /* until the new world's map */
        if (entered() < 0)
            warp_next(WARP_WORLD);              /* (again) */
        else if (RAM[WORLD_NUM] == warp_world && ctx == CTX_MAP)
            warp_next(WARP_WORLD);
        break;
    case WARP_ENTER:                            /* until the place is loaded */
        if (entered() < 0)
            warp_next(WARP_WORLD);
        else if (RAM[LEVEL_TILESET]) {
            RAM[MAP_PREV_XOFF + p] = 0;
            RAM[MAP_PREV_XHI + p] = warp_places[warp_place].xhi;
            warp_state = WARP_NONE;
        }
        break;
    }
}

void cheat_frame(uint16_t pc)
{
    last_pc = pc;
    cheat_keys();
    lasting();
    warp_frame();
}

uint8_t cheat_pad(uint8_t pad)
{
    static uint8_t last;
    if (warp_state)
        return last = warp_pad;
    if (context() == CTX_LEVEL) {
        if (invincible)
            pad &= (uint8_t) ~PAD_SELECT;       /* (Debug_Flag: Select would change the suit) */
        if (air_jumps && (pad & PAD_A) && !(last & PAD_A) && RAM[PLAYER_INAIR] && !RAM[PLAYER_ISDYING])
            RAM[PLAYER_ALLOWAIRJUMP] = 2;       /* (the game counts it down before it looks) */
    }
    return last = pad;
}

/* ---- the menu's font: the game's own (CHR banks $5E and $5F, the status
   bar's and the Toad houses'), read from the ROM file ------------------------------ */

static uint8_t __far font[64][8];       /* ASCII 32-95: 8 rows, bit 7 the left pixel */
static int font_ok;

/* drawn here (the game has none): - < > : ' / */
static const uint8_t __far font_extra[6][9] = {
    {'-', 0x00, 0x00, 0x7C, 0x7C, 0x00, 0x00, 0x00, 0x00},
    {'<', 0x0C, 0x18, 0x30, 0x30, 0x18, 0x0C, 0x00, 0x00},
    {'>', 0x30, 0x18, 0x0C, 0x0C, 0x18, 0x30, 0x00, 0x00},
    {':', 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00},
    {'\'', 0x18, 0x18, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00},
    {'/', 0x06, 0x0C, 0x0C, 0x18, 0x30, 0x60, 0x00, 0x00},
};

/* A glyph from CHR tile 'tile' of the pattern table half the font is in
   ($80-$BF: bank $5E, $C0-$FF: $5F), 'up' rows higher. The letters are
   colour 0 on colour 3, the digits colour 2 outlined in 1: colours 0 and
   2 (low bit clear) are the glyph. */
static void glyph(int ch, unsigned tile, int up)
{
    const uint8_t ROMDATA *t = chr_bank(tile < 0xC0 ? 0x5E : 0x5F) + (tile & 0x3F) * 16;
    int y;
    for (y = 0; y < 8; y++)
        font[ch - 32][y] = (uint8_t) (y + up < 8 ? ~t[y + up] : 0);
}

static void font_init(void)
{
    int i, y;
    if (font_ok)
        return;
    _fmemset(font, 0, sizeof font);
    for (i = 0; i < 26; i++)
        glyph('A' + i, 0xB0 + i, 0);            /* A-Z: $B0-$C9 */
    for (i = 0; i < 10; i++)
        glyph('0' + i, 0xF0 + i, 1);            /* 0-9: $F0-$F9 (one row lower than the letters) */
    glyph('!', 0xEA, 0);
    glyph('?', 0xEB, 0);
    glyph('.', 0xE9, 0);
    glyph(',', 0x9A, 0);
    for (i = 0; i < 6; i++)
        for (y = 0; y < 8; y++)
            font[font_extra[i][0] - 32][y] = font_extra[i][y + 1];
    font_ok = 1;
}

/* ---- the menu ------------------------------------------------------------------- */

enum { M_SUIT, M_INVINCIBLE, M_AIRJUMP, M_STAR, M_PWING, M_LIVES, M_ITEMS, M_WORLD, M_LEVEL, M_COUNT };
static const char *const item_label[M_COUNT] = {"SUIT", "INVINCIBLE", "AIR JUMPS", "STARMAN", "P-WING", "LIVES",
                                                "ITEMS", "WORLD", "LEVEL"};
static const char *const item_hint[M_COUNT] = {"ENTER: PUT IT ON", "ENTER: ON OR OFF", "ENTER: ON OR OFF",
                                               "ENTER: STAR POWER", "ENTER: FLY ALL LEVEL", "ENTER: 99 LIVES",
                                               "ENTER: ONE OF EACH", "ENTER: GO TO ITS MAP", "ENTER: GO IN"};
static const char *const suit_name[7] = {"SMALL", "BIG", "FIRE", "RACCOON", "FROG", "TANOOKI", "HAMMER"};
static const char *const kind_name[] = {"", "FORTRESS", "TOWER", "QUICKSAND", "PYRAMID", "PIRANHA", "HAND TRAP",
                                        "TANK", "BATTLESHIP", "AIRSHIP", "CASTLE", "TOAD HOUSE", "SPADE GAME"};

/* Palette slots (above the game's 0-32), as 6-bit DAC values */
enum { C_BOX = CHEAT_SLOT0, C_TEXT, C_HI, C_DIM, C_EDGE };
static const uint8_t menu_dac[CHEAT_SLOTS][3] = {{2, 2, 14}, {63, 63, 63}, {63, 42, 10}, {30, 30, 38},
                                                 {63, 63, 63}};
static const uint8_t menu_nes[CHEAT_SLOTS] = {0x01, 0x30, 0x27, 0x00, 0x30};

uint8_t cheat_nes_colour(uint8_t slot)
{
    return slot >= CHEAT_SLOT0 && slot < CHEAT_SLOT0 + CHEAT_SLOTS ? menu_nes[slot - CHEAT_SLOT0] : 0x0F;
}

#define ROWS    14                      /* title, blank, 9 items, blank, hint, keys */
#define COLS    29
#define LINE_H  10
#define BOX_W   240
#define BOX_H   (ROWS * LINE_H + 8)
#define BOX_X   8
#define BOX_Y   24
#define TEXT_X  4                       /* the text's left edge in the box */
#define TEXT_Y  5
#define VALUE_COL 13

static struct mx_view view;
static int sel, suit_sel, world_sel, level_sel, menu_ctx;

/* why an item cannot be done here (0: it can) */
static const char *why_not(int item)
{
    switch (item) {
    case M_SUIT: case M_STAR: case M_PWING:
        return menu_ctx == CTX_LEVEL && !RAM[PLAYER_ISDYING] ? 0 : "ONLY IN A LEVEL";
    case M_INVINCIBLE: case M_AIRJUMP:
        return 0;
    case M_LIVES: case M_ITEMS:
        return menu_ctx == CTX_MAP || menu_ctx == CTX_LEVEL ? 0 : "ONLY IN A GAME";
    default:
        return menu_ctx == CTX_OTHER ? "NOT FROM HERE" : 0;
    }
}

static int places_in(int world)
{
    return warp_first[world + 1] - warp_first[world];
}

static void place_name(char *s, int world, int i)
{
    const struct warp_place __far *w = &warp_places[warp_first[world] + i];
    if (w->kind == WK_PANEL)
        sprintf(s, "%d-%d", world + 1, w->num);
    else if (w->num)
        sprintf(s, "%s %d", kind_name[w->kind], w->num);
    else
        strcpy(s, kind_name[w->kind]);
}

/* A row of the box's text, made when it is drawn */
struct row { char text[COLS]; uint8_t colour[COLS]; };

static void put(struct row *rw, int col, const char *s, uint8_t colour)
{
    for (; *s && col < COLS; s++, col++) {
        rw->text[col] = *s;
        rw->colour[col] = colour;
    }
}

#define HINT_ROW 12
#define ITEM_ROW(i) (2 + (i))

static void build_row(struct row *rw, int r)
{
    char v[24], b[28];
    int i = r - ITEM_ROW(0);
    memset(rw->text, ' ', COLS);
    memset(rw->colour, C_TEXT, COLS);
    if (r == 0)
        put(rw, (COLS - 6) / 2, "CHEATS", C_HI);
    else if (i >= 0 && i < M_COUNT) {
        uint8_t c = why_not(i) ? C_DIM : i == sel ? C_HI : C_TEXT;
        if (i == sel)
            put(rw, 0, ">", C_HI);
        put(rw, 1, item_label[i], c);
        v[0] = 0;
        switch (i) {
        case M_SUIT: strcpy(v, suit_name[suit_sel]); break;
        case M_INVINCIBLE: strcpy(v, invincible ? "ON" : "OFF"); break;
        case M_AIRJUMP: strcpy(v, air_jumps ? "ON" : "OFF"); break;
        case M_LIVES: strcpy(v, "99"); break;
        case M_ITEMS: strcpy(v, "FULL SET"); break;
        case M_WORLD: sprintf(v, "%d", world_sel + 1); break;
        case M_LEVEL: place_name(v, world_sel, level_sel); break;
        }
        if (i == sel && (i == M_SUIT || i == M_WORLD || i == M_LEVEL)) {
            sprintf(b, "< %s >", v);            /* (a choice: left and right) */
            put(rw, VALUE_COL - 2, b, c);
        } else
            put(rw, VALUE_COL, v, c);
    } else if (r == HINT_ROW)
        put(rw, 1, why_not(sel) ? why_not(sel) : item_hint[sel], why_not(sel) ? C_DIM : C_TEXT);
    else if (r == ROWS - 1)
        put(rw, 1, "ENTER: DO IT   ESC: BACK", C_DIM);
}

/* Line y of the box into buf (BOX_W palette slots); rw: its text row */
static void render(uint8_t *buf, int y, const struct row *rw)
{
    int gy, c, x;
    if (y < 2 || y >= BOX_H - 2) {
        memset(buf, C_EDGE, BOX_W);
        return;
    }
    memset(buf, C_BOX, BOX_W);
    buf[0] = buf[1] = buf[BOX_W - 2] = buf[BOX_W - 1] = C_EDGE;
    gy = (y - TEXT_Y) % LINE_H;
    if (y < TEXT_Y || y >= TEXT_Y + ROWS * LINE_H || gy >= 8)      /* (no text above, below or between the rows) */
        return;
    for (c = 0; c < COLS; c++) {
        uint8_t ch = (uint8_t) rw->text[c], bits, colour = rw->colour[c];
        if (ch <= 32 || ch > 95)
            continue;
        bits = font[ch - 32][gy];
        for (x = 0; x < 8; x++)
            if (bits & (0x80 >> x))
                buf[TEXT_X + c * 8 + x] = colour;
    }
}

#ifdef SMB3_CGA
/* buf onto picture line sy from BOX_X, in the CGA's colours: the box
   black, text white, the line picked magenta, dimmed cyan, the edge white
   (the renderer writes the lines whole again once the menu closes) */
static void blit(const uint8_t *buf, int sy)
{
    static const uint8_t cga_of[CHEAT_SLOTS] = {0, 3, 2, 1, 3};
    unsigned a = (unsigned) (sy & 1) * 0x2000 + (unsigned) (sy >> 1) * 80 + CGA_X0 + BOX_X / 4;
    int i;
    for (i = 0; i < BOX_W; i += 4, a++)
        CGA_PUT(a, cga_of[buf[i] - CHEAT_SLOT0] << 6 | cga_of[buf[i + 1] - CHEAT_SLOT0] << 4 |
                   cga_of[buf[i + 2] - CHEAT_SLOT0] << 2 | cga_of[buf[i + 3] - CHEAT_SLOT0]);
}
#else
/* buf onto screen line sy of the picture shown, from BOX_X: above the
   split in the page (from its start, panned), below it in the status area */
static void blit(const uint8_t *buf, int sy)
{
    unsigned base;
    int pan, p, i;
    if (sy < view.split) {
        base = view.start + (unsigned) sy * MX_PITCH;
        pan = (int) view.pan;
    } else {
        base = MX_STATUS + (unsigned) (sy - view.split) * MX_PITCH;
        pan = 0;
    }
    for (p = 0; p < 4; p++) {
        int first = (p - (pan + BOX_X)) & 3;     /* the first pixel in plane p */
        unsigned a = base + (unsigned) ((pan + BOX_X + first) >> 2);
        VGA_MASK(1 << p);
        for (i = first; i < BOX_W; i += 4, a++)
            VGA_PUT(a, buf[i]);
    }
}
#endif

/* Lines y0..y1-1 of the box */
static void draw_lines(int y0, int y1)
{
    uint8_t buf[BOX_W];
    struct row rw;
    int y, r = -1;
#ifndef SMB3_CGA
    outpw(0x3CE, 0x4005);                       /* write mode 0 */
    outpw(0x3CE, 0xFF08);                       /* all bits */
    VGA_BEGIN();
#endif
    for (y = y0; y < y1; y++) {
        int ry = y < TEXT_Y ? 0 : (y - TEXT_Y) / LINE_H;
        if (ry != r && ry < ROWS)
            build_row(&rw, r = ry);
        render(buf, y, &rw);
        blit(buf, BOX_Y + y);
    }
}

static void draw_row(int r)
{
    draw_lines(TEXT_Y + r * LINE_H, TEXT_Y + r * LINE_H + 8);
}

enum { K_NONE, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_ENTER, K_ESC, K_SHOT };

/* The next key: arrows repeat while held (after a third of a second, 12
   a second) */
static int menu_key(const char **script)
{
    static const uint8_t arrow[4] = {0x48, 0x50, 0x4B, 0x4D};
    static int held = -1;
    static unsigned long next_t;
    unsigned long now;
    int i;
    if (*script) {
        const char *k = strchr("UDLREXS", **script);
        if (!**script)
            return K_ESC;
        (*script)++;
        return k ? K_UP + (int) (k - "UDLREXS") : K_NONE;
    }
    now = vf_read();
    for (i = 0; i < 4; i++)
        if (kb_hit[arrow[i]]) {
            kb_hit[arrow[i]] = 0;
            held = i;
            next_t = now + 1193182ul / 3;
            return K_UP + i;
        }
    if (held >= 0) {
        if (!kb_down[arrow[held]])
            held = -1;
        else if ((long) (now - next_t) >= 0) {
            next_t = now + 1193182ul / 12;
            return K_UP + held;
        }
    }
    if (kb_hit[0x1C]) {
        kb_hit[0x1C] = 0;
        return K_ENTER;
    }
    if (kb_hit[0x2E]) {                         /* (C without Alt: nothing) */
        kb_hit[0x2E] = 0;
        if (kb_down[0x38])
            return K_ESC;
    }
    if (kb_hit[0x01]) {
        kb_hit[0x01] = 0;
        return K_ESC;
    }
    return K_NONE;
}

/* Enter on the item selected: do it (if it can be done here) */
static int menu_do(void)
{
    if (why_not(sel))
        return 0;
    switch (sel) {
    case M_SUIT: do_suit(suit_sel); break;
    case M_INVINCIBLE: do_invincible(); break;
    case M_AIRJUMP: do_air_jumps(); break;
    case M_STAR: do_star(); break;
    case M_PWING: do_pwing(); break;
    case M_LIVES: do_lives(); break;
    case M_ITEMS: do_items(); break;
    case M_WORLD:
        if (menu_ctx == CTX_MAP && RAM[WORLD_NUM] == world_sel)
            return 1;                           /* (there already) */
        warp_start(world_sel, -1);
        break;
    case M_LEVEL: warp_start(world_sel, warp_first[world_sel] + level_sel); break;
    }
    return 1;
}

void cheat_menu(const struct mx_view *v, int page, int sound, const char *keys)
{
    static int last_world = -1;
    int i, done = 0;
    view = *v;
    menu_ctx = context();
    for (i = 0; i < 128; i++)                   /* (keys pressed in the game, Enter say, are not the menu's) */
        kb_hit[i] = 0;
    if (sound)
        opl_silence();                          /* (the next frame keys the notes again) */
    font_init();
    if (menu_ctx == CTX_LEVEL)
        suit_sel = RAM[PLAYER_SUIT] < 7 ? RAM[PLAYER_SUIT] : 0;
    if ((menu_ctx == CTX_MAP || menu_ctx == CTX_LEVEL) && RAM[WORLD_NUM] < 8 && RAM[WORLD_NUM] != last_world) {
        world_sel = last_world = RAM[WORLD_NUM];
        level_sel = 0;
    }
#ifndef SMB3_CGA
    _disable();
    outp(0x3C8, CHEAT_SLOT0);
    for (i = 0; i < CHEAT_SLOTS * 3; i++)
        outp(0x3C9, menu_dac[i / 3][i % 3]);
    _enable();
#endif
    draw_lines(0, BOX_H);
    while (!done) {
        int k = menu_key(&keys), was = sel;
        switch (k) {
        case K_UP: sel = (sel + M_COUNT - 1) % M_COUNT; break;
        case K_DOWN: sel = (sel + 1) % M_COUNT; break;
        case K_LEFT: case K_RIGHT: {
            int d = k == K_LEFT ? -1 : 1;
            if (sel == M_SUIT)
                suit_sel = (suit_sel + 7 + d) % 7;
            else if (sel == M_WORLD) {
                world_sel = (world_sel + 8 + d) % 8;
                level_sel = 0;
                draw_row(ITEM_ROW(M_LEVEL));
            } else if (sel == M_LEVEL)
                level_sel = (level_sel + places_in(world_sel) + d) % places_in(world_sel);
            break;
        }
        case K_ENTER: done = menu_do(); break;
        case K_ESC: done = 1; break;
        case K_SHOT: dos_save_shot(); break;
        default: continue;
        }
        if (!done) {
            draw_row(ITEM_ROW(sel));
            if (sel != was) {
                draw_row(ITEM_ROW(was));
                draw_row(HINT_ROW);
            }
        }
    }
    /* back to the game: once the keys that close the menu are up (Esc
       would quit, Enter press Start); the page drawn over is drawn again */
    while (!keys && (kb_down[0x01] || kb_down[0x1C] || kb_down[0x2E]))
        ;
    for (i = 0; i < 128; i++)
        kb_hit[i] = 0;
#ifdef SMB3_CGA
    (void) page;
    cga_forget(BOX_Y, BOX_Y + BOX_H);
#else
    mx_forget(page);
#endif
}
