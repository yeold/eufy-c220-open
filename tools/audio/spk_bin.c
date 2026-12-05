/*
 * spk_bin - control the eufy C220 speaker through Rockchip MPI, without the app.
 *
 * Unlike ptz_bin (zero dependencies), this MUST link librockit.so: the audio
 * codec is driven through Rockchip MPI and MPI is not a syscall.
 *
 * Build strategy (see build.sh):
 *   link the DEVICE's own librockit.so with -nostdlib -nostartfiles and
 *   --dynamic-linker=/lib/ld-uClibc.so.0. Result: INTERP points at the uClibc
 *   loader that exists on the camera, NEEDED lists librockit.so + libc.so.0
 *   which also exist there. Works from a glibc-only host with no uClibc
 *   toolchain and no uClibc headers.
 *
 * We deliberately do NOT call uClibc stdio: our _start does not run
 * __uClibc_main, so stdio/locale init cannot be assumed. All output goes
 * through raw write(2). libc.so.0 still gets loaded (librockit needs it) and
 * the dynamic loader initialises it normally.
 *
 * MPI prototypes recovered from baize_eufy call sites:
 *   RK_MPI_SYS_Init(void)
 *   RK_MPI_AO_SetVolume(chn, vol)          @0x20f22c
 *   RK_MPI_AO_GetVolume(chn, *vol)         (exported, not called by the app)
 *   RK_MPI_AO_SetMute(chn, enable, attr)   @0x20f2dc, attr passed as 0
 *   RK_MPI_AO_EnableChn(chn)               @0x20f844
 *   RK_MPI_AO_DisableChn(chn)              @0x20f89c
 *   RK_MPI_AO_ClearChnBuf(chn, all)        @0x204db4, (1, 1)
 *
 * Audio path (kernel DTB): /acodec-sound is a simple-audio-card named
 * "rv1103b-acodec", format i2s, mclk-fs 256, codec rockchip,rv1103b-codec at
 * acodec@20e20000. The ALSA card appears as hw:0,0.
 */

typedef unsigned int u32;
typedef int s32;
typedef unsigned long usize;

/* ---- librockit.so (resolved at load time by ld-uClibc) ---- */
extern int RK_MPI_SYS_Init(void);
extern int RK_MPI_AO_SetVolume(int chn, int vol);
extern int RK_MPI_AO_GetVolume(int chn, int *vol);
extern int RK_MPI_AO_SetMute(int chn, int enable, void *attr);
extern int RK_MPI_AO_EnableChn(int chn);
extern int RK_MPI_AO_DisableChn(int chn);
extern int RK_MPI_AO_ClearChnBuf(int chn, int all);

/* ---- raw syscalls: no libc call dependency ---- */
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

/* ---- output helpers (no stdio) ---- */
#define O_RDONLY 0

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
static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int atoi_(const char *s) {
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static void report(const char *what, int rc) {
    put(what); put(" -> "); puti(rc); put("\n");
}

static int cmd_init(void) { report("SYS_Init", RK_MPI_SYS_Init()); return 0; }

static int cmd_vol(int argc, char **argv) {
    int vol = (argc >= 3) ? atoi_(argv[2]) : 80;
    int cur = -1;
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    report("AO_SetVolume(0)", RK_MPI_AO_SetVolume(0, vol));
    if (RK_MPI_AO_GetVolume(0, &cur) == 0) {
        put("AO_GetVolume -> "); puti(cur); put("\n");
    }
    return 0;
}

static int cmd_mute(int argc, char **argv) {
    int on = (argc >= 3) ? (atoi_(argv[2]) ? 1 : 0) : 1;
    report("AO_SetMute(0)", RK_MPI_AO_SetMute(0, on, (void *)0));
    return 0;
}

static int cmd_off(void) {
    report("AO_ClearChnBuf(0)", RK_MPI_AO_ClearChnBuf(0, 1));
    report("AO_DisableChn(0)", RK_MPI_AO_DisableChn(0));
    report("AO_SetMute(0,1)", RK_MPI_AO_SetMute(0, 1, (void *)0));
    return 0;
}

static int cmd_play(const char *path) {
    int fd, rc;
    unsigned char buf[4096];
    long n;
    unsigned long total = 0;

    fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) { put("cannot open "); put(path); put("\n"); return 1; }

    report("SYS_Init", RK_MPI_SYS_Init());
    report("AO_SetVolume(0,80)", RK_MPI_AO_SetVolume(0, 80));
    rc = RK_MPI_AO_EnableChn(0);
    report("AO_EnableChn(0)", rc);
    if (rc != 0) { sys_close(fd); return 1; }

    /* Measured, not played: see README "unfinished" for why AO_SendFrame needs
       a vendor MB_BLK struct we could not recover. */
    while ((n = sys_read(fd, buf, sizeof buf)) > 0) total += (unsigned long)n;
    put("read "); puti((s32)total); put(" bytes of raw PCM from ");
    put(path); put("\n");

    report("AO_ClearChnBuf(0)", RK_MPI_AO_ClearChnBuf(0, 1));
    report("AO_DisableChn(0)", RK_MPI_AO_DisableChn(0));
    sys_close(fd);
    return 0;
}

extern int real_main(int argc, char **argv);

void _start(void) {
    int argc;
    char **argv;
    __asm__ volatile("mov %0, sp" : "=r"(argv));
    argc = (int)*(s32 *)argv;
    argv = (char **)((u32 *)argv + 1);
    exit_now(real_main(argc, argv));
}

int real_main(int argc, char **argv) {
    if (argc < 2) {
        put("usage: spk_bin init | vol <0-100> | mute <0|1> | off | play <f.pcm>\n");
        return 1;
    }
    if (seq(argv[1], "init")) return cmd_init();
    if (seq(argv[1], "vol"))  return cmd_vol(argc, argv);
    if (seq(argv[1], "mute")) return cmd_mute(argc, argv);
    if (seq(argv[1], "off"))  return cmd_off();
    if (seq(argv[1], "play")) {
        if (argc < 3) { put("play needs a file\n"); return 1; }
        return cmd_play(argv[2]);
    }
    put("unknown command: "); put(argv[1]); put("\n");
    return 1;
}
