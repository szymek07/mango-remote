/* Band plan check against cases from the rules (AFuV Anlage 1, FCC Part 97).
 * Build and run: zig cc -O2 -o /tmp/plan_test c/test/plan_test.c c/wspr.c -lpthread -lm && /tmp/plan_test */
#define main real_main
#include "../mango-remote.c"
#undef main
static int fails;
static void t(const char *plan, long f, char md, int pc, int expect_ok) {
    opt.band_plan = plan; long lo, hi; occupied(md, f, &lo, &hi);
    const char *w = plan_problem(lo, hi, pc, md);
    if ((!w) != expect_ok) fails++;
    printf("%s %-5s %9ld MD%c %4d W -> %s%s\n", (!w) == expect_ok ? "ok  " : "FAIL", plan, f, md, pc, w ? "refused: " : "allowed", w ? w : "");
}
static void beacon(const char *plan, long f, int pc, int expect_ok) {
    opt.band_plan = plan;
    const char *w = plan_problem(f + 1400, f + 1600, pc, 'C');
    if ((!w) != expect_ok) fails++;
    printf("%s %-5s %9ld WSPR %4d W -> %s%s\n", (!w) == expect_ok ? "ok  " : "FAIL", plan, f, pc, w ? "refused: " : "allowed", w ? w : "");
}
int main(void) {
    t("us-g", 14074000, 'C', 100, 1);   /* FT8 */
    t("us-g", 14200000, '2', 100, 0);   /* phone below 14.225 General */
    t("us-g", 14250000, '2', 100, 1);
    t("us-e", 14160000, '2', 100, 1);   /* Extra phone 14.150+ */
    t("us-a", 14160000, '2', 100, 0);
    t("us-a", 14180000, '2', 100, 1);
    t("us-g", 3700000, '3', 100, 0);    /* General no privileges 3.6-3.8 */
    t("us-e", 3550000, '3', 100, 1);
    t("us-t", 7030000, '3', 100, 1);    /* Tech CW 40 m */
    t("us-t", 7030000, '3', 201, 0);    /* Tech 200 W */
    t("us-t", 7074000, 'C', 50, 0);     /* Tech no data on 40 m */
    t("us-t", 28400000, '2', 100, 1);   /* Tech 10 m SSB */
    t("us-t", 28100000, 'C', 100, 1);   /* Tech 10 m data */
    t("us-t", 28600000, '2', 100, 0);   /* Tech 10 m above 28.5 */
    t("us-t", 14074000, 'C', 5, 0);
    t("us-g", 10136000, 'C', 100, 1);   /* 30 m data, 200 W */
    t("us-g", 10136000, 'C', 201, 0);
    t("us-g", 10120000, '2', 100, 0);   /* no phone on 30 m */
    /* 60 m from 13 Feb. 2026: four channels at 100 W ERP, 5351.5-5366.5 kHz at 9.15 W ERP */
    t("us-g", 5330500, '2', 100, 1);    /* channel 5332: USB carrier 1.5 kHz below */
    t("us-g", 5330500, 'C', 100, 1);    /* data the same way */
    t("us-g", 5332000, '3', 100, 1);    /* CW on the centre */
    t("us-g", 5331000, '3', 100, 0);    /* CW off the centre */
    t("us-g", 5331000, '2', 100, 0);    /* USB 1 kHz too high */
    t("us-g", 5371500, '2', 100, 1);
    t("us-g", 5403500, '2', 100, 1);
    t("us-g", 5357000, '2', 100, 0);    /* old channel 3: now inside the 9.15 W segment */
    t("us-g", 5357000, '2', 9, 1);
    t("us-g", 5364700, 'C', 5, 0);      /* DATA-U assumed 3 kHz wide: crosses 5366.5 kHz */
    beacon("us-g", 5364700, 5, 1);      /* the WSPR beacon checks its own signal (dial + 1400..1600 Hz) */
    beacon("us-g", 5364700, 10, 0);     /* 9.15 W ERP */
    beacon("de-a", 5364700, 5, 1);
    t("us-g", 5366000, '2', 5, 0);      /* SSB above 5366.5 kHz */
    t("us-t", 5332000, '3', 50, 0);     /* Tech: no 60 m */
    t("us-g", 50050000, '2', 100, 0);   /* 6 m CW only below 50.1 */
    t("us-t", 50125000, '2', 100, 1);
    t("de-a", 14074000, 'C', 100, 1);   /* DE unchanged */
    t("de-a", 10140000, '2', 100, 1);
    t("de-a", 1880000, '1', 100, 0);    /* 75 W limit */
    t("de-a", 5357000, '2', 9, 1);
    t("de-a", 5357000, '2', 10, 0);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
