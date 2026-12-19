/* The APU's state as the game sets it (see apu.h): register state and the
   frame sequencer's units, as the NESdev wiki describes the 2A03, at the
   frame sequencer's granularity. No waveforms are made here.

   SMB3's sound engine writes $FF to $4017 at the start of each NMI: 5-step
   mode, which clocks the quarter-frame units (envelopes, the linear
   counter) and the half-frame units (length counters, sweeps) at once and
   restarts the sequence. Restarted every frame (14,890 APU cycles), the
   5-step sequence clocks quarter frames at 3,728, 7,456 and 11,185 cycles
   and a half frame at 7,456 before the next restart: 4 quarter and 2 half
   frames a frame, one of each at the write (in order with the game's other
   writes) and the rest after the sound engine is done (apu_frame). Without
   a $4017 write in a frame, apu_frame does all 4 and 2 (the 4-step
   sequence's count). */
#include "apu.h"

struct apu_ch apu_ch[4];
uint8_t apu_dmc_starts, apu_dmc_addr, apu_dmc_rate, apu_dmc_len;
unsigned apu_dmc_frames;
void (*apu_log)(uint8_t reg, uint8_t val);

const uint16_t apu_noise_period[16] = {4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068};

static const uint8_t length_table[32] = {10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
                                         12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
/* DMC: CPU cycles a sample bit (NTSC) */
static const uint16_t dmc_rate[16] = {428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54};

struct env { uint8_t start, divider, decay; };
struct sweep { uint8_t divider, reload; };

static uint8_t reg[0x18];               /* the last value written to each register */
static uint8_t enabled;                 /* $4015 bits 0-3 */
static uint8_t len[4];                  /* length counters */
static struct env env[3];               /* pulse 1, pulse 2, noise */
static struct sweep sweep[2];
static uint16_t timer[2];               /* pulse periods (the sweep changes them) */
static uint8_t linear, linear_reload;   /* the triangle's linear counter */
static uint8_t seq_written;             /* $4017 written this frame */

static void quarter_frame(void)
{
    int i;
    for (i = 0; i < 3; i++) {
        struct env *e = &env[i];
        uint8_t r = reg[i == 2 ? 0x0C : i * 4];
        if (e->start) {
            e->start = 0;
            e->decay = 15;
            e->divider = r & 15;
        } else if (e->divider == 0) {
            e->divider = r & 15;
            if (e->decay)
                e->decay--;
            else if (r & 0x20)              /* loop */
                e->decay = 15;
        } else
            e->divider--;
    }
    if (linear_reload)
        linear = reg[0x08] & 0x7F;
    else if (linear)
        linear--;
    if (!(reg[0x08] & 0x80))
        linear_reload = 0;
}

/* The sweep's target period of pulse channel i */
static uint16_t sweep_target(int i)
{
    uint8_t r = reg[i * 4 + 1];
    uint16_t change = timer[i] >> (r & 7);
    if (r & 0x08)                           /* negate: pulse 1 one's complement, pulse 2 two's */
        return (uint16_t) (timer[i] - change - (i == 0 ? 1 : 0));
    return (uint16_t) (timer[i] + change);
}

/* Whether the sweep unit mutes pulse channel i (as it does even when not
   enabled) */
static int sweep_mutes(int i)
{
    return timer[i] < 8 || (!(reg[i * 4 + 1] & 0x08) && sweep_target(i) > 0x7FF);
}

static void half_frame(void)
{
    static const uint8_t halt_bit[4] = {0x20, 0x20, 0x80, 0x20};
    static const uint8_t ctl[4] = {0x00, 0x04, 0x08, 0x0C};
    int i;
    for (i = 0; i < 4; i++)
        if (len[i] && !(reg[ctl[i]] & halt_bit[i]))
            len[i]--;
    for (i = 0; i < 2; i++) {
        struct sweep *s = &sweep[i];
        uint8_t r = reg[i * 4 + 1];
        if (s->divider == 0 && (r & 0x80) && (r & 7) && !sweep_mutes(i)) {
            uint16_t t = sweep_target(i);
            timer[i] = t;
        }
        if (s->divider == 0 || s->reload) {
            s->divider = (r >> 4) & 7;
            s->reload = 0;
        } else
            s->divider--;
    }
}

void apu_write(uint16_t a, uint8_t v)
{
    unsigned r = a & 0x1F;
    if (r >= 0x18)
        return;
    if (apu_log)
        apu_log((uint8_t) r, v);
    reg[r] = v;
    switch (r) {
    case 0x01: case 0x05:                       /* sweep */
        sweep[r >> 2].reload = 1;
        break;
    case 0x02: case 0x06:                       /* pulse period, low */
        timer[r >> 2] = (uint16_t) ((timer[r >> 2] & 0x700) | v);
        break;
    case 0x03: case 0x07:                       /* pulse period, high; a new note */
        timer[r >> 2] = (uint16_t) ((timer[r >> 2] & 0xFF) | ((v & 7) << 8));
        if (enabled & (1 << (r >> 2)))
            len[r >> 2] = length_table[v >> 3];
        env[r >> 2].start = 1;
        apu_ch[r >> 2].notes++;
        break;
    case 0x0B:                                  /* triangle period, high; a new note */
        if (enabled & 4)
            len[2] = length_table[v >> 3];
        linear_reload = 1;
        apu_ch[APU_TRI].notes++;
        break;
    case 0x0F:                                  /* noise: a new note */
        if (enabled & 8)
            len[3] = length_table[v >> 3];
        env[2].start = 1;
        apu_ch[APU_NOISE].notes++;
        break;
    case 0x15: {                                /* channel enables */
        int i;
        enabled = v & 15;
        for (i = 0; i < 4; i++)
            if (!(v & (1 << i)))
                len[i] = 0;
        if (!(v & 0x10))
            apu_dmc_frames = 0;
        else if (!apu_dmc_frames) {
            /* a sample starts: (length * 16 + 1) bytes of 8 bits at the rate */
            unsigned long cycles = ((unsigned long) reg[0x13] * 16 + 1) * 8 * dmc_rate[reg[0x10] & 15];
            apu_dmc_addr = reg[0x12];
            apu_dmc_len = reg[0x13];
            apu_dmc_rate = reg[0x10] & 15;
            /* the frames it plays, rounded (apu_frame counts down from the
               frame it starts in: one more) */
            apu_dmc_frames = (unsigned) ((cycles + 29781 / 2) / 29781) + 1;
            apu_dmc_starts++;
        }
        break;
    }
    case 0x17:                                  /* frame counter: 5-step mode clocks at once */
        if (v & 0x80) {
            quarter_frame();
            half_frame();
        }
        seq_written = 1;
        break;
    }
}

void apu_frame(void)
{
    int i;
    if (apu_log)
        apu_log(0xFF, 0);
    for (i = 0; i < 2; i++) {
        struct apu_ch *c = &apu_ch[i];
        uint8_t r = reg[i * 4];
        c->timer = timer[i];
        c->duty = (uint8_t) (r >> 6);
        c->vol = (uint8_t) (!len[i] || sweep_mutes(i) ? 0 : (r & 0x10) ? r & 15 : env[i].decay);
    }
    apu_ch[APU_TRI].timer = (uint16_t) (reg[0x0A] | ((reg[0x0B] & 7) << 8));
    apu_ch[APU_TRI].vol = (uint8_t) (len[2] && linear && apu_ch[APU_TRI].timer >= 2 ? 15 : 0);
    apu_ch[APU_NOISE].timer = reg[0x0E] & 15;
    apu_ch[APU_NOISE].duty = (uint8_t) (reg[0x0E] >> 7);
    apu_ch[APU_NOISE].vol = (uint8_t) (!len[3] ? 0 : (reg[0x0C] & 0x10) ? reg[0x0C] & 15 : env[2].decay);
    /* the rest of the frame */
    if (seq_written) {
        quarter_frame();
        quarter_frame();
        quarter_frame();
        half_frame();
    } else {
        quarter_frame();
        half_frame();
        quarter_frame();
        quarter_frame();
        half_frame();
        quarter_frame();
    }
    seq_written = 0;
    if (apu_dmc_frames)
        apu_dmc_frames--;
}
