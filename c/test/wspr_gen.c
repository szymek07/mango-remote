/* wspr-gen CALL LOC DBM OUT.wav [AUDIO_HZ] [RATE]: a 2-minute WAV (mono S16LE)
 * with one WSPR transmission starting 1 s in, plus faint noise, for checking
 * the encoder and generator with wsprd (which wants 12000 Hz). */
#include "../wspr.h"
#include <stdio.h>
#include <stdlib.h>

static void le32(FILE *f, unsigned v) { fputc(v & 255, f); fputc(v >> 8 & 255, f); fputc(v >> 16 & 255, f); fputc(v >> 24, f); }
static void le16(FILE *f, unsigned v) { fputc(v & 255, f); fputc(v >> 8 & 255, f); }

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: wspr-gen CALL LOC DBM OUT.wav [AUDIO_HZ] [RATE]\n"); return 2; }
    uint8_t sym[WSPR_SYMBOLS];
    const char *why = wspr_encode(argv[1], argv[2], atoi(argv[3]), sym);
    if (why) { fprintf(stderr, "wspr-gen: %s\n", why); return 1; }
    double hz = argc > 5 ? atof(argv[5]) : 1500, rate = argc > 6 ? atof(argv[6]) : 12000;
    for (int i = 0; i < WSPR_SYMBOLS; i++) putchar('0' + sym[i]);
    putchar('\n');
    unsigned total = (unsigned)(120 * rate), lead = (unsigned)rate;
    FILE *f = fopen(argv[4], "wb");
    if (!f) { perror(argv[4]); return 1; }
    fwrite("RIFF", 1, 4, f); le32(f, 36 + total * 2); fwrite("WAVEfmt ", 1, 8, f);
    le32(f, 16); le16(f, 1); le16(f, 1); le32(f, (unsigned)rate); le32(f, (unsigned)rate * 2); le16(f, 2); le16(f, 16);
    fwrite("data", 1, 4, f); le32(f, total * 2);
    struct wspr_gen g;
    wspr_gen_init(&g, sym, rate, hz, 0.3);
    srand(1);
    int16_t buf[4096];
    for (unsigned done = 0; done < total;) {
        size_t n = sizeof buf / sizeof buf[0];
        if (n > total - done) n = total - done;
        size_t got = 0;
        if (done >= lead) got = wspr_gen_mono(&g, buf, n);
        for (size_t i = got; i < n; i++) buf[i] = 0;
        for (size_t i = 0; i < n; i++) buf[i] = (int16_t)(buf[i] + (rand() % 601 - 300));   /* noise */
        fwrite(buf, 2, n, f);
        done += (unsigned)n;
    }
    fclose(f);
    return 0;
}
