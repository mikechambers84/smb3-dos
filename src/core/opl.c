/* NES sound on an OPL2 (AdLib), from the APU's state each frame (apu.c):
   no samples are made, the OPL2 plays the notes.

   Channels: 0 pulse 1, 1 pulse 2 (a patch for each duty), 2 the triangle
   (a soft, nearly sine patch); rhythm mode for the noise and the DMC: the
   noise as the hi-hat (fast noise), the snare (slow noise) or the cymbal
   (the short, metallic mode), the DMC's drum samples as the bass drum or
   the tom; the DMC's noise bursts on channel 3 (an FM noise patch). The
   melodic patches are gates (instant attack, full sustain, fast release):
   the APU's volume, envelopes included, sets the carrier's level each
   frame, so the OPL2's own envelopes do not shape the notes.

   Pitch: the OPL2 plays f = fnum * 49716 / 2^(20 - block) Hz; a pulse
   channel f = 1789773 / (16 (t + 1)), so fnum = (2359296 >> block) / (t + 1)
   (the triangle an octave lower: 1179648). Loudness: the APU's levels are
   linear, the OPL2's 0.75 dB steps: level v is 20 log10(15 / v) / 0.75
   steps down. Only registers that change are written. */
#include "apu.h"
#include "opl.h"

static void (*out)(uint8_t reg, uint8_t val);
static uint8_t shadow[256];
uint8_t opl_mute;

static void wr(uint8_t reg, uint8_t val)
{
    if (shadow[reg] != val) {
        shadow[reg] = val;
        out(reg, val);
    }
}

/* Operator register offsets of the melodic channels' modulator and carrier */
static const uint8_t op_mod[9] = {0x00, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x10, 0x11, 0x12};
static const uint8_t op_car[9] = {0x03, 0x04, 0x05, 0x0B, 0x0C, 0x0D, 0x13, 0x14, 0x15};
/* Rhythm mode's operators: hi-hat (channel 7's modulator), snare (7's
   carrier), tom (8's modulator), cymbal (8's carrier); bass drum: both of
   channel 6's */
#define OP_HH 0x11
#define OP_SD 0x14
#define OP_TT 0x12
#define OP_CY 0x15
/* their key bits in register $BD (with bit 5, rhythm mode on) */
#define K_BD 0x10
#define K_SD 0x08
#define K_TT 0x04
#define K_CY 0x02
#define K_HH 0x01

/* An operator: $20 (tremolo, vibrato, sustain, KSR, multiple), $40 (key
   scale level, total level), $60 (attack, decay), $80 (sustain level,
   release), $E0 (waveform) */
struct op { uint8_t r20, r40, r60, r80, rE0; };
struct patch { struct op mod, car; uint8_t rC0; };

/* The patches, found by a search (docs/SOUND.md): the spectrum of a steady
   note on an OPL2 (Nuked-OPL3) against the NES waveform's, harmonics 2-12 in dB
   from the fundamental (weighted 1 / n), nothing between the harmonics.
   12.5%: harmonics 2-6 within 0.7 dB; 25% (and 75%): 2 and 3 within 0.7;
   50%: 1-11 within 1.5 dB (the modulator at twice the frequency: odd
   harmonics only); the triangle: within 2 dB. */
static const struct patch pulse_patch[4] = {
    /* 12.5% */ {{0x21, 0x0E, 0xF0, 0x0F, 0x01}, {0x21, 0x00, 0xF0, 0x0F, 0x01}, 0x0C},
    /* 25%   */ {{0x20, 0x14, 0xF0, 0x0F, 0x02}, {0x21, 0x00, 0xF0, 0x0F, 0x03}, 0x0E},
    /* 50%   */ {{0x22, 0x19, 0xF0, 0x0F, 0x00}, {0x21, 0x00, 0xF0, 0x0F, 0x00}, 0x0E},
    /* 75%   */ {{0x20, 0x14, 0xF0, 0x0F, 0x02}, {0x21, 0x00, 0xF0, 0x0F, 0x03}, 0x0E},
};
static const struct patch tri_patch = {{0x22, 0x2C, 0xF0, 0x0F, 0x01}, {0x21, 0x00, 0xF0, 0x0F, 0x00}, 0x0C};
/* rhythm operators: sustained gates too, levels set each frame */
static const struct op hh_op = {0x21, 0x00, 0xF0, 0x0F, 0x00};
static const struct op sd_op = {0x21, 0x00, 0xF0, 0x0F, 0x00};
static const struct op cy_op = {0x21, 0x00, 0xF0, 0x0F, 0x00};
/* the drums for the DMC's samples: an attack, a decay to a sustain level
   (set for each sample, dmc_drums), held until the sample ends, then an
   instant release, so they last as long as the samples (the bass drum's
   modulator fades further, for the thump) */
static const struct op tt_op = {0x21, 0x00, 0xF6, 0x4F, 0x00};
static const struct patch bd_patch = {{0x20, 0x16, 0xF8, 0xAF, 0x00}, {0x20, 0x00, 0xF6, 0x4F, 0x00}, 0x08};
/* the DMC's noise bursts (samples riding on the DAC's floor: a snare, a
   shaker): channel 3, a modulator with full feedback modulating the
   carrier. Full feedback turns the modulator chaotic, its output noise,
   but only while its phase step (fnum << block) is within about 250-450;
   outside it locks into a tone. So the noise drums all play at fnum 340,
   block 0, the middle (t = 6938). Its half-octave band spectrum matches
   the NES's noise samples within 1.3-3.7 dB (found by a search over the
   modulator's multiple and level, the feedback, the carrier's multiple and
   the frequency, on Nuked-OPL3; the carrier's envelope is set for each
   sample) */
#define NOISE_CH 3
static const struct patch noise_patch = {{0x20, 0x18, 0xF0, 0x0F, 0x00}, {0x24, 0x00, 0xF0, 0x0F, 0x00}, 0x0E};

/* Levels (0.75 dB steps below full) so that each part is as loud against
   the others as on the NES, measured (docs/SOUND.md: AC RMS of steady
   notes against Nes_Snd_Emu's): all 9 dB below the NES's levels but the
   12.5% pulse, which cannot be made louder than full (1.5 dB short). */
static const uint8_t pulse_level[4] = {0, 4, 9, 4};
#define TRI_LEVEL 15
/* noise: by mode and period (the NES's fastest noise is quieter) */
static const uint8_t noise_level[2][16] = {
    {35, 31, 26, 22, 20, 21, 19, 19, 21, 21, 21, 21, 21, 21, 21, 21},
    {35, 31, 26, 21, 16, 17, 15, 15, 15, 16, 15, 15, 15, 16, 16, 17},
};
/* The DMC's drum samples, by the game's 16 settings (the tables at $E30A,
   $E31A, $E32A), see docs/SOUND.md: the bass drum for the kick, the
   noise drum for the noise bursts, the tom for the rest; the pitch is the
   sample's (its strongest spectral peak, or the fundamental below it; the
   bass drum's strongest component is its channel's frequency, its
   operators at half that); the attack (no slower than the samples' own
   rise, about 4 ms), decay, sustain level and level fit the NES's loudness
   frame by frame (9 dB below it, as above). t: the pitch as a pulse period
   would give it (1789773 / (16 (t + 1)) Hz); r60, r80: the carrier's
   attack and decay, sustain level and release. The tom's pitches were
   2-3 octaves too high before (a crude brightness measure, which the
   DMC's 1-bit steps inflate, chose them). */
#define K_NOISE 0x80                            /* (not a rhythm key: channel 3) */
struct dmc_drum { uint8_t addr, len, rate, key; uint16_t t; uint8_t level, r60, r80; };
static const struct dmc_drum dmc_drums[16] = {
    {0x80, 0x08, 15, K_BD,    1176,  5, 0xAD, 0x0F},     /*  0: the kick, 95 Hz */
    {0x82, 0x1C, 15, K_TT,     657,  7, 0xA8, 0x9F},     /*  1: 170 Hz (World 1's map) */
    {0x6E, 0x08, 15, K_NOISE, 6938,  8, 0xD8, 0x3F},     /*  2: noise */
    {0x82, 0x40, 15, K_TT,    1720, 12, 0xA8, 0x3F},     /*  3: 65 Hz (not in the game's music) */
    {0xA6, 0x10, 15, K_TT,     115, 23, 0xA7, 0x4F},     /*  4: 965 Hz */
    {0xCA, 0x20, 15, K_TT,     148, 17, 0xB7, 0x4F},     /*  5: 750 Hz */
    {0xCA, 0x14, 14, K_TT,     197, 15, 0xA7, 0x4F},     /*  6: 565 Hz */
    {0xAA, 0x38, 15, K_TT,     604, 16, 0xA6, 0x6F},     /*  7: 185 Hz (the end of the death music) */
    {0xAA, 0x38, 14, K_TT,     798, 20, 0xE5, 0x5F},     /*  8: 140 Hz (its last) */
    {0x60, 0x34, 15, K_NOISE, 6938, 10, 0xE7, 0x4F},     /*  9: noise */
    {0x60, 0x34, 14, K_NOISE, 6938, 14, 0xF6, 0x3F},     /* 10: noise */
    {0xCA, 0x10, 13, K_TT,     230, 14, 0xA7, 0x4F},     /* 11: 485 Hz */
    {0x70, 0x1C, 15, K_NOISE, 6938, 11, 0xB8, 0x4F},     /* 12: noise */
    {0xB8, 0x48, 15, K_TT,     677, 19, 0xF5, 0x5F},     /* 13: 165 Hz (fortresses) */
    {0xB8, 0x48, 14, K_TT,     894, 18, 0xF5, 0x4F},     /* 14: 125 Hz */
    {0xB8, 0x48, 13, K_TT,    1064, 21, 0xE4, 0x4F},     /* 15: 105 Hz */
};

/* the APU volume's attenuation: 20 log10(15 / v) / 0.75 */
static const uint8_t vol_atten[16] = {63, 31, 23, 19, 15, 13, 11, 9, 7, 6, 5, 4, 3, 2, 1, 0};

/* The pulse patch loaded, and the duty of the frame before. SMB3 starts
   many notes with one frame at 12.5% and then 25% (a pluck): changing the
   patch for that one frame made each note start with a blip of another
   instrument, so a new duty takes effect once it has lasted two frames
   (12.5% never lasts longer in the game's music) */
static uint8_t pulse_duty[2], last_duty[2];
static uint8_t rhythm;                          /* $BD's key bits */
static uint8_t noise_inst;                      /* the rhythm key bit the noise sounds on (0: none) */
static uint8_t noise_notes, dmc_starts, dmc_key;

static void set_op(uint8_t o, const struct op *p)
{
    wr((uint8_t) (0x20 + o), p->r20);
    wr((uint8_t) (0x40 + o), p->r40);
    wr((uint8_t) (0x60 + o), p->r60);
    wr((uint8_t) (0x80 + o), p->r80);
    wr((uint8_t) (0xE0 + o), p->rE0);
}

static void set_patch(int ch, const struct patch *p)
{
    set_op(op_mod[ch], &p->mod);
    set_op(op_car[ch], &p->car);
    wr((uint8_t) (0xC0 + ch), p->rC0);
}

/* The carrier's level: the patch's key scale level bits, base + volume */
static void set_level(uint8_t o, uint8_t r40, int base, uint8_t vol)
{
    int tl = (r40 & 0x3F) + base + vol_atten[vol & 15];
    wr((uint8_t) (0x40 + o), (uint8_t) ((r40 & 0xC0) | (tl > 63 ? 63 : tl)));
}

/* Channel ch's frequency for an APU period: k / (period + 1), in blocks */
static void set_freq(int ch, unsigned long k, uint16_t timer, int key)
{
    unsigned long f = k / ((unsigned long) timer + 1);
    unsigned block = 0;
    while (f > 1023 && block < 7) {
        f >>= 1;
        block++;
    }
    if (f > 1023)
        f = 1023;
    wr((uint8_t) (0xA0 + ch), (uint8_t) f);
    wr((uint8_t) (0xB0 + ch), (uint8_t) ((key ? 0x20 : 0) | (block << 2) | (unsigned) (f >> 8)));
}

static void key_off(int ch)
{
    wr((uint8_t) (0xB0 + ch), (uint8_t) (shadow[0xB0 + ch] & ~0x20));
}

void opl_init(void (*write)(uint8_t reg, uint8_t val))
{
    unsigned r;
    out = write;
    for (r = 0; r < 256; r++)
        shadow[r] = 0xFF;               /* (so that everything is written once) */
    for (r = 0xB0; r <= 0xB8; r++)
        wr((uint8_t) r, 0);             /* keys off */
    wr(0x01, 0x20);                     /* waveform select on */
    wr(0x08, 0x00);
    for (r = 0x20; r <= 0xF5; r++)
        if ((r & 0x1F) < 0x16 && (r & 7) < 6 && r != 0xBD && (r < 0xA0 || r >= 0xE0))
            wr((uint8_t) r, (uint8_t) ((r & 0xE0) == 0x40 ? 0x3F : 0x00));   /* operators: silent */
    for (r = 0xA0; r <= 0xA8; r++)
        wr((uint8_t) r, 0);
    for (r = 0xC0; r <= 0xC8; r++)
        wr((uint8_t) r, 0);
    set_patch(0, &pulse_patch[1]);      /* (25%, the game's usual duty) */
    set_patch(1, &pulse_patch[1]);
    set_patch(2, &tri_patch);
    set_patch(6, &bd_patch);
    set_patch(NOISE_CH, &noise_patch);
    set_op(OP_HH, &hh_op);
    set_op(OP_SD, &sd_op);
    set_op(OP_TT, &tt_op);
    set_op(OP_CY, &cy_op);
    set_level(OP_HH, hh_op.r40, 0, 0);
    set_level(OP_SD, sd_op.r40, 0, 0);
    set_level(OP_CY, cy_op.r40, 0, 0);
    rhythm = 0;
    wr(0xBD, 0x20);                     /* rhythm mode, nothing keyed */
    pulse_duty[0] = pulse_duty[1] = 1;
    last_duty[0] = last_duty[1] = 1;
    noise_inst = 0;
    noise_notes = apu_ch[APU_NOISE].notes;
    dmc_starts = apu_dmc_starts;
    dmc_key = 0;
}

/* The DMC's drum off (instant release) */
static void drum_off(uint8_t key)
{
    if (key == K_NOISE)
        key_off(NOISE_CH);
    else {
        rhythm &= (uint8_t) ~key;
        wr(0xBD, (uint8_t) (0x20 | rhythm));
    }
}

void opl_silence(void)
{
    int ch;
    for (ch = 0; ch < 9; ch++)
        key_off(ch);
    rhythm = 0;
    wr(0xBD, 0x20);
    noise_inst = 0;
    dmc_key = 0;
}

/* Key a rhythm instrument on again (its bit cleared, then set) */
static void rhythm_hit(uint8_t bit)
{
    wr(0xBD, (uint8_t) (0x20 | (rhythm & ~bit)));
    rhythm |= bit;
    wr(0xBD, (uint8_t) (0x20 | rhythm));
}

void opl_frame(void)
{
    int i;
    for (i = 0; i < 2; i++) {                   /* pulse channels */
        const struct apu_ch *c = &apu_ch[i];
        if (!c->vol || (opl_mute & (1 << i))) {
            key_off(i);
            continue;
        }
        if (pulse_duty[i] != c->duty && last_duty[i] == c->duty) {
            set_patch(i, &pulse_patch[c->duty]);
            pulse_duty[i] = c->duty;
        }
        last_duty[i] = c->duty;
        set_level(op_car[i], pulse_patch[pulse_duty[i]].car.r40, pulse_level[pulse_duty[i]], c->vol);
        set_freq(i, 2359296ul, c->timer, 1);
    }
    {                                           /* the triangle */
        const struct apu_ch *c = &apu_ch[APU_TRI];
        if (!c->vol || (opl_mute & 4))
            key_off(2);
        else {
            set_level(op_car[2], tri_patch.car.r40, TRI_LEVEL, c->vol);
            set_freq(2, 1179648ul, c->timer, 1);
        }
    }
    {                                           /* the noise, on a rhythm instrument */
        const struct apu_ch *c = &apu_ch[APU_NOISE];
        uint8_t inst = !c->vol || (opl_mute & 8) ? 0 : c->duty ? K_CY : c->timer < 8 ? K_HH : K_SD;
        if (inst != noise_inst && noise_inst) {
            rhythm &= (uint8_t) ~noise_inst;
            wr(0xBD, (uint8_t) (0x20 | rhythm));
        }
        if (inst) {
            /* the noise's colour from channel 7 (hi-hat, snare) or 8
               (cymbal): its LFSR rate / 8, as a pulse period would give it
               (1789773 / (16 (t + 1)) = 1789773 / (8 period)) */
            set_freq(inst == K_CY ? 8 : 7, 2359296ul, (uint16_t) (apu_noise_period[c->timer] / 2 - 1), 0);
            set_level(inst == K_HH ? OP_HH : inst == K_SD ? OP_SD : OP_CY, 0, noise_level[c->duty][c->timer], c->vol);
            if (inst != noise_inst || c->notes != noise_notes)
                rhythm_hit(inst);
        }
        noise_inst = inst;
        noise_notes = c->notes;
    }
    if (apu_dmc_starts != dmc_starts && !(opl_mute & 16)) {     /* a DMC sample: a drum */
        const struct dmc_drum *d = &dmc_drums[0];
        for (i = 0; i < 16; i++)
            if (dmc_drums[i].addr == apu_dmc_addr && dmc_drums[i].len == apu_dmc_len &&
                dmc_drums[i].rate == apu_dmc_rate) {
                d = &dmc_drums[i];
                break;
            }
        dmc_starts = apu_dmc_starts;
        if (dmc_key && dmc_key != d->key)
            drum_off(dmc_key);
        dmc_key = d->key;
        if (d->key == K_BD) {
            wr((uint8_t) (0x60 + op_car[6]), d->r60);
            wr((uint8_t) (0x80 + op_car[6]), d->r80);
            set_freq(6, 2359296ul, d->t, 0);
            set_level(op_car[6], bd_patch.car.r40, d->level, 15);
            rhythm_hit(K_BD);
        } else if (d->key == K_TT) {
            wr(0x60 + OP_TT, d->r60);
            wr(0x80 + OP_TT, d->r80);
            set_freq(8, 2359296ul, d->t, 0);
            set_level(OP_TT, tt_op.r40, d->level, 15);
            rhythm_hit(K_TT);
        } else {
            wr((uint8_t) (0x60 + op_car[NOISE_CH]), d->r60);
            wr((uint8_t) (0x80 + op_car[NOISE_CH]), d->r80);
            set_level(op_car[NOISE_CH], noise_patch.car.r40, d->level, 15);
            key_off(NOISE_CH);                  /* (keyed again: the envelope restarts) */
            set_freq(NOISE_CH, 2359296ul, d->t, 1);
        }
    } else if (!apu_dmc_frames && dmc_key) {
        drum_off(dmc_key);
        dmc_key = 0;
    }
}
