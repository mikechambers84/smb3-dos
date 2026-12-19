/* The APU's state as the game sets it, for sound output that is not sample
   synthesis (the AdLib driver): the registers the game writes, plus what
   the hardware does to pitch and loudness between writes (envelopes,
   length counters, sweeps, the triangle's linear counter), stepped at the
   frame sequencer's rate. See apu.c. */
#ifndef APU_H
#define APU_H

#include <stdint.h>

/* The game wrote v to $4000-$4017 (not $4014, $4016) */
void apu_write(uint16_t a, uint8_t v);

/* Once a frame, after the NMI (where the game's sound engine runs): fills
   in apu_ch and the DMC fields for this frame, then steps what the frame
   sequencer does in the rest of the frame */
void apu_frame(void);

struct apu_ch {
    uint16_t timer;     /* pulse, triangle: the 11-bit period; noise: the period index 0-15 */
    uint8_t vol;        /* 0-15 (triangle: 15 while it sounds); 0: silent */
    uint8_t duty;       /* pulse: duty 0-3 (12.5, 25, 50, 75%); noise: mode (1: short, metallic) */
    uint8_t notes;      /* counts note starts (writes to the channel's fourth register) */
};
enum { APU_P1, APU_P2, APU_TRI, APU_NOISE };
extern struct apu_ch apu_ch[4];

/* The DMC: apu_dmc_starts counts samples started; the sample's address
   register ($4012), rate index (0-15) and length register ($4013), and
   the frames it plays (0: not playing) */
extern uint8_t apu_dmc_starts, apu_dmc_addr, apu_dmc_rate, apu_dmc_len;
extern unsigned apu_dmc_frames;

/* If set, gets each write (register $00-$17, value) and (0xFF, 0) at the
   end of each frame's writes (the PC tools: smb3pc SMB3_APULOG) */
extern void (*apu_log)(uint8_t reg, uint8_t val);

/* NES pitch: pulse f = APU_CPU / (16 (timer + 1)), triangle f = APU_CPU /
   (32 (timer + 1)); noise: the LFSR steps APU_CPU / apu_noise_period[i]
   times a second */
#define APU_CPU 1789773ul
extern const uint16_t apu_noise_period[16];

#endif
