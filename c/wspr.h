/* WSPR type-1 message encoder and tone generator (see wspr.c). */
#ifndef WSPR_H
#define WSPR_H
#include <stddef.h>
#include <stdint.h>

#define WSPR_SYMBOLS 162
#define WSPR_SPACING (12000.0 / 8192.0)          /* tone spacing and symbol rate, Hz / baud */
#define WSPR_SECONDS (WSPR_SYMBOLS / WSPR_SPACING) /* 110.6 s */

/* Encodes "CALL LOC4 dBm" into 162 channel symbols (0..3). The callsign is a
 * plain one (no prefix or suffix, up to 6 characters, a digit as its 2nd or
 * 3rd character), the locator 4 characters (AA00..RR99), dBm 0..60 and is
 * rounded to the nearest value WSPR allows (ending in 0, 3 or 7).
 * Returns NULL, or why not. */
const char *wspr_encode(const char *call, const char *loc, int dbm, uint8_t sym[WSPR_SYMBOLS]);

/* Nearest dBm value WSPR can carry for a power in watts. */
int wspr_dbm(double watts);

/* Phase-continuous 4-FSK audio: the symbols at `audio_hz` (+ 1.46 Hz per symbol
 * step), with 10 ms raised-cosine ramps at both ends. */
struct wspr_gen {
    const uint8_t *sym;
    double rate, audio_hz;
    int16_t amp;
    uint64_t n, total;                  /* samples done / in the whole transmission */
    uint32_t phase;
};
void wspr_gen_init(struct wspr_gen *g, const uint8_t *sym, double rate, double audio_hz, double amp);
/* Writes up to `max` mono samples, returns how many (0 = transmission over). */
size_t wspr_gen_mono(struct wspr_gen *g, int16_t *out, size_t max);

#endif
