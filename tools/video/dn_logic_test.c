/* dn_logic_test.c - replay scenes against dn_logic.h on the host.
 *
 *   ./tools/video/test_dn_logic.sh        (or: gcc -I. dn_logic_test.c -o ...)
 *
 * The numbers are the ones measured on the camera (vid.log, 2026-12-01, a dark
 * December night): the same room reads 21 in day mode in the dark and 126 in
 * night mode with its own IR LEDs on, because AE normalises whatever light it
 * is given. The bug being pinned down here is a 16-line alternation of exactly
 * those two readings, ~1.6 s per flip, all night long.
 *
 * Each scenario asserts the number of IR-cut switches and the mode we end in.
 * Two of them go red on the pre-fix rule (the flapping night, the dusk), which
 * is the point.
 */
#include <stdio.h>

#include "dn_logic.h"

struct scene {
    const char *name;
    int start_mode;      /* -1 = unknown, let the first reading decide */
    /* readings as a function of minutes into the hour */
    int (*day_luma)(int m);
    int (*night_luma)(int m);
    int (*probe_luma)(int m);
    int switches;        /* expected number of IR-cut switches */
    int final_mode;      /* expected mode after an hour: 0 day, 1 night */
    /* optional forced phase: the UI writes daynight, the camera obeys at once */
    int force_mode;      /* -1 none, 0 day, 2 night */
    int force_until_ms;  /* forced until this moment, auto after */
    int min_probe_ms;    /* the first probe may not come before this           */
};

/* The clock starts at an hour of uptime, like the device's ms_now(): a rule
 * that mixes "ms since boot" with "ms since entering night" is invisible on a
 * clock that starts at zero, and that is exactly the bug scene E caught. */
#define CLOCK_BASE 3600000

/* ---- scenes ------------------------------------------------------------ */

/* A dark room all night: nothing changes, nothing should ever switch again. */
static int dark_day(int m) { (void)m; return 21; }
static int dark_night(int m) { (void)m; return 126; }
static int dark_probe(int m) { (void)m; return 9; }

/* Daylight, unchanging: for the forced-mode scene. */
static int bright_day(int m) { (void)m; return 90; }
static int bright_night(int m) { (void)m; return 200; }
static int bright_probe(int m) { (void)m; return 120; }

/* Same room, but the sun comes up after 30 minutes. */
static int dawn_day(int m) { return m < 30 ? 21 : 90; }
static int dawn_night(int m) { return m < 30 ? 126 : 200; }
static int dawn_probe(int m) { return m < 30 ? 9 : 120; }

/* Evening: bright until minute 25, then the room lights go out over 5 min. */
static int dusk_day(int m) {
    if (m < 25)
        return 90;
    if (m > 30)
        return 19;
    return 90 - (m - 25) * 14; /* 90 -> 20 over five minutes */
}
static int dusk_night(int m) { return m < 25 ? 200 : 126; }
static int dusk_probe(int m) {
    if (m < 25)
        return 120;
    if (m > 30)
        return 9;
    return 120 - (m - 25) * 22; /* the ambient share of the light falls away */
}

/* ---- runner ------------------------------------------------------------ */

static int run(const struct scene *s) {
    struct dn_ctx c;
    int switches = 0, ms, first_probe = -1;
    const int hour_ms = 60 * 60 * 1000;

    dn_reset(&c);
    c.mode = s->start_mode;
    for (ms = 0; ms < hour_ms; ms += 160) { /* one tick is every 4th frame */
        int req = (s->force_mode >= 0 && ms < s->force_until_ms) ? s->force_mode : 1;
        int now = CLOCK_BASE + ms;
        int mean = c.mode == 1 ? s->night_luma(ms / 60000)
                               : s->day_luma(ms / 60000);
        int a = dn_step(&c, req, mean, (unsigned)now);
        if (a == DN_PROBE) {
            int p = s->probe_luma(ms / 60000);
            if (first_probe < 0)
                first_probe = ms;
            /* the sample arrives one frame later; the state is otherwise
             * untouched, which is exactly the contract in dn_logic.h */
            a = dn_step(&c, req, p, (unsigned)(now + 40));
        }
        if (a == DN_TO_DAY || a == DN_TO_NIGHT)
            switches++;
    }
    if (switches != s->switches || c.mode != s->final_mode ||
        (s->min_probe_ms > 0 && first_probe < s->min_probe_ms)) {
        printf("FAIL %-10s switches=%d (want %d) final=%s (want %s)", s->name,
               switches, s->switches, c.mode == 1 ? "night" : "day",
               s->final_mode == 1 ? "night" : "day");
        if (s->min_probe_ms > 0)
            printf(" first probe at %d ms (want >= %d)", first_probe,
                   s->min_probe_ms);
        printf("\n");
        return 1;
    }
    printf("ok   %-10s switches=%d final=%s probe+%s\n", s->name, switches,
           c.mode == 1 ? "night" : "day",
           first_probe < 0 ? "never" : "scheduled");
    return 0;
}

int main(void) {
    /* Start in day mode: stack.sh pins the filter in at boot, so the first
     * reading is a day-mode (honest, unlit) one and mode -1 stays a fallback
     * that the scenarios never exercise. */
    static const struct scene scenes[] = {
        {"dark", 0, dark_day, dark_night, dark_probe, 1, 1, -1, 0, 0},
        {"dawn", 0, dawn_day, dawn_night, dawn_probe, 2, 0, -1, 0, 0},
        {"dusk", 0, dusk_day, dusk_night, dusk_probe, 1, 1, -1, 0, 0},
        /* The web UI forces night at t=0 and the user puts it back to auto five
         * seconds later. Night was entered at t=0, so the cool-off still owes a
         * full DN_COOL_MS before the first probe - otherwise a UI experiment
         * turns into an instant flip-flop. */
        {"forced", 0, bright_day, bright_night, bright_probe, 2, 0, 2, 5000,
         DN_COOL_MS},
    };
    int i, bad = 0;
    for (i = 0; i < (int)(sizeof(scenes) / sizeof(scenes[0])); i++)
        bad |= run(&scenes[i]);
    return bad;
}
