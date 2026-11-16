/*
 * WSPR type-1 messages: encoder and tone generator, written from the published
 * protocol description (K1JT, "WSPR 2.0 User's Guide" / the WSPR source's
 * documentation of the bit layout):
 *   callsign -> 28 bits, locator + power -> 22 bits, 50 bits in all;
 *   convolutional code K=32, r=1/2 (polynomials 0xf2d05351, 0xe4613c47) over
 *   the 50 bits and 31 zero tail bits -> 162 bits;
 *   interleaving by bit-reversed 8-bit index;
 *   channel symbol = sync bit + 2 * data bit, sent as 4-FSK, 12000/8192 baud,
 *   tone spacing 12000/8192 Hz (110.6 s in all).
 * Checked by decoding the generated audio with wsprd (c/test/wspr_check.sh).
 * The generator runs on a CPU without FPU: per sample only integer work.
 */
#define _GNU_SOURCE
#include "wspr.h"
#include <ctype.h>
#include <math.h>
#include <string.h>

/* The fixed sync vector (one bit per symbol). */
static const uint8_t SYNC[WSPR_SYMBOLS] = {
    1,1,0,0,0,0,0,0,1,0,0,0,1,1,1,0,0,0,1,0, 0,1,0,1,1,1,1,0,0,0,0,0,0,0,1,0,0,1,0,1,
    0,0,0,0,0,0,1,0,1,1,0,0,1,1,0,1,0,0,0,1, 1,0,1,0,0,0,0,1,1,0,1,0,1,0,1,0,1,0,0,1,
    0,0,1,0,1,1,0,0,0,1,1,0,1,0,1,0,0,0,1,0, 0,0,0,0,1,0,0,1,0,0,1,1,1,0,1,1,0,0,1,1,
    0,1,0,0,0,1,1,1,0,0,0,0,0,1,0,1,0,0,1,1, 0,0,0,0,0,0,0,1,1,0,1,0,1,1,0,0,0,1,1,0,
    0,0,
};

/* 0-9 -> 0..9, A-Z -> 10..35, space -> 36; -1 otherwise */
static int cval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    if (c == ' ') return 36;
    return -1;
}

int wspr_dbm(double watts) {
    static const int ok[] = { 0, 3, 7, 10, 13, 17, 20, 23, 27, 30, 33, 37, 40, 43, 47, 50, 53, 57, 60 };
    double d = watts > 0 ? 10 * log10(watts * 1000) : 0;
    int best = 0;
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (fabs(ok[i] - d) < fabs(best - d)) best = ok[i];
    return best;
}

static int parity32(uint32_t x) {
    x ^= x >> 16; x ^= x >> 8; x ^= x >> 4; x ^= x >> 2; x ^= x >> 1;
    return (int)(x & 1);
}

const char *wspr_encode(const char *call_in, const char *loc_in, int dbm, uint8_t sym[WSPR_SYMBOLS]) {
    char call[7] = "      ", loc[5];
    size_t n = strlen(call_in);
    if (n < 3 || n > 6) return "callsign must be 3 to 6 characters (no prefix or suffix)";
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)call_in[i])) return "callsign: letters and digits only (no prefix or suffix)";
    /* the third character must be the digit: "G4ABC" becomes " G4ABC" */
    size_t off = isdigit((unsigned char)call_in[2]) ? 0 : isdigit((unsigned char)call_in[1]) ? 1 : 9;
    if (off == 9 || n + off > 6) return "callsign needs a digit as its 2nd or 3rd character";
    for (size_t i = 0; i < n; i++) call[off + i] = (char)toupper((unsigned char)call_in[i]);
    for (int i = 0; i < 6; i++) {
        int v = cval(call[i]);
        if (v < 0) return "callsign has a character WSPR cannot carry";
        if (i == 2 && v > 9) return "callsign needs a digit as its 2nd or 3rd character";
        if (i > 2 && v < 10) return "callsign: only letters after the digit";
    }
    if (strlen(loc_in) < 4) return "locator must have at least 4 characters";
    for (int i = 0; i < 4; i++) loc[i] = (char)toupper((unsigned char)loc_in[i]);
    loc[4] = 0;
    if (loc[0] < 'A' || loc[0] > 'R' || loc[1] < 'A' || loc[1] > 'R' || !isdigit((unsigned char)loc[2]) || !isdigit((unsigned char)loc[3]))
        return "locator must look like FN42";
    if (dbm < 0 || dbm > 60) return "power must be 0..60 dBm";
    dbm = wspr_dbm(pow(10, dbm / 10.0) / 1000);   /* round to a value WSPR allows */

    /* callsign: 37*36*10*27*27*27 < 2^28 */
    uint32_t N = (uint32_t)cval(call[0]);
    N = N * 36 + (uint32_t)cval(call[1]);
    N = N * 10 + (uint32_t)cval(call[2]);
    for (int i = 3; i < 6; i++) N = N * 27 + (uint32_t)(cval(call[i]) - 10);
    /* locator and power: 22 bits */
    uint32_t M = (uint32_t)((179 - 10 * (loc[0] - 'A') - (loc[2] - '0')) * 180 + 10 * (loc[1] - 'A') + (loc[3] - '0'));
    M = M * 128 + (uint32_t)dbm + 64;

    /* 50 message bits, MSB first, then 31 zero tail bits */
    uint8_t bits[81] = { 0 };
    for (int i = 0; i < 28; i++) bits[i] = (N >> (27 - i)) & 1;
    for (int i = 0; i < 22; i++) bits[28 + i] = (M >> (21 - i)) & 1;

    uint8_t coded[WSPR_SYMBOLS];
    uint32_t reg = 0;
    for (int i = 0; i < 81; i++) {
        reg = reg << 1 | bits[i];
        coded[2 * i] = (uint8_t)parity32(reg & 0xf2d05351u);
        coded[2 * i + 1] = (uint8_t)parity32(reg & 0xe4613c47u);
    }

    /* interleave: bit k goes to the k-th bit-reversed index below 162 */
    uint8_t data[WSPR_SYMBOLS];
    int k = 0;
    for (int i = 0; i < 256 && k < WSPR_SYMBOLS; i++) {
        int j = 0;
        for (int b = 0; b < 8; b++) if (i & (1 << b)) j |= 1 << (7 - b);
        if (j < WSPR_SYMBOLS) data[j] = coded[k++];
    }
    for (int i = 0; i < WSPR_SYMBOLS; i++) sym[i] = (uint8_t)(SYNC[i] + 2 * data[i]);
    return NULL;
}

/* ---- tone generator ----------------------------------------------------- */
#define TABLE_BITS 12
static int16_t sine[1 << TABLE_BITS];
static int sine_ready;

void wspr_gen_init(struct wspr_gen *g, const uint8_t *sym, double rate, double audio_hz, double amp) {
    if (!sine_ready) {
        for (int i = 0; i < 1 << TABLE_BITS; i++) sine[i] = (int16_t)lrint(32767 * sin(2 * M_PI * i / (1 << TABLE_BITS)));
        sine_ready = 1;
    }
    memset(g, 0, sizeof *g);
    g->sym = sym; g->rate = rate; g->audio_hz = audio_hz;
    g->amp = (int16_t)lrint((amp < 0 ? 0 : amp > 1 ? 1 : amp) * 32767);
    g->total = (uint64_t)llround(WSPR_SYMBOLS * rate / WSPR_SPACING);
}

size_t wspr_gen_mono(struct wspr_gen *g, int16_t *out, size_t max) {
    size_t done = 0;
    uint64_t ramp = (uint64_t)(g->rate / 100);              /* 10 ms */
    while (done < max && g->n < g->total) {
        /* the symbol this sample belongs to and where that symbol ends */
        uint64_t s = (uint64_t)((double)g->n * WSPR_SPACING / g->rate);
        if (s >= WSPR_SYMBOLS) s = WSPR_SYMBOLS - 1;
        uint64_t end = (uint64_t)ceil((double)(s + 1) * g->rate / WSPR_SPACING);
        if (end > g->total || s == WSPR_SYMBOLS - 1) end = g->total;
        if (end <= g->n) end = g->n + 1;
        double hz = g->audio_hz + (g->sym[s] - 1.5) * WSPR_SPACING;
        uint32_t inc = (uint32_t)llround(hz / g->rate * 4294967296.0);
        for (; g->n < end && done < max; g->n++, done++) {
            int32_t v = (int32_t)sine[g->phase >> (32 - TABLE_BITS)] * g->amp >> 15;
            uint64_t edge = g->n < g->total - g->n ? g->n : g->total - g->n;
            if (edge < ramp) {                                   /* raised cosine at both ends */
                int32_t r = (int32_t)(16384 - (sine[((edge * (1u << TABLE_BITS) / (2 * ramp)) + (1u << TABLE_BITS) / 4) & ((1u << TABLE_BITS) - 1)] >> 1));
                v = v * r >> 15;
            }
            out[done] = (int16_t)v;
            g->phase += inc;
        }
    }
    return done;
}
