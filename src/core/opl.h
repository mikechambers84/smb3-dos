/* NES sound on an OPL2 (AdLib): the APU's state each frame (apu.c) as OPL2
   register settings. See opl.c. */
#ifndef OPL_H
#define OPL_H

#include <stdint.h>

/* Start: rhythm mode, the patches, everything silent. write(reg, val) does
   the register write (the AdLib's ports, or a log on the PC). */
void opl_init(void (*write)(uint8_t reg, uint8_t val));

/* Once a frame, after apu_frame(): writes the registers that change */
void opl_frame(void);

/* Channels left out (for tests; nothing sets it): bit 0 pulse 1, 1 pulse 2,
   2 triangle, 3 noise, 4 DMC */
extern uint8_t opl_mute;

/* Silence everything (key off) */
void opl_silence(void);

#endif
