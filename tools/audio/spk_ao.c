/*
 * spk_ao.c - play PCM through Rockchip MPI AO (the vendor app's own path).
 *
 * Why this exists: raw ALSA playback on /dev/snd/pcmC0D0p runs (hw_ptr advances,
 * state RUNNING) but nothing audible comes out, while the SAI loopback proves the
 * data is on the wire. baize_eufy never uses ALSA - it drives RK_MPI_AO_* - so the
 * remaining suspect is the setup AO does and ALSA does not: SetPubAttr + Enable
 * (device level) before the channel is enabled.
 *
 * spk_bin.c stopped at "AO_SendFrame needs a vendor MB_BLK struct we could not
 * recover"; the video work later gave us RK_MPI_MB_CreatePool/GetMB/Handle2VirAddr,
 * which is all SendFrame needs.
 *
 * Input: S16LE, 16 kHz, mono, from a file or stdin. Frames of 1024 samples (2048
 * bytes), i.e. one ALSA period, at 1000 ms send timeout.
 *
 * Build: ./build_ao.sh  (links the device's librockit.so + libc.so.0)
 */

typedef unsigned int u32;
typedef int s32;
typedef unsigned long usize;
typedef unsigned long long u64;

/* --- device MPI types (mirrors tools/video/include/rk_comm_aio.h) --- */
typedef void *MB_BLK;
typedef void *MB_POOL;
#define MB_INVALID_POOLID ((void *)-1)

typedef struct {
    u32 u32Size;
    u32 u32Count;
    u64 u64PhyAddr;
    void *pVirAddr;
    u64 u64BufSize;
    int enRemapMode;
    int enDmaType;
    int bPreAlloc;
    int bNotDelete;
} MB_POOL_CONFIG_S;

typedef struct {
    u32 pMbBlk;
    int enBitWidth;
    int enSoundMode;
    u64 u64TimeStamp;
    u32 u32Seq;
    u32 u32Len;
    int bBypassMbBlk;
    s32 s32SampleRate;
} AUDIO_FRAME_S;

#define AUDIO_BIT_WIDTH_16 1
#define AUDIO_SOUND_MODE_MONO 0
#define AUDIO_SAMPLE_RATE_16000 16000

typedef struct {
    u32 channels;
    u32 sampleRate;
    int bitWidth;
} AIO_SOUND_CARD;

typedef struct {
    AIO_SOUND_CARD soundCard;
    int enSamplerate;
    int enBitwidth;
    int enSoundmode;
    u32 u32EXFlag;
    u32 u32FrmNum;
    u32 u32PtNumPerFrm;
    u32 u32ChnCnt;
    unsigned char u8CardName[64];
} AIO_ATTR_S;

typedef struct {
    int enChnAttr; /* 2 = AUDIO_CHN_ATTR_RATE */
    union {
        s32 s32Ppm;
        u32 u32SampleRate;
    };
} AO_CHN_ATTR_S;

/* --- librockit (resolved by ld-uClibc at load time) --- */
extern int RK_MPI_SYS_Init(void);
extern int RK_MPI_SYS_Exit(void);
extern int RK_MPI_AO_SetPubAttr(int dev, const AIO_ATTR_S *attr);
extern int RK_MPI_AO_Enable(int dev);
extern int RK_MPI_AO_Disable(int dev);
extern int RK_MPI_AO_EnableChn(int dev, int chn);
extern int RK_MPI_AO_DisableChn(int dev, int chn);
extern int RK_MPI_AO_SetChnAttr(int dev, int chn, const AO_CHN_ATTR_S *attr);
extern int RK_MPI_AO_SetVolume(int dev, int vol);
extern int RK_MPI_AO_SetMute(int dev, int enable, const void *fade);
extern int RK_MPI_AO_ClearChnBuf(int dev, int chn);
extern int RK_MPI_AO_WaitEos(int dev, int chn, int ms);
extern int RK_MPI_AO_SendFrame(int dev, int chn, const AUDIO_FRAME_S *frame, int ms);
typedef void (*MB_FREE_CB)(void *);
typedef struct {
    unsigned char *pu8VirAddr;
    u64 u64PhyAddr;
    s32 s32Fd;
    u64 u64Size;
    MB_FREE_CB pFreeCB;
    void *pOpaque;
} MB_EXT_CONFIG_S;

extern int RK_MPI_SYS_CreateMB(MB_BLK *pBlk, MB_EXT_CONFIG_S *cfg);
extern int RK_MPI_SYS_Free(MB_BLK blk);
extern MB_POOL RK_MPI_MB_CreatePool(MB_POOL_CONFIG_S *cfg);
extern MB_BLK RK_MPI_MB_GetMB(MB_POOL pool, u64 size, int block);
extern int RK_MPI_MB_ReleaseMB(MB_BLK mb);
extern void *RK_MPI_MB_Handle2VirAddr(MB_BLK mb);

/* --- raw syscalls / output (no stdio: _start bypasses __uClibc_main) --- */
static inline s32 sys_write(s32 fd, const void *b, u32 n) {
    register s32 r0 __asm__("r0") = fd;
    register const void *r1 __asm__("r1") = b;
    register u32 r2 __asm__("r2") = n;
    register s32 r7 __asm__("r7") = 4;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_open(const char *p, s32 fl, s32 mode) {
    register s32 r0 __asm__("r0") = (s32)p;
    register s32 r1 __asm__("r1") = fl;
    register s32 r2 __asm__("r2") = mode;
    register s32 r7 __asm__("r7") = 5;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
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
static inline s32 sys_close(s32 fd) {
    register s32 r0 __asm__("r0") = fd;
    register s32 r7 __asm__("r7") = 6;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return r0;
}
static void exit_now(s32 code) {
    register s32 r0 __asm__("r0") = code;
    register s32 r7 __asm__("r7") = 248;
    __asm__ volatile("svc 0" : : "r"(r0), "r"(r7) : "memory");
    __builtin_unreachable();
}
static void put(const char *s) {
    u32 n = 0;
    while (s[n]) n++;
    sys_write(1, s, n);
}
static u32 div10_(u32 n) {
    unsigned long long p = (unsigned long long)n * 0xCCCCCCCDULL;
    return (u32)(p >> 35);
}
static void puti(s32 v) {
    char b[12];
    int i = 11;
    u32 u, q, r;
    b[i--] = 0;
    u = (v < 0) ? (u32)(-v) : (u32)v;
    if (u == 0) b[i--] = '0';
    while (u > 0) { q = div10_(u); r = u - q * 10; b[i--] = (char)('0' + r); u = q; }
    if (v < 0) b[i--] = '-';
    put(&b[i + 1]);
}
static void report(const char *what, int rc) {
    put(what); put(" -> "); puti(rc); put("\n");
}
static void copy_(void *d, const void *s, u32 n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--) *dp++ = *sp++;
}
static void zero_(void *d, u32 n) {
    unsigned char *dp = d;
    while (n--) *dp++ = 0;
}
static u32 slit_(char *d, const char *s, u32 max) {
    u32 i = 0;
    while (s[i] && i + 1 < max) { d[i] = s[i]; i++; }
    d[i] = 0;
    return i;
}

#define FRAME_SAMPLES 1024
static int g_rate = 16000;
static int g_ch = 2;
static int g_timeout = 1000;
#define FRAME_BYTES (FRAME_SAMPLES * 2)

static int seq_(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int atoi_(const char *s) {
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

int real_main(int argc, char **argv) {
    int fd = 0;
    int rc;
    MB_POOL pool;
    MB_POOL_CONFIG_S cfg;
    AIO_ATTR_S attr;
    AO_CHN_ATTR_S chn;
    unsigned long total = 0;
    int frames = 0;

    report("SYS_Init", RK_MPI_SYS_Init());

    zero_(&attr, sizeof attr);
    attr.soundCard.channels = 1;
    attr.soundCard.sampleRate = 16000;
    attr.soundCard.bitWidth = AUDIO_BIT_WIDTH_16;
    attr.enSamplerate = AUDIO_SAMPLE_RATE_16000;
    attr.enBitwidth = AUDIO_BIT_WIDTH_16;
    attr.enSoundmode = AUDIO_SOUND_MODE_MONO;
    attr.u32FrmNum = 4;
    attr.u32PtNumPerFrm = FRAME_SAMPLES;
    /* Recovered from baize_eufy (0x20ef80-0x20f018): the vendor builds
       AIO_ATTR_S with channels=2, soundCard.bitWidth = bytes-1, enSamplerate =
       soundCard.sampleRate = its configured rate, enSoundmode = channels-1,
       u32FrmNum=4, u32PtNumPerFrm=1024, u32ChnCnt=2 - and it never calls
       AO_SetChnAttr. argv: [file] [rate] [channels] */
    {
        int rate = (argc >= 3) ? atoi_(argv[2]) : 16000;
        int ch = (argc >= 4) ? atoi_(argv[3]) : 2;
        if (ch < 1) ch = 1;
        if (ch > 2) ch = 2;
        g_rate = rate;
        g_ch = ch;
        attr.soundCard.channels = (u32)ch;
        attr.soundCard.sampleRate = (u32)rate;
        attr.enSamplerate = rate;
        attr.enSoundmode = ch - 1; /* mono=0, stereo=1 */
        attr.u32ChnCnt = (u32)ch;
        /* The vendor's u8CardName is the literal "hw:0,0" (recovered from
           baize_eufy at 0x20efb8: snprintf(dst, 63, "%s", "hw:0,0")), not the DT
           card name - MPI opens the PCM by that string. */
        slit_((char *)attr.u8CardName, (argc >= 5) ? argv[4] : "hw:0,0",
              sizeof attr.u8CardName);
        if (argc >= 6) g_timeout = atoi_(argv[5]);
        put("rate="); puti(rate); put(" ch="); puti(ch);
        put(" timeout="); puti(g_timeout);
        put(" card="); put((const char *)attr.u8CardName); put("\n");
    }
    put("card=\"");
    put((const char *)attr.u8CardName);
    put("\" chnCnt=");
    puti((s32)attr.u32ChnCnt);
    put(" frmNum=");
    puti((s32)attr.u32FrmNum);
    put("\n");

    rc = RK_MPI_AO_SetPubAttr(0, &attr);
    report("AO_SetPubAttr", rc);
    if (rc != 0) return 1;
    report("AO_Enable", RK_MPI_AO_Enable(0));

    zero_(&chn, sizeof chn);
    chn.enChnAttr = 2; /* AUDIO_CHN_ATTR_RATE */
    chn.u32SampleRate = 16000;
    /* The vendor never calls AO_SetChnAttr; calling it was likely part of why
       EnableChn returned -1. */
    report("(skipped) AO_SetChnAttr", 0);
    report("AO_SetVolume(0,90)", RK_MPI_AO_SetVolume(0, 90));
    report("AO_SetMute(0,0)", RK_MPI_AO_SetMute(0, 0, 0));

    rc = RK_MPI_AO_EnableChn(0, 0);
    report("AO_EnableChn", rc);
    if (rc != 0) return 1;

    if (argc < 2 || seq_(argv[1], "-")) {
        fd = 0; /* stdin: the reliable path in this binary */
        put("input: stdin\n");
    } else {
        fd = sys_open(argv[1], 0, 0);
        if (fd < 0) {
            /* SYS_Init can clobber an fd opened before it, so retry once here */
            put("cannot open "); put(argv[1]); put("\n"); return 1;
        }
        put("input fd="); puti(fd); put("\n");
    }

    zero_(&cfg, sizeof cfg);
    cfg.u32Size = FRAME_SAMPLES * 2 * g_ch;
    cfg.u32Count = 8;
    cfg.enDmaType = 1; /* MB_DMA_TYPE_CMA, same as the video path */
    cfg.bPreAlloc = 1;
    pool = RK_MPI_MB_CreatePool(&cfg);
    if (pool == MB_INVALID_POOLID) { put("MB_CreatePool failed\n"); return 1; }
    put("MB pool ok\n");

    for (;;) {
        unsigned char mono[FRAME_SAMPLES * 2];
        unsigned char pcm[FRAME_SAMPLES * 2 * 2];
        s32 n = sys_read(fd, mono, sizeof mono);
        if (frames == 0) { put("first read -> "); puti(n); put("\n"); }
        AUDIO_FRAME_S f;
        MB_BLK mb;
        void *v;
        if (n <= 0) break;
        if (n < (s32)sizeof mono) zero_(mono + n, (u32)(sizeof mono - (u32)n));
        {
            int i;
            if (g_ch == 2) {
                for (i = 0; i < FRAME_SAMPLES; i++) {
                    pcm[i * 4 + 0] = mono[i * 2 + 0];
                    pcm[i * 4 + 1] = mono[i * 2 + 1];
                    pcm[i * 4 + 2] = mono[i * 2 + 0];
                    pcm[i * 4 + 3] = mono[i * 2 + 1];
                }
            } else {
                for (i = 0; i < FRAME_SAMPLES * 2; i++) pcm[i] = mono[i];
            }
        }

        {
            MB_EXT_CONFIG_S ecfg;
            zero_(&ecfg, sizeof ecfg);
            ecfg.u64Size = (u64)(FRAME_SAMPLES * 2 * g_ch);
            mb = 0;
            rc = RK_MPI_SYS_CreateMB(&mb, &ecfg);
            if (rc != 0 || !mb) {
                put("SYS_CreateMB -> "); puti(rc); put("\n"); break;
            }
        }
        v = RK_MPI_MB_Handle2VirAddr(mb);
        if (!v) { put("Handle2VirAddr failed\n"); RK_MPI_MB_ReleaseMB(mb); break; }
        copy_(v, pcm, (u32)(FRAME_SAMPLES * 2 * g_ch));

        zero_(&f, sizeof f);
        f.pMbBlk = (u32)mb;
        f.enBitWidth = AUDIO_BIT_WIDTH_16;
        f.enSoundMode = AUDIO_SOUND_MODE_MONO;
        f.u32Len = FRAME_SAMPLES;
        f.enSoundMode = (g_ch == 2) ? 1 : 0;
        f.s32SampleRate = g_rate;
        f.bBypassMbBlk = 0;
        /* argv[5] = send timeout in ms (default 1000). 0 = non-blocking, which
           is what tells us whether the AO channel is draining at all. */
        rc = RK_MPI_AO_SendFrame(0, 0, &f, g_timeout);
        RK_MPI_SYS_Free(mb);
        if (rc != 0) {
            put("SendFrame -> "); puti(rc); put(" after "); puti(frames); put(" frames\n");
            if (frames == 0) break;   /* first frame refused: nothing will work */
            break;
        }
        frames++;
        total += (unsigned long)n;
    }

    put("sent "); puti(frames); put(" frames, "); puti((s32)total); put(" bytes\n");
    report("AO_WaitEos", RK_MPI_AO_WaitEos(0, 0, 2000));
    report("AO_ClearChnBuf", RK_MPI_AO_ClearChnBuf(0, 0));
    report("AO_DisableChn", RK_MPI_AO_DisableChn(0, 0));
    report("AO_Disable", RK_MPI_AO_Disable(0));
    if (fd > 0) sys_close(fd);
    return 0;
}

/* argv from /proc/self/cmdline: in this dynamically-linked binary the stack the
 * loader hands to _start does not carry argc/argv the way a static binary does -
 * every run saw argc=1 and silently used defaults, which is why the attribute
 * sweep "did nothing". Reading the kernel's copy is immune to that. */
static char cmdbuf[512];
static char *args[16];
static int argn;

static void read_cmdline(void) {
    s32 fd = sys_open("/proc/self/cmdline", 0, 0);
    s32 n, i;
    int a = 0;
    if (fd < 0)
        return;
    n = sys_read(fd, cmdbuf, (u32)sizeof cmdbuf - 1);
    sys_close(fd);
    if (n <= 0)
        return;
    cmdbuf[n] = 0;
    i = 0;
    while (i < n && a < 16) {
        args[a++] = &cmdbuf[i];
        while (i < n && cmdbuf[i])
            i++;
        i++;
    }
    argn = a;
}

extern int real_main(int argc, char **argv);

void _start(void) {
    read_cmdline();
    exit_now(real_main(argn, args));
}
