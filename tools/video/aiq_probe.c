/*
 * aiq_probe.c - run Rockchip's 3A engine (AE/AWB/AF) from our own process.
 *
 * Why: `librkaiq` runs inside baize_eufy. Kill the app and the ISP keeps
 * emitting frames, but nothing controls exposure or frame rate: measured on
 * hardware, the image is flat dark (luma mean 32, range 31..36) and only ~0.1
 * to 0.4 fps, while a torch in frame still pushes max luma to 235 - so the
 * sensor works, the 3A loop is just missing. This tool starts AIQ standalone.
 *
 * That is also Rockchip's own design: the shipped `rkaiq_3A_server` is a
 * separate process talking to the ISP through the kernel driver, so AIQ and the
 * V4L2 capture can live in different processes.
 *
 * API used (declared by hand; the AIQ headers are a deep #include tree and this
 * build has no libc headers at all - signatures copied from the rv1106
 * rk_aiq_user_api2_sysctl.h):
 *
 *   rk_aiq_sys_ctx_t *rk_aiq_uapi2_sysctl_init(const char *sns_ent_name,
 *                                              const char *iq_file_dir,
 *                                              rk_aiq_error_cb, rk_aiq_metas_cb);
 *   XCamReturn rk_aiq_uapi2_sysctl_prepare(const rk_aiq_sys_ctx_t *ctx,
 *                                          uint32_t w, uint32_t h, mode);
 *   XCamReturn rk_aiq_uapi2_sysctl_start(const rk_aiq_sys_ctx_t *ctx);
 *   XCamReturn rk_aiq_uapi2_sysctl_stop(const rk_aiq_sys_ctx_t *ctx, bool keep);
 *   void       rk_aiq_uapi2_sysctl_deinit(rk_aiq_sys_ctx_t *ctx);
 *
 * The device ships exactly one tuning file, /home/os03b10_default_default.bin,
 * which matches AIQ's <sensor>_<scenario>_<mode>.bin naming, hence iq dir
 * "/home" and sensor "os03b10".
 *
 * Usage: aiq_probe [seconds] [sensor] [iqdir]      default: 30 os03b10 /home
 */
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

static void put(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    sys3(4, 1, (s32)s, (s32)n);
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

static void puthex(u32 v)
{
    char b[12];
    int i = 11;
    b[i] = 0;
    for (;;) {
        u32 d = v & 0xf;
        b[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
        if (!v)
            break;
    }
    put("0x");
    put(&b[i]);
}

static void sleep_s(int s)
{
    long ts[2];
    ts[0] = s;
    ts[1] = 0;
    sys3(162, (s32)ts, 0, 0);
}

/* ---- AIQ --------------------------------------------------------------- */
typedef struct rk_aiq_sys_ctx_s rk_aiq_sys_ctx_t;
typedef int XCamReturn;

/* Non-NULL callbacks: AIQ invokes the error callback on its error paths, so a
 * NULL here turns "sensor not found" into a SIGSEGV instead of a message. */
static void aiq_err_cb(void) { put("aiq: ERROR callback from AIQ\n"); }
static void aiq_metas_cb(void) { }

extern rk_aiq_sys_ctx_t *rk_aiq_uapi2_sysctl_init(const char *sns_ent_name,
                                                  const char *iq_file_dir,
                                                  void *err_cb, void *metas_cb);
extern XCamReturn rk_aiq_uapi2_sysctl_prepare(const rk_aiq_sys_ctx_t *ctx,
                                              u32 width, u32 height, int mode);
extern XCamReturn rk_aiq_uapi2_sysctl_start(const rk_aiq_sys_ctx_t *ctx);
extern XCamReturn rk_aiq_uapi2_sysctl_stop(const rk_aiq_sys_ctx_t *ctx, int keep);
extern void rk_aiq_uapi2_sysctl_deinit(rk_aiq_sys_ctx_t *ctx);

#define AIQ_MODE_NORMAL 0
#define W 2304
#define H 1296

/* Proper libc start-up. A freestanding `_start` that jumps straight to our code
 * works for librockit, but librkaiq is C++ with static initialisers and reached
 * a SIGSEGV on the very first call. uClibc's __uClibc_main runs the
 * process/TLS/ctor setup that a bare entry point skips. */
extern int __uClibc_main(int (*main)(int, char **, char **), int argc,
                             char **argv, void (*init)(void), void (*fini)(void),
                             void (*rtld_fini)(void), void *stack_end);

int real_main(int argc, char **argv, char **envp)
{
    const char *sensor = (argc >= 3) ? argv[2] : "os03b10";
    const char *iqdir = (argc >= 4) ? argv[3] : "/home";
    int secs = 30;
    (void)envp;
    rk_aiq_sys_ctx_t *ctx;
    XCamReturn rc;

    if (argc >= 2 && argv[1][0] >= '1' && argv[1][0] <= '9')
        secs = (argv[1][0] - '0') * ((argv[1][1] >= '0' && argv[1][1] <= '9') ? 10 : 1);

    put("aiq: init sensor=");
    put(sensor);
    put(" iqdir=");
    put(iqdir);
    put("\n");

    ctx = rk_aiq_uapi2_sysctl_init(sensor, iqdir, (void *)aiq_err_cb,
                                   (void *)aiq_metas_cb);
    put("aiq: sysctl_init -> ");
    puthex((u32)ctx);
    put("\n");
    if (ctx == 0) {
        put("aiq: init failed (wrong sensor entity name, or no tuning file for it)\n");
        return 1;
    }

    rc = rk_aiq_uapi2_sysctl_prepare(ctx, W, H, AIQ_MODE_NORMAL);
    put("aiq: prepare rc=");
    puti(rc);
    put("\n");

    rc = rk_aiq_uapi2_sysctl_start(ctx);
    put("aiq: start rc=");
    puti(rc);
    put("\n");

    if (rc == 0) {
        put("aiq: running ");
        puti(secs);
        put("s (AE needs a couple of seconds to converge)\n");
        sleep_s(secs);
        rc = rk_aiq_uapi2_sysctl_stop(ctx, 0);
        put("aiq: stop rc=");
        puti(rc);
        put("\n");
    }

    rk_aiq_uapi2_sysctl_deinit(ctx);
    put("aiq: done\n");

    /* Do not return through __uClibc_main's exit path: AIQ leaves worker threads
     * and pool objects behind, and the process faults in exit handlers after a
     * successful stop+deinit (observed: "Segmentation fault" with everything
     * already torn down). exit_group drops the process immediately, which is
     * the right semantics for a tool like this. */
    sys3(248 /* __NR_exit_group */, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(
    ".text\n"
    ".global _start\n"
    ".type _start, %function\n"
    "_start:\n"
    "  ldr r0, =real_main\n"
    "  ldr r1, [sp]\n"          /* argc  */
    "  add r2, sp, #4\n"        /* argv  */
    "  mov r3, #0\n"            /* init  */
    "  mov r4, #0\n"            /* fini  */
    "  mov r5, #0\n"            /* rtld_fini */
    "  mov r6, sp\n"            /* stack_end */
    "  bl __uClibc_main\n"
    "  b .\n"
    ".size _start, .-_start\n");
