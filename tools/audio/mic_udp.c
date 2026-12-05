/*
 * mic_udp.c - capture the C220's microphone and stream it as G.711 mu-law over
 * UDP, in 160-byte datagrams, for the RTSP server to wrap in RTP.
 *
 * Why G.711 and not AAC: 64 kbit/s, no encoder library, payload type 0 is
 * mandatory for RTSP, so every player handles it.
 *
 * The capture node (/dev/snd/pcmC0D0c, card "rv1103b-acodec") is driven with raw
 * ALSA ioctls, the way tools/audio/spk_alsa.c drives playback - this device has
 * no libasound. Two facts cost hardware runs:
 *
 *   1. struct snd_interval is 12 bytes: four 1-bit flags, not four u32. With the
 *      wrong size the ioctl's encoded SIZE field is wrong and the kernel answers
 *      ENOTTY (-25).
 *   2. With the right struct, 16000 Hz mono s16 was still EINVAL, so this tool
 *      sweeps (format x channels x rate x period) and keeps the first combination
 *      the driver accepts, then prints what it got.
 *
 * Usage:  mic_udp [host:port] [seconds] [rawfile]
 *   host:port  default 127.0.0.1:5001
 *   seconds    0 (default) = run until killed
 *   rawfile    optional: also write the captured native PCM there, so the mic
 *              itself can be checked before blaming the network
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int s32;

/* ---- freestanding runtime --------------------------------------------- */
static s32 sys3(s32 nr, s32 a, s32 b, s32 c)
{
    register s32 r0 __asm__("r0") = a;
    register s32 r1 __asm__("r1") = b;
    register s32 r2 __asm__("r2") = c;
    register s32 r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static s32 sys6(s32 nr, s32 a, s32 b, s32 c, s32 d, s32 e, s32 f)
{
    register s32 r0 __asm__("r0") = a;
    register s32 r1 __asm__("r1") = b;
    register s32 r2 __asm__("r2") = c;
    register s32 r3 __asm__("r3") = d;
    register s32 r4 __asm__("r4") = e;
    register s32 r5 __asm__("r5") = f;
    register s32 r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0"
                     : "+r"(r0)
                     : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7)
                     : "memory");
    return r0;
}

#define NR_read 3
#define NR_write 4
#define NR_open 5
#define NR_close 6
#define NR_ioctl 54
#define NR_socket 281
#define NR_sendto 290
#define NR_clock_gettime 263
#define NR_mknod 14
#define NR_nanosleep 162
#define NR_unlink 10

/* Half-duplex: the player creates this file while talk-back audio is flowing, so
 * the capture process knows to send silence instead of the speaker's echo. The
 * mic sits next to our own speaker; without this the uplink howls. The player
 * keeps it for as long as queued audio will take to drain (audio length at the
 * codec's real rate), not for a fixed timeout. */
#define TALK_FLAG "/tmp/talk.flag"

/* forward copy, for compacting the playback ring (no libc in this build) */
static void copy_(void *d, const void *s, unsigned n)
{
    unsigned char *dp = (unsigned char *)d;
    const unsigned char *sp = (const unsigned char *)s;
    while (n--)
        *dp++ = *sp++;
}

static void *memset_(void *d, int c, unsigned n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}
static void put(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    sys3(NR_write, 1, (s32)s, (s32)n);
}
static void puti(s32 v)
{
    char b[12];
    int i = 11;
    u32 u = (v < 0) ? (u32)(-v) : (u32)v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + (u % 10));
        u /= 10;
    } while (u);
    if (v < 0)
        b[--i] = '-';
    put(&b[i]);
}
static u32 udiv32(u32 n, u32 d)
{
    u32 q = 0, r = 0;
    int i;
    if (!d)
        return 0;
    for (i = 31; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) {
            r -= d;
            q |= (u32)1 << i;
        }
    }
    return q;
}

/* ---- ALSA ABI (mirrors tools/audio/spk_alsa.c) ------------------------ */
struct snd_mask {
    u32 bits[8];
};
struct snd_interval { /* 12 bytes: the flags are a bitfield, not four u32 */
    u32 min, max;
    u32 openmin : 1, openmax : 1, integer : 1, empty : 1;
};
struct snd_pcm_hw_params { /* 604 bytes on 32-bit */
    u32 flags;
    struct snd_mask masks[3];
    struct snd_mask mres[5];
    struct snd_interval intervals[12];
    struct snd_interval ires[9];
    u32 rmask, cmask, info, msbits, rate_num, rate_den;
    u32 fifo_size;
    unsigned char reserved[64];
};

#define ALSA_IOC(dir, t, nr, size)                                           \
    ((unsigned long)(((dir) << 30) | ((size) << 16) | ((t) << 8) | (nr)))
#define SNDRV_PCM_IOCTL_HW_PARAMS                                            \
    ALSA_IOC(3, 'A', 0x11, sizeof(struct snd_pcm_hw_params))
#define SNDRV_PCM_IOCTL_PREPARE ALSA_IOC(0, 'A', 0x40, 0)
#define SNDRV_PCM_IOCTL_START   ALSA_IOC(0, 'A', 0x42, 0)
#define SNDRV_PCM_IOCTL_DROP    ALSA_IOC(0, 'A', 0x43, 0)
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES ALSA_IOC(1, 'A', 0x50, sizeof(struct snd_xferi))

#define P_ACCESS 0
#define P_FORMAT 1
#define P_SUBFORMAT 2
#define P_SAMPLE_BITS 8
#define P_CHANNELS 10
#define P_RATE 11
#define P_PERIOD_SIZE 13
#define P_BUFFER_SIZE 17

#define CAP_DEV "/dev/snd/pcmC0D0c"
#define PB_DEV  "/dev/snd/pcmC0D0p"
struct snd_xferi { s32 result; void *buf; u32 frames; };

static struct snd_pcm_hw_params hp;
static u32 g_rate = 8000, g_ch = 1, g_bytes = 2;
/* Playback rate. The 16 kHz stream fed into a DAC that actually consumes ~8 kHz
 * plays an octave high and overruns the buffer (choppy), so this is selectable
 * at runtime: argv[4] overrides it. */
static u32 g_pb_rate = 16000;
/* 0 = half-duplex mute (normal intercom behaviour). 1 = keep sending while the
 * speaker plays, which is the only way to measure the playback path through the
 * microphone (argv[5] = "full"). */
static int g_full_duplex = 0;
/* Playback channel count. The DAC consumes two samples per "frame" it is told
 * about, so a mono stream makes ALSA's buffer accounting run at half the real
 * rate (it calls the buffer full at half capacity, WRITEI returns EAGAIN, the
 * write is dropped and the DAC starves - heard as 2 Hz chopping/beeping).
 * Opening the stream as stereo and writing L=R makes frames and consumed samples
 * agree. argv[6], default 1. */
static int g_pb_ch = 1;
/* Capture channel count to try FIRST: 1 (default) or 2. The vendor app captures
 * stereo at 16 kHz (hw_params read while baize_eufy runs: S16_LE, 2 channels), and
 * a mono open on this codec is a candidate for the ~400 Hz tone that dominates the
 * mic (an unconnected channel would look exactly like that). argv[7]. */
static int g_cap_ch = 1;
static int g_play_only = 0;

/* nanosleep(2): ARM EABI 162. The playback writes are paced with this so they
 * are spread across the capture period instead of arriving as one big write. */
static void sleep_us(s32 us) {
    long ts[2];
    if (us <= 0)
        return;
    ts[0] = us / 1000000;
    ts[1] = (long)(us % 1000000) * 1000;
    sys3(NR_nanosleep, (s32)ts, 0, 0);
}

/* CLOCK_MONOTONIC in milliseconds (uplink packet pacing). */
static u32 ms_now(void)
{
    long ts[2];
    sys3(NR_clock_gettime, 1, (s32)ts, 0);
    return (u32)ts[0] * 1000u + udiv32((u32)ts[1], 1000000u);
}

/* Is the player currently playing talk-back? (c220rtsp owns the file.) */
static int flag_present(void)
{
    s32 f = sys3(NR_open, (s32)TALK_FLAG, 0, 0); /* O_RDONLY */
    if (f < 0)
        return 0;
    sys3(NR_close, f, 0, 0);
    return 1;
}

static void iv_set(struct snd_interval *iv, u32 v)
{
    iv->min = v;
    iv->max = v;
    iv->openmin = 0;
    iv->openmax = 0;
    iv->integer = 1;
    iv->empty = 0;
}
static void mask_set(struct snd_mask *m, u32 v)
{
    int i;
    for (i = 0; i < 8; i++)
        m->bits[i] = 0;
    m->bits[v / 32] |= 1u << (v % 32);
}

static int hw_apply(int fd, u32 rate, u32 ch, u32 period, u32 fmt, u32 bufmul)
{
    int i;
    volatile unsigned char *p = (volatile unsigned char *)&hp;
    for (i = 0; i < (int)sizeof hp; i++)
        p[i] = 0;
    /* ALSA's own hw_params_any() leaves every unconstrained parameter "wide
     * open" - masks all-ones and intervals 0..UINT_MAX. Zeroing the struct
     * instead makes the untouched intervals 0..0, which is *empty*, and the
     * kernel answers EINVAL. That is why both capture and playback were refused
     * here (the speaker tool never ran a stream at all: its argv handling was
     * broken and it only ever printed usage). */
    for (i = 0; i < 8; i++) {
        hp.masks[P_ACCESS].bits[i] = 0xffffffffu;
        hp.masks[P_FORMAT].bits[i] = 0xffffffffu;
        hp.masks[P_SUBFORMAT].bits[i] = 0xffffffffu;
    }
    for (i = 0; i < 12; i++) {
        hp.intervals[i].min = 0;
        hp.intervals[i].max = 0xffffffffu;
        hp.intervals[i].openmin = 0;
        hp.intervals[i].openmax = 0;
        hp.intervals[i].integer = 0;
        hp.intervals[i].empty = 0;
    }
    mask_set(&hp.masks[P_FORMAT], fmt);
    iv_set(&hp.intervals[P_CHANNELS - P_SAMPLE_BITS], ch);
    iv_set(&hp.intervals[P_RATE - P_SAMPLE_BITS], rate);
    iv_set(&hp.intervals[P_PERIOD_SIZE - P_SAMPLE_BITS], period);
    iv_set(&hp.intervals[P_BUFFER_SIZE - P_SAMPLE_BITS], period * bufmul);
    return sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_HW_PARAMS, (s32)&hp);
}

/* ALSA sample formats tried in order: s16le (2), s32le (10), s24le (6) */
/* Talk-back: the server writes S16LE 16 kHz mono into this FIFO and we play it on
 * the playback stream we already hold. mknod(S_IFIFO|0666) then open O_NONBLOCK:
 * a missing writer must never stall capture. */
#define SPK_FIFO "/tmp/spk"   /* TALK_FLAG / TALK_HOLD_MS are defined at the top */
static int fifo_fd = -1;
static u32 talkf;
static int pb_recovered;
/* Half-duplex: while talk-back is playing, the camera's own speaker is audible to
 * its microphone, so streaming the mic back to the talker produces a feedback loop
 * (the classic intercom howl/echo). Hold the uplink silent for a few capture
 * periods after the last talk-back byte. */
static int talk_hold; /* bytes of talk-back played, for the status line */

static const u32 fmt_ids[3] = { 2, 10, 6 };
static const u32 fmt_bytes[3] = { 2, 4, 4 };

/* The capture path only comes up with the DAI clocked. Opening the playback
 * stream and feeding it silence keeps the SAI running, which is what the vendor
 * app gets for free by playing its own audio. Returns fd or -1. */
static int pb_open(void)
{
    int fd, rc;
    /* O_NONBLOCK: a blocking write here stalls the whole loop (playback and
     * capture share one thread), which overran the capture and produced the
     * periodic dropouts heard as choppiness. A write that does not fit now is
     * simply skipped and topped up next period. */
    fd = sys3(NR_open, (s32)PB_DEV, 2 | 0x800 /* O_RDWR|O_NONBLOCK */, 0);
    if (fd < 0) {
        put("pb: open failed rc=");
        puti(fd);
        put("\n");
        return -1;
    }
    /* 256-frame period (32 ms at 8 kHz) instead of 1024 (128 ms): the period
     * length is the floor on talk-back latency, and 128 ms periods plus the
     * buffer made the user's own voice come back half a second late, which is
     * what "slow motion" describes when you hear yourself. */
    /* Buffer depth matters more than period length here. The codec drains this
     * stream at TWICE the rate hw_params is given, so period*4 (256 frames) is
     * about 60 ms of real slack - and a poll of /proc/asound/.../status during
     * playback showed RUNNING and XRUN alternating on nearly every 100 ms sample,
     * which is the chop users hear. Try a deep buffer first, fall back if the
     * hardware refuses it. */
    rc = -1;
    {
        static const u32 mults[3] = { 16, 8, 4 };
        int mi;
        for (mi = 0; mi < 3; mi++) {
            rc = hw_apply(fd, g_pb_rate, (u32)g_pb_ch, 256, 2 /* S16_LE */, mults[mi]);
            if (rc == 0) {
                put("pb: buffer x");
                puti((s32)mults[mi]);
                put("\n");
                break;
            }
        }
    }
    put("pb: rate=");
    puti((s32)g_pb_rate);
    put("\n");
    put("pb: HW_PARAMS rc=");
    puti(rc);
    put("\n");
    if (rc < 0) {
        sys3(NR_close, fd, 0, 0);
        return -1;
    }
    rc = sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_PREPARE, 0);
    put("pb: PREPARE rc=");
    puti(rc);
    put("\n");
    rc = sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_START, 0);
    put("pb: START rc=");
    puti(rc);
    put("\n");
    return fd;
}

/* After an XRUN the DMA is stopped: PREPARE re-arms the buffer, START kicks the
 * hardware. Doing only PREPARE leaves hw_ptr == appl_ptr forever (state XRUN,
 * avail never drops) - which is exactly what we saw. */
static void pb_kick(int fd)
{
    sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_PREPARE, 0);
    sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_START, 0);
}

static int cap_open(void)
{
    int fd, rc, fi, ci, ri, pi;
    /* 32000 first: playback locks the shared SAI clock, so capture must run at
     * the same rate as the playback stream or hw_apply rejects every combo. */
    static const u32 rates[5] = { 32000, 48000, 44100, 16000, 8000 };
    static u32 chans[2] = { 1, 2 };
    /* the caller may ask for stereo first (argv[7]) */
    if (g_cap_ch == 2) {
        chans[0] = 2;
        chans[1] = 1;
    }
    /* 256 first: smallest period = lowest talk-back latency. */
    static const u32 periods[3] = { 256, 1024, 4096 };
    int ok = 0;

    fd = sys3(NR_open, (s32)CAP_DEV, 0x800 /* O_NONBLOCK */, 0);
    if (fd < 0) {
        put("mic: open " CAP_DEV " failed rc=");
        puti(fd);
        put("\n");
        return -1;
    }
    for (fi = 0; fi < 3 && !ok; fi++)
        for (ci = 0; ci < 2 && !ok; ci++)
            for (ri = 0; ri < 5 && !ok; ri++)
                for (pi = 0; pi < 3 && !ok; pi++) {
                    rc = hw_apply(fd, rates[ri], chans[ci], periods[pi], fmt_ids[fi], 4);
                    if (rc == 0) {
                        put("mic: capture OK fmt=");
                        puti((s32)fmt_ids[fi]);
                        put(" ch=");
                        puti((s32)chans[ci]);
                        put(" rate=");
                        puti((s32)rates[ri]);
                        put(" period=");
                        puti((s32)periods[pi]);
                        put("\n");
                        g_rate = rates[ri];
                        g_ch = chans[ci];
                        g_bytes = fmt_bytes[fi];
                        ok = 1;
                    }
                }
    if (!ok) {
        put("mic: no parameter combination accepted\n");
        sys3(NR_close, fd, 0, 0);
        return -1;
    }
    rc = sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_PREPARE, 0);
    put("mic: PREPARE rc=");
    puti(rc);
    put("\n");
    rc = sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_START, 0);
    put("mic: START rc=");
    puti(rc);
    put("\n");
    return fd;
}

/* ---- G.711 mu-law ----------------------------------------------------- */
static u8 mulaw(s32 sample)
{
    int sign, exponent, mantissa, expMask;
    sign = (sample >> 8) & 0x80;
    if (sign)
        sample = -sample;
    if (sample > 32635)
        sample = 32635;
    sample += 132;
    exponent = 7;
    for (expMask = 0x4000; (sample & expMask) == 0 && exponent > 0; expMask >>= 1)
        exponent--;
    mantissa = (sample >> (exponent + 3)) & 0x0F;
    return (u8)(~(sign | (exponent << 4) | mantissa) & 0xFF);
}

/* one sample of the negotiated format, scaled to 16 audible bits */
static s32 sample16(const u8 *p, u32 bytes)
{
    if (bytes == 2)
        return (s32)(short)(p[0] | (p[1] << 8));
    return (s32)(p[2] | (p[3] << 8)); /* s32le / s24le: top 16 bits carry audio */
}

/* ---- 400 Hz notch --------------------------------------------------------
 * The mic input carries a steady ~400 Hz tone (85-97% of the uplink energy) that
 * no codec setting removes: the vendor app's own mixer state is byte-identical to
 * ours (37=2 38=20 39=225 40=0 46=0 47=4 48=1 49=0), so the tone is at the ADC
 * input - interference or capsule self-oscillation - and speech rides on top of
 * it, which is what sounds "robotic". A 2nd-order IIR notch at f0 = 400 Hz,
 * Q = 2, fs = 8 kHz takes it down ~15 dB and leaves the voice band intact:
 *   b0 = b2 = 0.92829, b1 = -1.76565, a1 = -1.76565, a2 = 0.85672  (Q10 fixed point)
 * Pass "n" as argv[8] to bypass it for measurements.
 */
static s32 nz_x1, nz_x2, nz_y1, nz_y2;
static int nz_off;
static s32 notch400(s32 x)
{
    s32 y;
    if (nz_off)
        return x;
    y = (951 * x - 1808 * nz_x1 + 951 * nz_x2 + 1808 * nz_y1 - 877 * nz_y2) >> 10;
    nz_x2 = nz_x1;
    nz_x1 = x;
    nz_y2 = nz_y1;
    nz_y1 = y;
    if (y > 32767)
        y = 32767;
    if (y < -32768)
        y = -32768;
    return y;
}

/* With the tone notched out, what is left is mains hum (50/125/150 Hz) - the ADC
 * input picks up the board's power ground. A 2nd-order high-pass at 200 Hz
 * (Q = 0.707) removes it; speech starts at ~200 Hz so nothing useful is lost.
 *   b0 = b2 = 0.89484, b1 = -1.78968, a1 = -1.77867, a2 = 0.80083   (Q10)
 */
static s32 hp_x1, hp_x2, hp_y1, hp_y2;
static s32 hp200(s32 x)
{
    s32 y;
    if (nz_off)
        return x;
    y = (916 * x - 1833 * hp_x1 + 916 * hp_x2 + 1822 * hp_y1 - 820 * hp_y2) >> 10;
    hp_x2 = hp_x1;
    hp_x1 = x;
    hp_y2 = hp_y1;
    hp_y1 = y;
    if (y > 32767)
        y = 32767;
    if (y < -32768)
        y = -32768;
    return y;
}

/* ---- UDP sink --------------------------------------------------------- */
static u8 sa[16];
/* Pacing ring for the uplink: c220rtsp timestamps audio RTP packets from their
 * ARRIVAL time, so dumping a burst of packets (one per 2 ms) followed by a hole
 * is exactly what the player receives - "glitchy and jittery". Buffering the
 * encoded bytes and releasing one 160-byte packet every 20 ms keeps the arrival
 * clock locked to the sample clock. */
static u8 txbuf[4096];
static u32 txlen;
static u32 next_send;
static int parse_host_port(const char *spec, u32 *ip, u32 *port)
{
    const char *s = spec;
    u32 v = 0;
    int part = 0, digits = 0;
    *ip = 0;
    while (*s && *s != ':') {
        if (*s >= '0' && *s <= '9') {
            v = v * 10 + (u32)(*s++ - '0');
            digits++;
            if (v > 255)
                return -1;
        } else if (*s == '.' && digits) {
            *ip = (*ip << 8) | v;
            part++;
            v = 0;
            digits = 0;
            s++;
        } else {
            return -1;
        }
    }
    if (*s != ':' || !digits)
        return -1;
    *ip = (*ip << 8) | v;
    part++;
    s++;
    v = 0;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (u32)(*s++ - '0');
        digits++;
    }
    if (*s || !digits || !v || v > 65535)
        return -1;
    *port = v;
    return (part == 4) ? 0 : -1;
}

/* play-only mode: own the playback PCM and pump /tmp/spk into it.
 *
 * This exists because playback and capture cannot share one thread here. The codec
 * consumes twice the rate hw_params is given, so any content that matches the real
 * rate looks like 2x to ALSA's accounting: it calls the buffer full and refuses the
 * write. Non-blocking writes then DROP audio (choppiness plus a growing delay),
 * while pacing them made the loop run at half speed. In its own process the writer
 * can simply WAIT for room - it never drops, never rushes, and capture is untouched.
 * Invoked as: mic_udp play [rate] [channels]. */
static int play_loop(void)
{
    static u8 buf[8192];
    int pfd = pb_open();
    if (pfd < 0)
        return 1;
    put("play: pumping ");
    put(SPK_FIFO);
    put("\n");
    /* /tmp/talk.flag (the half-duplex mute) is owned by c220rtsp, which knows how
     * many bytes of audio it has queued; the player cannot know from ALSA, whose
     * doubled-rate accounting accepts a burst much faster than the DAC drains. */
    for (;;) {
        s32 n = sys3(NR_read, fifo_fd, (s32)buf, (s32)sizeof buf);
        if (n > 0) {
            u32 total = (u32)n / 2, done = 0;
            while (done < total) {
                struct snd_xferi x;
                s32 wr;
                u32 c = total - done;
                if (c > 256)
                    c = 256;
                x.result = 0;
                x.buf = (void *)(buf + done * 2);
                x.frames = c;
                wr = sys3(NR_ioctl, pfd, (s32)SNDRV_PCM_IOCTL_WRITEI_FRAMES, (s32)&x);
                if (wr == -11 || x.result == -11) {
                    sleep_us(2000); /* wait for room: never drop */
                    continue;
                }
                /* x.result == 0 means the kernel accepted the call but transferred
                 * NO frames - the stream is in XRUN (or was never started) and will
                 * stay there: hw_ptr == appl_ptr forever, so the DAC is silent while
                 * this loop happily "succeeds". PREPARE+START is the only thing that
                 * re-arms it (README: recovery needs both). */
                if (wr < 0 || x.result <= 0) {
                    pb_kick(pfd);
                    sleep_us(2000);
                    continue;
                }
                done += c;
            }
        } else {
            sleep_us(2000);
        }
    }
}

int real_main(int argc, char **argv)
{
    const char *spec = (argc >= 2) ? argv[1] : "127.0.0.1:5001";
    int secs = 0, fd, ufd, ofd = -1, pfd = -1;
    u32 ip = 0, port = 0, t0 = 0, now;
    long ts[2];
    long sent = 0, bytes = 0;

    if (argc >= 2 && argv[1][0] == 'p' && argv[1][1] == 'l') {
        g_play_only = 1;
        if (argc >= 3) { /* play mode takes the rate as argv[2] */
            const char *v = argv[2];
            u32 n = 0;
            while (*v >= '0' && *v <= '9')
                n = n * 10 + (u32)(*v++ - '0');
            if (n >= 4000 && n <= 48000)
                g_pb_rate = n;
        }
    }
    if (argc >= 3) {
        const char *v = argv[2];
        int n = 0;
        while (*v >= '0' && *v <= '9')
            n = n * 10 + (*v++ - '0');
        secs = n;
    }
    if (argc >= 6 && argv[5][0] == 'f')
        g_full_duplex = 1;
    if (argc >= 7) {
        const char *v = argv[6];
        int n = 0;
        while (*v >= '0' && *v <= '9')
            n = n * 10 + (*v++ - '0');
        if (n == 1 || n == 2)
            g_pb_ch = n;
    }
    if (argc >= 8) {
        const char *v = argv[7];
        int n = 0;
        while (*v >= '0' && *v <= '9')
            n = n * 10 + (*v++ - '0');
        if (n == 1 || n == 2)
            g_cap_ch = n;
    }
    if (argc >= 9 && argv[8][0] == 'n')
        nz_off = 1; /* bypass the 400 Hz notch (measurement only) */
    if (argc >= 5) {
        const char *v = argv[4];
        u32 n = 0;
        while (*v >= '0' && *v <= '9')
            n = n * 10 + (u32)(*v++ - '0');
        if (n >= 8000 && n <= 48000)
            g_pb_rate = n;
    }
    if (argc >= 4) {
        ofd = sys3(NR_open, (s32)argv[3], 0x241, 0644);
        put("mic: raw dump fd=");
        puti(ofd);
        put("\n");
    }

    if (g_play_only) {
        /* play mode needs no socket - branch before the address is parsed */
        sys3(NR_mknod, (s32)SPK_FIFO, (s32)0x11B6 /* S_IFIFO|0666 */, 0);
        fifo_fd = sys3(NR_open, (s32)SPK_FIFO, (s32)0x800, 0);
        return play_loop();
    }

    if (parse_host_port(spec, &ip, &port) != 0) {
        put("mic: bad host:port\n");
        return 1;
    }
    ufd = sys3(NR_socket, 2, 2, 0);
    if (ufd < 0) {
        put("mic: socket failed\n");
        return 1;
    }
    memset_(sa, 0, sizeof sa);
    sa[0] = 2;
    sa[2] = (u8)(port >> 8);
    sa[3] = (u8)(port & 0xFF);
    sa[4] = (u8)(ip >> 24);
    sa[5] = (u8)(ip >> 16);
    sa[6] = (u8)(ip >> 8);
    sa[7] = (u8)(ip & 0xFF);
    put("mic: streaming to ");
    put(spec);
    put("\n");

    pfd = pb_open();
    sys3(NR_mknod, (s32)SPK_FIFO, (s32)0x11B6 /* S_IFIFO|0666 */, 0);
    fifo_fd = sys3(NR_open, (s32)SPK_FIFO, (s32)0x800 /* O_NONBLOCK | O_RDONLY */, 0);
    put("talk: fifo ");
    put(SPK_FIFO);
    put(" fd=");
    puti(fifo_fd);
    put("\n");
    put("pb: fd=");
    puti(pfd);
    put("\n");
    if (pfd >= 0) {
        pb_kick(pfd);
    } else if (fifo_fd >= 0) {
        /* capture-only instance: do NOT hold the FIFO, or it would steal audio
         * from the play-only process that is feeding the codec */
        sys3(NR_close, fifo_fd, 0, 0);
        fifo_fd = -1;
    }

    if (g_play_only)
        return play_loop();

    fd = cap_open();
    if (fd < 0)
        return 1;

    ts[0] = 0;
    ts[1] = 0;
    sys3(NR_clock_gettime, 1, (s32)ts, 0);
    t0 = (u32)ts[0];

    for (;;) {
        s32 n;
        int i, step, outn, frames, bpf;
        static u8 inbuf[8192];
        static u8 law[4096];
        static u8 ring[8192];
        static u32 ring_len;

        if (secs) {
            sys3(NR_clock_gettime, 1, (s32)ts, 0);
            now = (u32)ts[0];
            if ((s32)(now - t0) >= secs)
                break;
        }

        /* ---- 1. capture (non-blocking): upload, never block on it -------- */
        n = sys3(NR_read, fd, (s32)inbuf, (s32)sizeof inbuf);
        if (n < 0 && n != -11) { /* -11 = EAGAIN: nothing captured this tick */
            put("mic: read rc=");
            puti(n);
            put("\n");
            /* EBUSY / EIO here means the stream was torn down underneath us (a
             * restart of the playback side reconfigures the shared codec). This
             * used to exit the process, and the supervisor could not tell: it
             * greps for "mic_udp", which the *player* satisfies - so the uplink
             * vanished silently for the rest of the boot. Reopen instead. */
            sys3(NR_close, fd, 0, 0);
            fd = -1;
            for (i = 0; i < 20 && fd < 0; i++) {
                sleep_us(500000);
                fd = cap_open();
            }
            if (fd < 0) {
                put("mic: capture gone, exiting so the supervisor restarts us\n");
                break;
            }
            put("mic: capture reopened\n");
            continue;
        }
        if (n > 0) {
            if (ofd >= 0) {
                sys3(NR_write, ofd, (s32)inbuf, n);
                bytes += n;
            }
            bpf = (int)(g_bytes * g_ch);
            frames = (int)udiv32((u32)n, (u32)bpf);
            /* NO doubling here, unlike playback. Measured on the device: the
             * capture stream advances 8032 frames/s per /proc/asound hw_ptr, and
             * a raw dump of a 1 kHz loopback tone contains a 1 kHz tone at that
             * rate - so the ADC really does deliver samples at the hw_params rate
             * while the DAC consumes at twice its own. Decimating here (an earlier
             * attempt) dropped every second sample and made the uplink play an
             * octave high. `step` stays for the case of capture at 16/32 kHz. */
            step = (int)udiv32(g_rate, 8000);
            if (step < 1)
                step = 1;
            outn = 0;
            if (!g_full_duplex && (flag_present() || talk_hold > 0)) {
                /* talk-back active: send silence, not the speaker's echo. The
                 * flag covers the split-process design (capture never sees the
                 * FIFO); talk_hold covers the old in-process path. */
                if (talk_hold > 0)
                    talk_hold--;
                for (i = 0; i + step <= frames; i += step)
                    law[outn++] = 0xFF; /* mu-law silence */
            } else {
                for (i = 0; i + step <= frames; i += step) {
                    s32 acc = 0;
                    int k;
                    for (k = 0; k < step; k++)
                        acc += sample16(inbuf + (i + k) * bpf, g_bytes);
                    law[outn++] = mulaw(hp200(notch400((s32)udiv32((u32)acc, (u32)step))));
                }
            }
            /* Queue, do not dump: see txbuf above. */
            if (outn > 0) {
                int k2 = outn;
                if ((u32)k2 > sizeof txbuf - txlen)
                    k2 = (int)(sizeof txbuf - txlen);
                copy_(txbuf + txlen, law, (unsigned)k2);
                txlen += (u32)k2;
            }
            {
                u32 tnow = ms_now();
                if (next_send == 0)
                    next_send = tnow; /* first packet goes out immediately */
                for (;;) {
                    if (txlen < 160)
                        break;
                    tnow = ms_now();
                    if ((s32)(tnow - next_send) < 0)
                        break;
                    sys6(NR_sendto, ufd, (s32)txbuf, 160, 0, (s32)sa, 16);
                    sent++;
                    copy_(txbuf, txbuf + 160, (unsigned)(txlen - 160));
                    txlen -= 160;
                    next_send += 20;
                    if ((s32)(tnow - next_send) > 200)
                        next_send = tnow; /* recover after a stall */
                }
            }
        }

        /* ---- 2. playback: top the buffer up every tick -------------------
         * This is the point of the tick loop. Writing a whole period once the
         * capture read returns leaves the DAC draining for the entire read, and a
         * single period-sized write is refused once ALSA's half-rate accounting
         * calls the buffer full - together that is the residual choppiness. Small
         * writes every few ms keep it fed without ever having to be paced. */
        if (pfd >= 0) {
            if (ring_len < sizeof ring && fifo_fd >= 0) {
                s32 r = sys3(NR_read, fifo_fd, (s32)(ring + ring_len),
                             (s32)(sizeof ring - ring_len));
                if (r > 0) {
                    ring_len += (u32)r;
                    talkf += (u32)r;
                    if (!g_full_duplex)
                        talk_hold = 3;
                }
            }
            while (ring_len >= 512) {
                struct snd_xferi x;
                s32 wr;
                x.result = 0;
                x.buf = (void *)ring;
                x.frames = 256;
                wr = sys3(NR_ioctl, pfd, (s32)SNDRV_PCM_IOCTL_WRITEI_FRAMES, (s32)&x);
                if (wr == -11 || x.result == -11)
                    break; /* no room: try again next tick */
                if (wr < 0 || x.result < 0) {
                    pb_kick(pfd);
                    x.result = 0;
                    x.buf = (void *)ring;
                    x.frames = 256;
                    wr = sys3(NR_ioctl, pfd, (s32)SNDRV_PCM_IOCTL_WRITEI_FRAMES, (s32)&x);
                    if (wr < 0 || x.result < 0) {
                        if (!pb_recovered) {
                            pb_recovered = 1;
                            put("pb: recovered rc=");
                            puti(wr);
                            put("\n");
                        }
                        break;
                    }
                }
                ring_len -= 512;
                if (ring_len)
                    copy_(ring, ring + 512, ring_len);
            }
            if (ring_len < 512) {
                /* starved: feed silence so the DAC keeps running (avoids the
                 * start/stop pops that a dry buffer produces) */
                struct snd_xferi x;
                s32 wr;
                static const u8 sil[512];
                x.result = 0;
                x.buf = (void *)sil;
                x.frames = 256;
                wr = sys3(NR_ioctl, pfd, (s32)SNDRV_PCM_IOCTL_WRITEI_FRAMES, (s32)&x);
                (void)wr;
            }
        }

        if (talkf && (talkf & 0xFFFF) == 0) {
            put("talk: played ");
            puti((s32)talkf);
            put(" bytes\n");
        }
        if (sent && (sent & 1023) == 0) {
            put("mic: ");
            puti((s32)sent);
            put(" datagrams\n");
        }

        sleep_us(2000); /* 2 ms tick */
    }

    sys3(NR_ioctl, fd, (s32)SNDRV_PCM_IOCTL_DROP, 0);
    sys3(NR_close, fd, 0, 0);
    if (pfd >= 0) {
        sys3(NR_ioctl, pfd, (s32)SNDRV_PCM_IOCTL_DROP, 0);
        sys3(NR_close, pfd, 0, 0);
    }
    if (ofd >= 0) {
        sys3(NR_close, ofd, 0, 0);
        sys3(36 /* sync */, 0, 0, 0);
    }
    put("mic: done, datagrams=");
    puti((s32)sent);
    put("\n");
    sys3(248, 0, 0, 0);
    __builtin_unreachable();
}

__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile(
        "ldr    r0, [sp]        \n\t"
        "add    r1, sp, #4      \n\t"
        "bl     real_main       \n\t"
        "mov    r7, #248        \n\t"
        "svc    #0              \n\t"
        "b      .               \n\t");
}
