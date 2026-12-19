/* The AdLib's OPL2 (adlib.c) */
#ifndef ADLIB_H
#define ADLIB_H

#include <stdint.h>

int adlib_detect(void);                     /* 1 if an OPL2 (or OPL3) answers at 388h */
void adlib_write(uint8_t reg, uint8_t val);

#endif
