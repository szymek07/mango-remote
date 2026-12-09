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
static void cap(const char *setting, long f, char md, int pc, int expect_ok) {
    set_power_caps(setting); long lo, hi; occupied(md, f, &lo, &hi);
    const char *w = cap_problem(lo, hi, pc);
    if ((!w) != expect_ok) fails++;
    printf("%s cap %-36s %9ld MD%c %4d W -> %s%s\n", (!w) == expect_ok ? "ok  " : "FAIL", setting, f, md, pc, w ? "refused: " : "allowed", w ? w : "");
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
    /* power_cap: the station's own limits (a 10 m transverter that takes 5 W) */
    cap("28000000-29700000:5", 28174000, 'C', 5, 1);
    cap("28000000-29700000:5", 28174000, 'C', 6, 0);
    cap("28000000-29700000:5", 28174000, '2', 100, 0);
    cap("28000000-29700000:5", 14074000, 'C', 100, 1);   /* other bands untouched */
    cap("28000000-29700000:5", 27999000, '2', 100, 0);   /* USB 27.999 reaches into 28.000 */
    cap("28000000-29700000:5", 27996000, '2', 100, 1);
    cap("28000000-29700000:5,50000000-52000000:10", 50313000, 'C', 20, 0);
    cap("28000000-29700000:5, 50000000-52000000:10", 50313000, 'C', 10, 1);
    cap("", 28174000, 'C', 100, 1);                          /* no caps */
    cap("28000000-29700000", 28174000, 'C', 1, 0);           /* invalid: nothing transmits */
    cap("28.0-29.7:5", 14074000, 'C', 1, 0);                 /* invalid (MHz): nothing transmits */
    cap("29700000-28000000:5", 14074000, 'C', 1, 0);         /* invalid: reversed */
    cap("28000000-29700000:0", 28174000, 'C', 0, 1);
    cap("28000000-29700000:0", 28174000, 'C', 1, 0);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
