/* dn_logic.h - the day/night (IR-cut + IR LED) decision, as a pure state
 * machine with no I/O, no clock and no libc.
 *
 * Why a header instead of living inside vid_probe.c: the decision is the part
 * that was wrong, and the wrong behaviour only shows up over minutes of a
 * *scene*, not of a function call. Factored out like this it compiles both on
 * the device (included by vid_probe.c) and on the host (dn_logic_test.c replays
 * recorded scenes against it, including the sequence that used to flap).
 *
 * The caller owns all I/O. One call per decision tick; the return value says
 * what to do:
 *
 *   0 = nothing
 *   1 = apply day   (IR LEDs off, then pulse gpio1: filter IN)
 *   2 = apply night (IR LEDs on,  then pulse gpio2: filter OUT)
 *   3 = probe       (see below)
 *
 * THE RULE
 * The two directions cannot share a luma threshold, because the two states are
 * not lit the same way. Measured on the device (vid.log, the night of
 * 2026-12-01): the same room reads ~21 in day mode in the dark and ~126 in
 * night mode with its own IR LEDs on, and AE normalises whatever light it is
 * given - so a night-mode reading says nothing about ambient light. Comparing
 * both against one window made the camera alternate every ~0.8 s, all night.
 *
 * So:
 *   day -> night  uses the day-mode reading. Our LEDs are off in day mode, so
 *                 the number is an honest ambient reading, and it is low only
 *                 when AE has run out of headroom.
 *   night -> day  never uses the night-mode reading. It probes: LEDs off, take
 *                 a frame one integration later (so it is fully unlit), compare
 *                 that sample instead. With the gain still held from the bright
 *                 IR-lit frame, the sample is roughly "share of the light that
 *                 is not ours" x target, which is monotone in real daylight and
 *                 does not feed back into the thing it measures.
 *
 * On return 3 the caller must turn the IR LEDs OFF, take the mean of the second
 * following frame and call dn_step() again with that mean; the caller turns the
 * LEDs back on if that call does not switch to day. That second call never
 * returns 3. Two consecutive probes must agree before the camera believes the
 * morning, and their spacing backs off so a dark night costs ~13 probes/hour.
 */
#ifndef DN_LOGIC_H
#define DN_LOGIC_H

/* Thresholds are in mean-luma units, 0..255, over the border-sampled frame. */
#define DN_LOW 35        /* day mode: AE has run out of headroom -> it is dark */
#define DN_PROBE_HIGH 50 /* probe: this much light is ours-and-not-ours split */
#define DN_DWELL 20      /* ticks (160 ms each, ~3.2 s) before day -> night   */
#define DN_N2D_VOTES 2   /* consecutive probes that must agree on "morning"   */
#define DN_COOL_MS 60000U    /* after entering night, ignore light for a minute */
#define DN_GAP_MS 30000U     /* first probe spacing                            */
#define DN_GAP_MAX_MS 240000U /* backoff cap: one probe every four minutes     */

enum dn_action {
    DN_NONE = 0,
    DN_TO_DAY = 1,
    DN_TO_NIGHT = 2,
    DN_PROBE = 3
};

struct dn_ctx {
    int mode;         /* -1 unknown, 0 day, 1 night */
    int votes;        /* consecutive dark ticks while in day mode */
    int n2d;          /* consecutive probes that saw real ambient light */
    int awaiting;     /* a probe was requested; this call carries its sample */
    unsigned probes;  /* probes run since entering night, drives the backoff */
    unsigned entered; /* ms we switched to night */
    unsigned probed;  /* ms of the last probe */
};

static void dn_reset(struct dn_ctx *c) {
    c->mode = -1;
    c->votes = 0;
    c->n2d = 0;
    c->awaiting = 0;
    c->probes = 0;
    c->entered = 0;
    c->probed = 0;
}

/* Spacing before the next probe: 30 s, 60, 120, then every 240 s. */
static unsigned dn_gap(const struct dn_ctx *c) {
    unsigned g = DN_GAP_MS;
    unsigned n = c->probes ? c->probes - 1 : 0;
    while (n-- && g < DN_GAP_MAX_MS)
        g *= 2;
    return g > DN_GAP_MAX_MS ? DN_GAP_MAX_MS : g;
}

static int dn_step(struct dn_ctx *c, int req, int mean, unsigned now) {
    int want;

    /* Forced mode: a straight comparison of the *desired* state. A forced night
     * still owes the cool-off, otherwise putting the UI back to auto probes for
     * the morning a second later and the camera looks like it is flapping. */
    if (req != 1) {
        want = (req == 2) ? 1 : 0;
        c->awaiting = 0;
        if (want == c->mode)
            return DN_NONE;
        c->mode = want;
        c->votes = 0;
        c->n2d = 0;
        if (want) {
            c->entered = now;
            c->probed = now;
            c->probes = 0;
        }
        return want ? DN_TO_NIGHT : DN_TO_DAY;
    }

    /* The sample from a probe: the only reading allowed to say "morning", and
     * the only time the night mode may leave night without the user asking. */
    if (c->awaiting) {
        c->awaiting = 0;
        if (mean >= DN_PROBE_HIGH)
            c->n2d++;
        else
            c->n2d = 0;
        if (c->n2d >= DN_N2D_VOTES) {
            c->n2d = 0;
            c->votes = 0;
            c->mode = 0;
            return DN_TO_DAY;
        }
        return DN_NONE;
    }

    if (c->mode < 0) {
        c->mode = (mean < DN_LOW) ? 1 : 0;
        if (c->mode) {
            c->entered = now;
            c->probes = 0;
            c->probed = now;
        }
        return c->mode ? DN_TO_NIGHT : DN_TO_DAY;
    }

    if (!c->mode) {
        if (mean < DN_LOW) {
            if (++c->votes >= DN_DWELL) {
                c->votes = 0;
                c->mode = 1;
                c->entered = now;
                c->probes = 0;
                c->probed = now;
                c->n2d = 0;
                return DN_TO_NIGHT;
            }
        } else {
            c->votes = 0;
        }
        return DN_NONE;
    }

    /* Night: `mean` is deliberately unused (it is lit by our own LEDs, and AE
     * normalises it). Ask for a probe on the backoff schedule instead. */
    c->votes = 0;
    if (now - c->entered < DN_COOL_MS)
        return DN_NONE;
    if (c->probes && now - c->probed < dn_gap(c))
        return DN_NONE;
    c->probes++;
    c->probed = now;
    c->awaiting = 1;
    return DN_PROBE;
}

#endif /* DN_LOGIC_H */
