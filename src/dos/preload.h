/* Loading a scene's code and graphics when it starts (preload.c). */
#ifndef PRELOAD_H
#define PRELOAD_H

/* At start, before the game runs: the overlay area's paragraphs added to
   the area linked (dosmain.c's grow_overlay_area). */
void preload_init(unsigned added_paras);

/* A scene starts: Level_Tileset has become tileset. */
void preload_scene(unsigned tileset);

extern unsigned long preload_scenes;    /* scenes preloaded */
extern unsigned long preload_sections;  /* overlay sections loaded by it */
extern unsigned long preload_chr_loads; /* CHR banks loaded by it */
extern unsigned preload_banks;          /* overlay banks found (each with its preload entry) */
extern unsigned preload_area;           /* the overlay area, in paragraphs */

#endif
