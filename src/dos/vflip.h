/* Retrace-timed page flips and the frame clock (vflip.c) */
#ifndef VFLIP_H
#define VFLIP_H

/* Measure the frame, take over the timer interrupt (in step with the
   retrace) and the PIT; vf_stop gives them back */
void vf_start(void);
void vf_stop(void);

/* PIT clocks since vf_start (1,193,182 a second) */
unsigned long vf_read(void);
extern unsigned long vf_frame_clocks;       /* PIT clocks a frame */

/* Show the page at 'start' with pel panning 'pan' at the retrace nearest
   'due' (a vf_read time), or the next one if that has passed; also the
   split line (or -1: unchanged) and the palette (99 bytes, or 0) */
void vf_queue(unsigned start, unsigned pan, int split_line, const unsigned char *dac, unsigned long due);
void vf_wait(void);                         /* until a frame queued is shown */

extern volatile unsigned long vf_flips, vf_missed;  /* frames shown; retraces the interrupt came too late for */
extern volatile unsigned long vf_late;      /* frames shown half a frame or more after their time */
extern volatile unsigned long vf_isr;       /* PIT clocks spent in the timer interrupt's handler */

#endif
