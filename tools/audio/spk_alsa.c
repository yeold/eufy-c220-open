/*
 * spk_alsa - play audio through the eufy C220 speaker via ALSA, no librockit.
 *
 * Why ALSA instead of Rockchip MPI: RK_MPI_AO_SendFrame needs a vendor MB_BLK /
 * AUDIO_FRAME struct whose interior is only ever touched inside librockit, so it
 * is not recoverable from the binary the way the motor ioctls were. The kernel
 * DTB shows the codec is an ordinary ASoC simple-audio-card:
 *
 *   /acodec-sound: compatible "simple-audio-card", name "rv1103b-acodec",
 *                  format "i2s", mclk-fs 256
 *   /acodec@20e20000: compatible "rockchip,rv1103b-codec"
 *
 * so it presents a standard ALSA PCM device: /dev/snd/pcmC0D0p. Driving that
 * needs no vendor structs and no shared library — only ioctl numbers, which are
 * derived from linux/sound/asound.h and cross-checked below.
 *
 * Freestanding: raw svc syscalls, no libc, no PT_INTERP, static. Same approach
 * as tools/ptz, so it runs on the uClibc rootfs from a glibc-only host.
 *
 * Build: ./build.sh
 */

typedef unsigned int u32;
typedef int s32;
typedef unsigned long usize;

/* ---------------------------------------------------------------- syscalls */
static inline s32 sys_open(const char *p, s32 fl, s32 mode) {
    register s32 r0 __asm__("r0") = (s32)p;
    register s32 r1 __asm__("r1") = fl;
    register s32 r2 __asm__("r2") = mode;
    register s32 r7 __asm__("r7") = 5;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_close(s32 fd) {
    register s32 r0 __asm__("r0") = fd;
    register s32 r7 __asm__("r7") = 6;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_read(s32 fd, void *b, u32 n) {
    register s32 r0 __asm__("r0") = fd;
    register void *r1 __asm__("r1") = b;
    register u32 r2 __asm__("r2") = n;
    register s32 r7 __asm__("r7") = 3;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_write(s32 fd, const void *b, u32 n) {
    register s32 r0 __asm__("r0") = fd;
    register const void *r1 __asm__("r1") = b;
    register u32 r2 __asm__("r2") = n;
    register s32 r7 __asm__("r7") = 4;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_ioctl(s32 fd, unsigned long cmd, unsigned long arg) {
    register s32 r0 __asm__("r0") = fd;
    register unsigned long r1 __asm__("r1") = cmd;
    register unsigned long r2 __asm__("r2") = arg;
    register s32 r7 __asm__("r7") = 54;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_nanosleep(u32 sec, u32 nsec) {
    struct { u32 s, ns; } ts;
    ts.s = sec; ts.ns = nsec;
    register s32 r0 __asm__("r0") = (s32)&ts;
    register s32 r1 __asm__("r1") = 0;
    register s32 r7 __asm__("r7") = 162; /* __NR_nanosleep */
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r7) : "memory");
    return r0;
}
static void exit_now(s32 code) {
    register s32 r0 __asm__("r0") = code;
    register s32 r7 __asm__("r7") = 248;
    __asm__ volatile("svc 0" : : "r"(r0), "r"(r7) : "memory");
    __builtin_unreachable();
}

/* ------------------------------------------------------------------ output */
static u32 slen(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { sys_write(1, s, slen(s)); }
static u32 div10_(u32 n) { return (u32)(((unsigned long long)n * 0xCCCCCCCDULL) >> 35); }
static void puti(s32 v) {
    char b[12]; int i = 11; u32 u, q, r;
    b[i--] = 0;
    u = (v < 0) ? (u32)(-v) : (u32)v;
    if (u == 0) b[i--] = '0';
    while (u > 0) { q = div10_(u); r = u - q * 10; b[i--] = (char)('0' + r); u = q; }
    if (v < 0) b[i--] = '-';
    put(&b[i + 1]);
}
static int atoi_(const char *s) {
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ------------------------------------------------------------- ALSA layout */
/*
 * Derived from linux/sound/asound.h for a 32-bit ARM kernel. Verified by
 * cross-check: PVERSION must be 0x80044100, which is the canonical value.
 *
 *   _IOC(dir,type,nr,size) = dir<<30 | size<<16 | type<<8 | nr
 */
#define ALSA_IOC_NRBITS   8
#define ALSA_IOC_TYPEBITS 8
#define ALSA_IOC_SIZEBITS 14
#define ALSA_IOC_NRSHIFT   0
#define ALSA_IOC_TYPESHIFT (ALSA_IOC_NRSHIFT + ALSA_IOC_NRBITS)
#define ALSA_IOC_SIZESHIFT (ALSA_IOC_TYPESHIFT + ALSA_IOC_TYPEBITS)
#define ALSA_IOC_DIRSHIFT  (ALSA_IOC_SIZESHIFT + ALSA_IOC_SIZEBITS)
#define ALSA_IOC_NONE  0U
#define ALSA_IOC_WRITE 1U
#define ALSA_IOC_READ  2U
#define ALSA_IOC(dir,type,nr,size) \
    (((dir) << ALSA_IOC_DIRSHIFT) | ((type) << ALSA_IOC_TYPESHIFT) | \
     ((size) << ALSA_IOC_SIZESHIFT) | ((nr) << ALSA_IOC_NRSHIFT))
#define ALSA_IO(type,nr)        ALSA_IOC(ALSA_IOC_NONE,(type),(nr),0)
#define ALSA_IOR(type,nr,size)  ALSA_IOC(ALSA_IOC_READ,(type),(nr),sizeof(size))
#define ALSA_IOW(type,nr,size)  ALSA_IOC(ALSA_IOC_WRITE,(type),(nr),sizeof(size))
#define ALSA_IOWR(type,nr,size) ALSA_IOC(ALSA_IOC_READ|ALSA_IOC_WRITE,(type),(nr),sizeof(size))

struct snd_mask { u32 bits[8]; };                       /* 32 bytes  */
struct snd_interval {                                    /* 12 bytes  */
    u32 min, max;
    u32 openmin:1, openmax:1, integer:1, empty:1;
};

/* param indices: FIRST_MASK=ACCESS=0 .. SUBFORMAT=2, FIRST_INT=SAMPLE_BITS=8 */
#define P_ACCESS      0
#define P_FORMAT      1
#define P_SUBFORMAT   2
#define P_SAMPLE_BITS 8
#define P_FRAME_BITS  9
#define P_CHANNELS   10
#define P_RATE       11
#define P_PERIOD_TIME 12
#define P_PERIOD_SIZE 13
#define P_PERIOD_BYTES 14
#define P_PERIODS    15
#define P_BUFFER_TIME 16
#define P_BUFFER_SIZE 17
#define P_BUFFER_BYTES 18
#define P_TICK_TIME  19

#define NMASKS 3   /* ACCESS, FORMAT, SUBFORMAT */
#define NINTS  12  /* SAMPLE_BITS .. TICK_TIME */

struct snd_pcm_hw_params {          /* 604 bytes on 32-bit */
    u32 flags;
    struct snd_mask masks[NMASKS];
    struct snd_mask mres[5];
    struct snd_interval intervals[NINTS];
    struct snd_interval ires[9];
    u32 rmask, cmask, info, msbits, rate_num, rate_den;
    u32 fifo_size;
    unsigned char reserved[64];
};

struct snd_xferi { s32 result; void *buf; u32 frames; };  /* 12 bytes */

#define SNDRV_PCM_IOCTL_PVERSION     ALSA_IOR('A', 0x00, int)
#define SNDRV_PCM_IOCTL_HW_PARAMS    ALSA_IOWR('A', 0x11, struct snd_pcm_hw_params)
#define SNDRV_PCM_IOCTL_PREPARE      ALSA_IO('A', 0x40)
#define SNDRV_PCM_IOCTL_START        ALSA_IO('A', 0x42)
#define SNDRV_PCM_IOCTL_DROP         ALSA_IO('A', 0x43)
#define SNDRV_PCM_IOCTL_DRAIN        ALSA_IO('A', 0x44)
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES ALSA_IOW('A', 0x50, struct snd_xferi)

#define SNDRV_PCM_ACCESS_RW_INTERLEAVED 3
#define SNDRV_PCM_FORMAT_S16_LE         2

#define O_RDONLY 0
#define O_RDWR   2

#define DEV "/dev/snd/pcmC0D0p"

/* 8000, not 16000: this playback device rejects 16000 (hw_params -22) - the
 * same call from mic_udp succeeds at 8000. The codec's DAC then consumes twice
 * the requested rate, so 16000 content written here plays at the right pitch,
 * and because these writes BLOCK, the half-rate accounting can only make the
 * writer wait - it can never drop audio. */
#define RATE     8000
#define CHANNELS 1
#define PERIOD   1024          /* frames per period */
#define BUFFERS  4             /* periods in the buffer */

static struct snd_pcm_hw_params hp;   /* static: 604 bytes, keep off stack */

static void mask_set(struct snd_mask *m, u32 v) {
    int i;
    for (i = 0; i < 8; i++) m->bits[i] = 0;
    m->bits[v / 32] |= 1u << (v % 32);
}
static void iv_set(struct snd_interval *iv, u32 val) {
    iv->min = val; iv->max = val;
    iv->openmin = 0; iv->openmax = 0; iv->integer = 1; iv->empty = 0;
}

static int hw_params_apply(int fd, u32 rate, u32 ch, u32 period, u32 bufs) {
    int i;
    volatile unsigned char *p = (volatile unsigned char *)&hp;
    /* volatile: stops gcc rewriting this loop as a memset call (no libc here) */
    for (i = 0; i < (int)sizeof hp; i++) p[i] = 0;

    /* leave ACCESS/FORMAT/SUBFORMAT wide open (all-ones) so the driver picks
       what the codec actually supports; constrain only the shape we send. */
    for (i = 0; i < 8; i++) {
        hp.masks[P_ACCESS].bits[i] = 0xffffffffu;
        hp.masks[P_FORMAT].bits[i] = 0xffffffffu;
        hp.masks[P_SUBFORMAT].bits[i] = 0xffffffffu;
    }
    /* but do insist on 16-bit signed LE if the driver offers it */
    mask_set(&hp.masks[P_FORMAT], SNDRV_PCM_FORMAT_S16_LE);

    iv_set(&hp.intervals[P_CHANNELS - P_SAMPLE_BITS], ch);
    iv_set(&hp.intervals[P_RATE - P_SAMPLE_BITS], rate);
    iv_set(&hp.intervals[P_PERIOD_SIZE - P_SAMPLE_BITS], period);
    iv_set(&hp.intervals[P_BUFFER_SIZE - P_SAMPLE_BITS], period * bufs);

    return sys_ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, (unsigned long)&hp);
}

/* ------------------------------------------------------------ test signal */
/* Simple integer sine so the speaker can be exercised with no audio file. */
static short tone_buf[PERIOD];
static void fill_tone(short *buf, int frames, int chan, u32 *phase) {
    int i;
    for (i = 0; i < frames; i++) {
        s32 s;
        int c;
        /* triangle-ish wave: cheap and unmistakably audible */
        u32 ph = *phase & 0xffff;
        s = (ph < 0x8000) ? (s32)ph - 0x4000 : 0x4000 - (s32)(ph - 0x8000);
        s = s * 8;                     /* ~ +/-32768 */
        for (c = 0; c < chan; c++) buf[i * chan + c] = (short)s;
        *phase += 0x10000 / 55;        /* ~ 16000/55 = 290 Hz */
    }
}

static int play_frames(int fd, const void *buf, u32 frames) {
    struct snd_xferi x;
    s32 r;
    x.result = 0;
    x.buf = (void *)buf;
    x.frames = frames;
    r = sys_ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, (unsigned long)&x);
    if (r < 0) {
        /* fall back to plain write(): ALSA supports interleaved write for
           playback, in case this kernel lacks the xferi ioctl. */
        u32 bytes = frames * CHANNELS * 2;
        s32 w = sys_write(fd, buf, bytes);
        return (w == (s32)bytes) ? 0 : -1;
    }
    return (x.result < 0) ? -1 : 0;
}

/* ------------------------------------------------------------------ verbs */
static int cmd_tone(int argc, char **argv) {
    int fd, n;
    int secs = (argc >= 3) ? atoi_(argv[2]) : 3;
    u32 phase = 0;
    u32 sent = 0;
    u32 total = (u32)(secs * RATE);

    fd = sys_open(DEV, O_RDWR, 0);
    if (fd < 0) { put("cannot open " DEV "\n"); return 1; }
    n = sys_ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, (unsigned long)&phase);
    if (n == 0) { put("PVERSION -> "); puti((s32)phase); put("\n"); }
    phase = 0;

    put("hw_params(rate="); puti(RATE); put(", ch="); puti(CHANNELS);
    put(", period="); puti(PERIOD); put(") -> ");
    puti(hw_params_apply(fd, RATE, CHANNELS, PERIOD, BUFFERS)); put("\n");

    put("prepare -> "); puti(sys_ioctl(fd, SNDRV_PCM_IOCTL_PREPARE, 0)); put("\n");

    while (sent < total) {
        u32 frames = PERIOD;
        if (sent + frames > total) frames = total - sent;
        fill_tone(tone_buf, (int)frames, CHANNELS, &phase);
        if (play_frames(fd, tone_buf, frames) != 0) { put("write failed\n"); break; }
        sent += frames;
    }
    put("sent "); puti((s32)sent); put(" frames\n");
    put("drain -> "); puti(sys_ioctl(fd, SNDRV_PCM_IOCTL_DRAIN, 0)); put("\n");
    sys_ioctl(fd, SNDRV_PCM_IOCTL_DROP, 0);
    sys_close(fd);
    return 0;
}

/* Talk-back: the same playback path, but reading S16LE from stdin until EOF, so
 * the server can keep one process alive and push decoded G.711 into it. */
static int cmd_stream(void) {
    int fd, n;
    u32 phase = 0;
    static unsigned char buf[PERIOD * CHANNELS * 2];
    s32 got;
    unsigned long total = 0;

    fd = sys_open(DEV, O_RDWR, 0);
    if (fd < 0) { put("cannot open " DEV "\n"); return 1; }
    n = sys_ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, (unsigned long)&phase);
    put("stream: hw_params -> ");
    puti(hw_params_apply(fd, RATE, CHANNELS, PERIOD, BUFFERS)); put("\n");
    puti(sys_ioctl(fd, SNDRV_PCM_IOCTL_PREPARE, 0));
    { int rc = sys_ioctl(fd, SNDRV_PCM_IOCTL_START, 0); put("stream: start -> "); puti(rc); put("\n"); }
    for (;;) {
        got = sys_read(0, buf, sizeof buf);
        if (got <= 0) break;
        {
            u32 frames = (u32)got / (CHANNELS * 2);
            if (frames == 0) continue;
            if (play_frames(fd, buf, frames) != 0) { put("stream: write failed\n"); break; }
            total += got;
        }
    }
    put("stream: end, "); puti((s32)total); put(" bytes\n");
    sys_ioctl(fd, SNDRV_PCM_IOCTL_DRAIN, 0);
    sys_close(fd);
    return 0;
}

static int cmd_play(const char *path) {
    int fd, n;
    u32 phase = 0;
    static unsigned char buf[PERIOD * CHANNELS * 2];
    s32 got;
    unsigned long total = 0;

    fd = sys_open(DEV, O_RDWR, 0);
    if (fd < 0) { put("cannot open " DEV "\n"); return 1; }
    n = sys_ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, (unsigned long)&phase);
    if (n == 0) { put("PVERSION -> "); puti((s32)phase); put("\n"); }

    put("hw_params -> ");
    puti(hw_params_apply(fd, RATE, CHANNELS, PERIOD, BUFFERS)); put("\n");
    put("prepare -> "); puti(sys_ioctl(fd, SNDRV_PCM_IOCTL_PREPARE, 0)); put("\n");

    {
        int src = sys_open(path, O_RDONLY, 0);
        if (src < 0) { put("cannot open "); put(path); put("\n"); sys_close(fd); return 1; }
        for (;;) {
            got = sys_read(src, buf, sizeof buf);
            if (got <= 0) break;
            {
                u32 frames = (u32)got / (CHANNELS * 2);
                if (frames == 0) break;
                if (play_frames(fd, buf, frames) != 0) { put("write failed\n"); break; }
                total += got;
            }
        }
        sys_close(src);
    }
    put("wrote "); puti((s32)total); put(" bytes to the codec\n");
    put("drain -> "); puti(sys_ioctl(fd, SNDRV_PCM_IOCTL_DRAIN, 0)); put("\n");
    sys_ioctl(fd, SNDRV_PCM_IOCTL_DROP, 0);
    sys_close(fd);
    return 0;
}

static int cmd_probe(void) {
    int fd;
    u32 v = 0;
    fd = sys_open(DEV, O_RDWR, 0);
    if (fd < 0) {
        put(DEV " does not open (errno "); puti(fd); put(")\n");
        put("check: does /dev/snd exist? is something else using the card?\n");
        return 1;
    }
    put("opened " DEV "\n");
    if (sys_ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, (unsigned long)&v) == 0) {
        put("PVERSION = "); puti((s32)v); put("\n");
    } else {
        put("PVERSION failed - this is not an ALSA PCM node\n");
    }
    sys_close(fd);
    return 0;
}

extern int real_main(int argc, char **argv);

/*
 * Entry point. MUST be naked: reading sp from an inline asm block inside a
 * normal C function is wrong, because the compiler pushes registers first
 * (`push {r7, lr}`), so sp no longer points at [argc][argv..]. argc then read
 * garbage and every invocation printed usage. Proven from the disassembly on
 * hardware 2026-11-29 (same bug in tools/ptz/ptz_bin.c).
 */
__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "ldr    r0, [sp]        \n\t" /* argc */
        "add    r1, sp, #4      \n\t" /* argv */
        "bl     real_main       \n\t"
        "mov    r7, #248        \n\t" /* __NR_exit_group */
        "svc    #0              \n\t"
        "b      .               \n\t");
}

int real_main(int argc, char **argv) {
    if (argc < 2) {
        put("usage: spk_alsa probe | tone [seconds] | play <file.s16le> | stream\n");
        put("  file must be: "); puti(RATE); put(" Hz, "); puti(CHANNELS);
        put(" ch, signed 16-bit LE\n");
        return 1;
    }
    if (seq(argv[1], "probe")) return cmd_probe();
    if (seq(argv[1], "tone"))  return cmd_tone(argc, argv);
    if (seq(argv[1], "stream")) return cmd_stream();
    if (seq(argv[1], "play")) {
        if (argc < 3) { put("play needs a file\n"); return 1; }
        return cmd_play(argv[2]);
    }
    put("unknown command: "); put(argv[1]); put("\n");
    return 1;
}
