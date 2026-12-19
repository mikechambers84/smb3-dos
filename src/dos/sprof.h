/* -R: a sampling profile of the DOS games (sprof.c). */
#ifndef SPROF_H
#define SPROF_H

/* At start, before the overlay area grows: the memory for the counts
   (0 if there is none). */
int sprof_alloc(void);

/* Counting from now (the frame number kept for the report) until
   sprof_stop, which writes SAMPLES.BIN (vf_isr: the timer interrupt's
   PIT clocks meanwhile, vflip.c). */
void sprof_start(unsigned long frame);
void sprof_stop(unsigned long frame, unsigned long isr_clocks);

#endif
