/*
 * vid_probe.c - one process that owns the whole path: AIQ (3A) + V4L2 capture
 *               + RK MPI VENC (H.264 Annex-B out).
 *
 * Why: everything in the pipeline was proven separately (aiq_probe, v4l2_probe,
 * venc_probe, see own-stack-plan.md), but a camera needs them in one process and
 * nobody had shown that they coexist. In particular:
 *   - AIQ prepare/start must happen before the ISP delivers usable frames;
 *   - /dev/mpi/venc is a separate node from /dev/video7, so capture and encode
 *     never argue over the same buffer;
 *   - the only glue is a copy of each NV12 frame into an MPI media buffer, since
 *     librockit on this device exports no RK_MPI_MB_CreateMB/MB_ImportBuffer to
 *     wrap a V4L2 mmap as an MB_BLK (checked: 20 exported RK_MPI_MB_* symbols,
 *     none of them import one).
 *
 * CMA budget is the thing to watch: the board has 19456 kB total and the vendor
 * app holds all of it, so this must run with baize_eufy dead. At 2304x1296 one
 * NV12 frame is 4.4 MB, so 3 capture buffers + 3 pool blocks + the encoder's
 * own ring buffer does not fit; at 1280x720 (~1.4 MB each) it does. Run the
 * small size first, read the CmaFree lines, and only then try native.
 *
 * Usage on the device:
 *   vid_probe [outfile] [frames] [WxH]
 *   default: /mnt/sdcard/vid.h264 30 1280x720
 *
 * Success looks like: "frames encoded: N" with N == frames, a non-empty file
 * whose first bytes are 00 00 00 01 67, and ffprobe naming the codec on the host.
 */
#include <stddef.h>
#include "rk_common.h"
#include "rk_comm_video.h"
#include "rk_comm_venc.h"
#include "rk_comm_rc.h"
#include "rk_comm_mb.h"
#include "rk_errno.h"
#include "ts_mux.c"
#include "dn_logic.h"

typedef int s32;
typedef unsigned int u32;
typedef unsigned long ulong;

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}
/* argv[8] "r": rotate the frame 180 degrees. The assembled camera hangs upside
 * down and this board's V4L2/ISP path exposes no usable flip control
 * (librkaiq exports rk_aiq_uapi2_setMirrorFlip, but it drives the BTNR block and
 * its signature is not in the headers we have), so the rotation happens while the
 * frame is copied into the encoder buffer: no extra allocation, and everything
 * downstream - RTSP, recordings, snapshots - is already the right way up. */
static int g_rot180;
static void rot180_nv12(unsigned char *dst, const unsigned char *src, u32 w, u32 h, u32 stride)
{
    u32 y, x;
    const unsigned char *ypl = src;
    const unsigned char *uv = src + stride * h;
    unsigned char *dy = dst;
    unsigned char *duv = dst + stride * h;
    for (y = 0; y < h; y++) {
        const unsigned char *s = ypl + (h - 1 - y) * stride;
        unsigned char *d = dy + y * stride;
        for (x = 0; x < w; x++)
            d[x] = s[w - 1 - x];
    }
    for (y = 0; y < h / 2; y++) {
        const unsigned char *s = uv + (h / 2 - 1 - y) * stride;
        unsigned char *d = duv + y * stride;
        for (x = 0; x + 1 < w; x += 2) {
            d[x] = s[w - 2 - x];     /* U of the mirrored pair, unchanged */
            d[x + 1] = s[w - 1 - x]; /* V */
        }
    }
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}

/* ---- syscalls ---------------------------------------------------------- */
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

/* ---- output ------------------------------------------------------------ */
static void put(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    sys3(4, 1, (s32)s, (s32)n);
}
static void puti(s32 v)
{
    char b[13];
    int i = 12;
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
static void putcc(u32 f)
{
    char b[5];
    b[0] = (char)f;
    b[1] = (char)(f >> 8);
    b[2] = (char)(f >> 16);
    b[3] = (char)(f >> 24);
    b[4] = 0;
    put(b);
}
static void rc_line(const char *l, s32 rc)
{
    put(l);
    put(" rc=");
    puti(rc);
    put(" ");
    puthex((u32)rc);
    put("\n");
}
static void sleep_ms(int ms)
{
    long ts[2];
    if (ms <= 0)
        return;
    ts[0] = ms / 1000;
    ts[1] = (ms % 1000) * 1000000L;
    sys3(162, (s32)ts, 0, 0);
}

/* Monotonic milliseconds. This matters for the encoder: VIDEO_FRAME_S.u32TimeRef
 * is a timestamp in ms, and rate control uses it to decide whether an incoming
 * frame is due. Sending a frame every ~40 ms while the time reference advances
 * by 1 per frame looks like 1000 fps to the RC, and it then drops everything
 * after the first frame (measured: pack present, len==offset, zero bytes). */
#define NR_clock_gettime 263
#define CLOCK_MONOTONIC  1
static u32 ms_now(void)
{
    long ts[2];
    ts[0] = 0;
    ts[1] = 0;
    sys3(NR_clock_gettime, CLOCK_MONOTONIC, (s32)ts, 0);
    return (u32)ts[0] * 1000u + (u32)(ts[1] / 1000000L);
}

/* 32-bit unsigned divide: a -nostdlib build has no libgcc, so `/` on u32 pulls
 * in __aeabi_uidiv and fails to link (same trap as tools/ptz, v4l2_probe). */
static u32 udiv(u32 n, u32 d)
{
    u32 q = 0, r = 0;
    int i;
    if (d == 0)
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

/* CmaFree straight out of /proc/meminfo: the number that decides whether the
 * next CreatePool will work, and the cheapest way to see it from the camera. */
static void cma_line(const char *tag)
{
    char buf[2048];
    int fd, n, i;
    put("cma ");
    put(tag);
    put(": ");
    fd = sys3(5 /* open */, (s32)"/proc/meminfo", 0, 0);
    if (fd < 0) {
        put("(open failed)\n");
        return;
    }
    n = sys3(3 /* read */, fd, (s32)buf, (s32)sizeof(buf) - 1);
    sys3(6, fd, 0, 0);
    if (n <= 0) {
        put("(read failed)\n");
        return;
    }
    /* walk line by line: "CmaTotal: 19456 kB" -> print "CmaTotal=19456" */
    i = 0;
    while (i < n) {
        int ls = i, le = i;
        while (le < n && buf[le] != '\n')
            le++;
        if (le - ls > 4 && buf[ls] == 'C' && buf[ls + 1] == 'm' && buf[ls + 2] == 'a') {
            char name[32];
            char val[16];
            int nl = 0, k;
            for (k = ls; k < le && buf[k] != ':' && nl < 31; k++)
                name[nl++] = buf[k];
            name[nl] = 0;
            if (k < le && buf[k] == ':')
                k++;
            while (k < le && buf[k] == ' ')
                k++;
            {
                int vl = 0;
                while (k < le && buf[k] != ' ' && vl < 15)
                    val[vl++] = buf[k++];
                val[vl] = 0;
            }
            put(name);
            put("=");
            put(val);
            put(" ");
        }
        i = le + 1;
    }
    put("\n");
}

/* ---- V4L2 ABI (hand-declared, 32-bit; see v4l2_probe.c) ----------------- */
#define BUF_CAPTURE_MPLANE 9
#define MEMORY_MMAP        1
#define FIELD_NONE         1
#define FMT_NV12           0x3231564e
#define NPLANES            1
#define NBUFS_MAX          6

#define IOC(dir, type, nr, size)                                             \
    ((unsigned long)(((dir) << 30) | ((size) << 16) | ((type) << 8) | (nr)))
#define IOWR(nr, size) IOC(3, 'V', nr, size)
#define IOR_(nr, size) IOC(2, 'V', nr, size)

struct timeval_abi {
    long tv_sec;
    long tv_usec;
};
struct v4l2_timecode {
    u32 type, flags;
    unsigned char frames, seconds, minutes, hours;
    unsigned char userbits[4];
};
struct v4l2_plane {
    u32 bytesused;
    u32 length;
    union {
        u32 mem_offset;
        ulong userptr;
        s32 fd;
    } m;
    u32 data_offset;
    u32 reserved[11];
};
struct v4l2_buffer {
    u32 index, type, bytesused, flags, field;
    struct timeval_abi timestamp;
    struct v4l2_timecode timecode;
    u32 sequence, memory;
    union {
        u32 offset;
        ulong userptr;
        struct v4l2_plane *planes;
        s32 fd;
    } m;
    u32 length;
    u32 reserved2;
    union {
        s32 request_fd;
        u32 reserved;
    } req;
};
struct v4l2_plane_pix_format {
    u32 sizeimage;
    u32 bytesperline;
    u32 reserved[3]; /* 6 x u16, same 12 bytes */
} __attribute__((packed));
struct v4l2_pix_format_mplane {
    u32 width, height, pixelformat, field, colorspace;
    struct v4l2_plane_pix_format plane_fmt[8];
    unsigned char num_planes;
    unsigned char flags;
    unsigned char ycbcr_enc;
    unsigned char quantization;
    unsigned char xfer_func;
    unsigned char reserved[7];
} __attribute__((packed));
struct v4l2_format {
    u32 type;
    union {
        struct v4l2_pix_format_mplane pix_mp;
        unsigned char raw_data[200];
    } fmt;
};
struct v4l2_requestbuffers {
    u32 count, type, memory, capabilities;
    unsigned char flags;
    unsigned char reserved[3];
};
struct v4l2_capability {
    unsigned char driver[16], card[32], bus_info[32];
    u32 version, capabilities, device_caps, reserved[3];
};

/* ---- AIQ (declared by hand; see aiq_probe.c) --------------------------- */
typedef struct rk_aiq_sys_ctx_s rk_aiq_sys_ctx_t;
typedef int XCamReturn;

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

/* ---- MPI bits we use (declared here: rk_mpi_*.h pull in <stdio.h>) ------ */
extern int RK_MPI_SYS_Init(void);
extern int RK_MPI_SYS_Exit(void);
extern int RK_MPI_VENC_CreateChn(int chn, const VENC_CHN_ATTR_S *attr);
extern int RK_MPI_VENC_StartRecvFrame(int chn, const VENC_RECV_PIC_PARAM_S *p);
extern int RK_MPI_VENC_SendFrame(int chn, const VIDEO_FRAME_INFO_S *f, int ms);
extern int RK_MPI_VENC_GetStream(int chn, VENC_STREAM_S *s, int ms);
extern int RK_MPI_VENC_ReleaseStream(int chn, VENC_STREAM_S *s);
extern int RK_MPI_VENC_DestroyChn(int chn);
extern MB_POOL RK_MPI_MB_CreatePool(MB_POOL_CONFIG_S *cfg);
extern MB_BLK RK_MPI_MB_GetMB(MB_POOL pool, RK_U64 size, RK_BOOL block);
extern int RK_MPI_MB_ReleaseMB(MB_BLK mb);
extern void *RK_MPI_MB_Handle2VirAddr(MB_BLK mb);
extern int RK_MPI_MB_GetSize(MB_BLK mb);

/* The sensor entity name is the full media-controller name, not "os03b10":
 * AIQ dereferences the lookup result without a NULL check, so the short name
 * segfaults instead of failing (see own-stack-plan.md, experiment 2c). */
#define SENSOR "m00_b_os03b10 4-003c"
#define IQDIR  "/home"
#define SEN_W  2304
#define SEN_H  1296

static int parse_wnh(const char *s, u32 *w, u32 *h)
{
    u32 a = 0, b = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') {
        a = a * 10 + (u32)(*s++ - '0');
        any = 1;
    }
    if (*s == 'x' || *s == 'X')
        s++;
    while (*s >= '0' && *s <= '9')
        b = b * 10 + (u32)(*s++ - '0');
    if (!any || !a || !b)
        return 1;
    *w = a;
    *h = b;
    return 0;
}

static u32 parse_u32(const char *s, u32 deflt)
{
    u32 v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (u32)(*s++ - '0');
        any = 1;
    }
    return any ? v : deflt;
}

/* Mean luma of a strided Y plane, sampling every `step` pixels per row so it is
 * cheap enough to run on every frame while watching AE settle. */
static u32 luma_mean(const unsigned char *y, u32 stride, u32 h, u32 step)
{
    u32 row, x, n = 0;
    ulong sum = 0;
    if (!step)
        step = 16;
    for (row = 0; row < h; row++) {
        const unsigned char *p = y + row * stride;
        for (x = 0; x < stride; x += step) {
            sum += p[x];
            n++;
        }
    }
    return udiv((u32)sum, n ? n : 1);
}

/* ---- day/night: IR-cut filter + IR LEDs --------------------------------
 * The filter is a latching solenoid driven by two GPIO pulses:
 *   gpio1 pulse -> filter IN, IR LEDs off  (day)
 *   gpio2 pulse -> filter OUT, IR LEDs on  (night), gpio64 = IR LED power
 * A filter left out reads magenta (U/V ~145/151 instead of 128/128), so the
 * state has to follow the light level instead of being pinned at boot.
 *
 * Control file /mnt/sdcard/daynight holds "auto" (default), "day" or "night";
 * the web UI writes it. The decision itself lives in dn_logic.h so the host can
 * replay scenes against it - the previous single-window rule compared a
 * day-mode reading with a night-mode one and alternated every ~0.8 s in the
 * dark, because night mode is lit by the LEDs it had just switched on.
 */
#define DN_FILE "/mnt/sdcard/daynight"

static struct dn_ctx dn_ctx;
static int dn_probe_wait; /* frames left before the un-lit sample is due */
static int dn_verbose;

static void dn_delay(u32 ms) {
    u32 t = ms_now();
    while (ms_now() - t < ms)
        ;
}

static void dn_wr(const char *path, int v) {
    s32 fd = sys3(5, (s32)path, 0x1, 0); /* O_WRONLY */
    char b[2];
    if (fd < 0)
        return;
    b[0] = v ? '1' : '0';
    b[1] = 0;
    sys3(4, fd, (s32)b, 1);
    sys3(6, fd, 0, 0);
}

/* gpio64 is the IR LED rail: 1 = our own light on. */
static void dn_ir(int on) {
    dn_wr("/sys/class/gpio/gpio64/value", on);
}

static void dn_apply(int night, int mean, const char *why) {
    dn_probe_wait = 0;
    if (night) {
        dn_ir(1);
        dn_wr("/sys/class/gpio/gpio2/value", 1);
        dn_delay(200);
        dn_wr("/sys/class/gpio/gpio2/value", 0);
    } else {
        dn_ir(0);
        dn_wr("/sys/class/gpio/gpio1/value", 1);
        dn_delay(200);
        dn_wr("/sys/class/gpio/gpio1/value", 0);
    }
    dn_ctx.mode = night;
    put("day/night -> ");
    put(night ? "night" : "day");
    put(" (");
    put(why);
    put(" luma ");
    puti(mean);
    put(")\n");
}

/* 1 = auto, 0 = force day, 2 = force night */
static int dn_request(void) {
    char b[16];
    s32 fd = sys3(5, (s32)DN_FILE, 0x0, 0);
    s32 r;
    if (fd < 0)
        return 1;
    r = sys3(3, fd, (s32)b, (s32)sizeof(b) - 1);
    sys3(6, fd, 0, 0);
    if (r <= 0)
        return 1;
    b[r] = 0;
    if (b[0] == 'n')
        return 2;
    if (b[0] == 'd')
        return 0;
    return 1;
}

/* Snapshot on request: the web server touches /mnt/sdcard/snap.req, this writes
 * the current NV12 frame plus "w h stride" and removes the request. NV12 -> JPEG
 * happens in Go (stdlib image/jpeg), so no encoder is needed on the device. */
static int snap_itoa(char *o, u32 v) {
    char t[12];
    int n = 0, i;
    if (v == 0) { o[0] = '0'; return 1; }
    while (v && n < 11) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    for (i = 0; i < n; i++) o[i] = t[n - 1 - i];
    return n;
}

static void snap_tick(const unsigned char *y, u32 stride, u32 w, u32 h) {
    s32 fd, out, dfd, len = 0;
    char dim[40];
    fd = sys3(5, (s32)"/mnt/sdcard/snap.req", 0x0, 0);
    if (fd < 0)
        return;
    sys3(6, fd, 0, 0);
    sys3(10, (s32)"/mnt/sdcard/snap.req", 0, 0); /* one shot per request */
    out = sys3(5, (s32)"/mnt/sdcard/snap.nv12", 0x241, 0644);
    if (out >= 0) {
        sys3(4, out, (s32)y, (s32)(stride * h * 3 / 2));
        sys3(6, out, 0, 0);
    }
    len += snap_itoa(dim + len, w);
    dim[len++] = ' ';
    len += snap_itoa(dim + len, h);
    dim[len++] = ' ';
    len += snap_itoa(dim + len, stride);
    dim[len++] = '\n';
    dfd = sys3(5, (s32)"/mnt/sdcard/snap.dim", 0x241, 0644);
    if (dfd >= 0) {
        sys3(4, dfd, (s32)dim, len);
        sys3(6, dfd, 0, 0);
    }
    /* touch a done marker last, so the server knows the pair is complete */
    dfd = sys3(5, (s32)"/mnt/sdcard/snap.done", 0x241, 0644);
    if (dfd >= 0)
        sys3(6, dfd, 0, 0);
    put("snapshot written ");
    puti((s32)w);
    put("x");
    puti((s32)h);
    put("\n");
}

static void dn_frame(const unsigned char *y, u32 stride, u32 h, u32 frame) {
    int req, mean, action, from_probe = 0;

    if (dn_probe_wait) {
        /* The IR LEDs are off: wait for a frame whose whole integration is
         * un-lit, then hand that reading to the state machine. One frame can
         * still be half-lit by an exposure that began before the GPIO write. */
        if (--dn_probe_wait > 0)
            return;
        mean = (int)luma_mean(y, stride, h, 16);
        req = dn_request();
        action = dn_step(&dn_ctx, req, mean, ms_now());
        from_probe = 1;
        if (action == DN_NONE) {
            dn_ir(1); /* still night after all: our own light back on */
            /* Always logged, not just with -v: two lines an hour is the only
             * evidence there is of how close the night is to the threshold,
             * and it is what DN_PROBE_HIGH gets tuned from. */
            put("dn probe: unlit mean=");
            puti(mean);
            put(" -> stay night\n");
            return;
        }
    } else {
        if (frame & 3) /* every 4th frame: ~6 decisions/second at 25 fps */
            return;
        mean = (int)luma_mean(y, stride, h, 16);
        req = dn_request();
        action = dn_step(&dn_ctx, req, mean, ms_now());
        if (action == DN_PROBE) {
            dn_ir(0);
            dn_probe_wait = 2;
            put("dn probe: leds off, lit mean=");
            puti(mean);
            put("\n");
            return;
        }
    }

    if (action == DN_TO_NIGHT)
        dn_apply(1, mean, from_probe ? "probe" : (req == 1 ? "dark" : "forced"));
    else if (action == DN_TO_DAY)
        dn_apply(0, mean, from_probe ? "probe" : (req == 1 ? "bright" : "forced"));
}

extern int __uClibc_main(int (*main)(int, char **, char **), int argc,
                         char **argv, void (*init)(void), void (*fini)(void),
                         void (*rtld_fini)(void), void *stack_end);

/* ---- UDP sink (MPEG-TS) ------------------------------------------------ */
/* ARM EABI syscall numbers differ from the socketcall convention used on many
 * other architectures: socket/sendto are their own syscalls here. */
#define NR_socket 281
#define NR_sendto 290
#define AF_INET   2
#define SOCK_DGRAM 2

static int g_udp_fd = -1;
static unsigned char g_sa[16]; /* sockaddr_in */

static int parse_ipv4(const char *s, u32 *out)
{
    u32 v = 0;
    int part = 0, digits = 0;
    for (;;) {
        if (*s >= '0' && *s <= '9') {
            v = v * 10 + (u32)(*s++ - '0');
            digits++;
            if (v > 255)
                return 1;
            continue;
        }
        if (*s == '.' || *s == ':' || *s == 0) {
            if (!digits)
                return 1;
            *out = (*out << 8) | v;
            part++;
            v = 0;
            digits = 0;
            if (*s == 0 || *s == ':')
                break;
            s++;
            continue;
        }
        return 1;
    }
    return part == 4 ? 0 : 1;
}

/* arg is "A.B.C.D:PORT" */
static int udp_open(const char *spec)
{
    u32 ip = 0;
    const char *colon = 0;
    const char *p;
    u32 port = 0;
    int fd;

    for (p = spec; *p; p++)
        if (*p == ':')
            colon = p;
    if (!colon)
        return -1;
    if (parse_ipv4(spec, &ip) != 0)
        return -1;
    for (p = colon + 1; *p >= '0' && *p <= '9'; p++)
        port = port * 10 + (u32)(*p - '0');
    if (!port || port > 65535)
        return -1;

    fd = sys3(NR_socket, AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    memset(g_sa, 0, sizeof(g_sa));
    g_sa[0] = AF_INET; /* sockaddr_in.sin_family, host order (LE: 02 00) */
    g_sa[1] = 0;
    g_sa[2] = (unsigned char)(port >> 8); /* network order */
    g_sa[3] = (unsigned char)(port & 0xFF);
    g_sa[4] = (unsigned char)(ip >> 24);
    g_sa[5] = (unsigned char)(ip >> 16);
    g_sa[6] = (unsigned char)(ip >> 8);
    g_sa[7] = (unsigned char)(ip & 0xFF);
    return fd;
}

static void udp_send_pkt(const ts_u8 *pkt, int len, void *user)
{
    (void)user;
    if (g_udp_fd >= 0)
        sys6(NR_sendto, g_udp_fd, (s32)pkt, len, 0, (s32)g_sa, 16);
}

int real_main(int argc, char **argv, char **envp)
{
    const char *out = (argc >= 2) ? argv[1] : "/mnt/sdcard/vid.h264";
    int want = 30;
    u32 cw = 1280, ch = 720;
    /* CMA on this board is 19456 kB total and the pipeline has to fit four
     * consumers in it (ISP/AIQ, capture buffers, the media pool, the encoder's
     * ring + stream buffers). Measured: 3 capture buffers + 3 pool blocks was
     * enough to make VENC_StartRecvFrame fail with RK_ERR_NOMEM, so both counts
     * are tunable from the command line while finding the working point. */
    u32 nbufs = 2, poolcnt = 2, warmup = 3;
    const char *udp = (argc >= 8) ? argv[7] : 0;
    int verbose = (argc >= 10 && argv[9][0] == 'v');
    /* argv[8] "s": snapshot mode. Native-resolution stills do not fit CMA with
     * the encoder in the process (AIQ 5.3 MB + 2 capture buffers 8.7 MB + the
     * 4.4 MB pool = 18.5 MB against 19.4 MB total: MB_CreatePool returns
     * 0xffffffff), so this mode skips VENC entirely and just writes the settled
     * NV12 frame to /mnt/sdcard/snap.nv12. */
    int still = (argc >= 9 && argv[8][0] == 's');
    if (argc >= 9 && argv[8][0] == 'r')
        g_rot180 = 1;     /* 180-degree rotation: the camera hangs inverted */
    ts_ctx tsc;
    int wdfd = -1;
    (void)envp;

    if (argc >= 3)
        want = (int)parse_u32(argv[2], (u32)want);
    if (argc >= 4 && parse_wnh(argv[3], &cw, &ch) != 0) {
        put("bad size, want WxH\n");
        return 1;
    }
    if (argc >= 5)
        nbufs = parse_u32(argv[4], nbufs);
    if (argc >= 6)
        poolcnt = parse_u32(argv[5], poolcnt);
    if (argc >= 7)
        warmup = parse_u32(argv[6], warmup);
    if (nbufs < 1 || nbufs > NBUFS_MAX)
        nbufs = 2;
    if (poolcnt < 1 || poolcnt > NBUFS_MAX)
        poolcnt = 2;

    /* --- 0. what we are running on ------------------------------------- */
    put("vid_probe: frames=");
    puti(want);
    put(" capture=");
    puti((s32)cw);
    put("x");
    puti((s32)ch);
    put(" out=");
    put(out);
    put("\n");
    put("sizeof VENC_CHN_ATTR_S=");
    puti((s32)sizeof(VENC_CHN_ATTR_S));
    put(" VIDEO_FRAME_INFO_S=");
    puti((s32)sizeof(VIDEO_FRAME_INFO_S));
    put(" VENC_STREAM_S=");
    puti((s32)sizeof(VENC_STREAM_S));
    put(" v4l2_buffer=");
    puti((s32)sizeof(struct v4l2_buffer));
    put(" v4l2_format=");
    puti((s32)sizeof(struct v4l2_format));
    put("\n");
    cma_line("before");

    /* The watchdog is nowayout and unfed once the vendor app's heartbeat stops
     * (own-stack-handoff.md): whoever runs the pipeline must feed it. This
     * succeeds only after resource_scheduler is gone. */
    wdfd = sys3(5 /* open */, (s32)"/dev/watchdog", 1 /* O_WRONLY */, 0);
    put("watchdog fd=");
    puti(wdfd);
    if (wdfd >= 0)
        put(" (we feed it)\n");
    else
        put(" (unavailable: another process still holds it)\n");

    if (udp && udp[0] && udp[0] != '-') {
        g_udp_fd = udp_open(udp);
        put("udp ");
        put(udp);
        put(" -> fd=");
        puti(g_udp_fd);
        put("\n");
        if (g_udp_fd >= 0)
            ts_init(&tsc, udp_send_pkt, 0);
    }

    /* --- 1. AIQ: 3A must be running before the ISP is trusted ---------- */
    rk_aiq_sys_ctx_t *ctx;
    XCamReturn arc;
    put("aiq: init sensor=" SENSOR " iqdir=" IQDIR "\n");
    ctx = rk_aiq_uapi2_sysctl_init(SENSOR, IQDIR, (void *)aiq_err_cb,
                                   (void *)aiq_metas_cb);
    put("aiq: sysctl_init -> ");
    puthex((u32)ctx);
    put("\n");
    if (!ctx) {
        put("aiq: init failed\n");
        return 1;
    }
    arc = rk_aiq_uapi2_sysctl_prepare(ctx, SEN_W, SEN_H, 0);
    put("aiq: prepare rc=");
    puti(arc);
    put("\n");
    arc = rk_aiq_uapi2_sysctl_start(ctx);
    put("aiq: start rc=");
    puti(arc);
    put("\n");
    if (arc != 0) {
        rk_aiq_uapi2_sysctl_deinit(ctx);
        return 1;
    }
    /* Note: no sleep here for AE/AWB. Measured on hardware, exposure does not
     * move until frames actually flow (the ISP statistics are produced by the
     * streaming path): 8 s of sleeping before STREAMON left frame 0 at luma
     * mean 16, and one second of streaming took the same scene to 106. The
     * settle window below discards frames *after* STREAMON instead. */
    cma_line("aiq-up");

    /* --- 2. V4L2 capture from rkisp_mainpath --------------------------- */
    int vfd, rc, i, frames = 0, encoded = 0, total = 0;
    u32 t0 = 0;
    int settling = warmup > 0, settle_frames = 0, last_mean = 0;
    unsigned long cmd;
    struct v4l2_capability cap;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    struct v4l2_plane planes[NPLANES];
    struct v4l2_pix_format_mplane *pm = &fmt.fmt.pix_mp;
    void *map[NBUFS_MAX] = { 0 };
    unsigned maplen[NBUFS_MAX] = { 0 };
    u32 stride = 0, fsize = 0;

    vfd = sys3(5 /* open */, (s32)"/dev/video7", 2 /* O_RDWR */, 0);
    rc_line("open /dev/video7", vfd);
    if (vfd < 0)
        goto out_aiq;

    memset(&cap, 0, sizeof(cap));
    rc = sys3(54, vfd, (s32)IOR_(0, sizeof(cap)), (s32)&cap);
    rc_line("QUERYCAP", rc);
    if (rc == 0)
        put("  "), put((char *)cap.driver), put(" / "), put((char *)cap.card), put("\n");

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = BUF_CAPTURE_MPLANE;
    pm->width = cw;
    pm->height = ch;
    pm->pixelformat = FMT_NV12;
    pm->field = FIELD_NONE;
    pm->num_planes = NPLANES;
    cmd = IOWR(5, sizeof(fmt));
    rc = sys3(54, vfd, (s32)cmd, (s32)&fmt);
    rc_line("S_FMT", rc);
    if (rc != 0)
        goto out_close;
    cw = pm->width;
    ch = pm->height;
    stride = pm->plane_fmt[0].bytesperline;
    if (stride < cw)
        stride = cw;
    put("  granted ");
    puti((s32)cw);
    put("x");
    puti((s32)ch);
    put(" ");
    putcc(pm->pixelformat);
    put(" planes=");
    puti((s32)pm->num_planes);
    put(" size0=");
    puti((s32)pm->plane_fmt[0].sizeimage);
    put(" bpl0=");
    puti((s32)stride);
    put("\n");

    fsize = stride * ch * 3 / 2;

    memset(&req, 0, sizeof(req));
    req.count = nbufs;
    req.type = BUF_CAPTURE_MPLANE;
    req.memory = MEMORY_MMAP;
    cmd = IOWR(8, sizeof(req));
    rc = sys3(54, vfd, (s32)cmd, (s32)&req);
    rc_line("REQBUFS", rc);
    if (rc != 0 || req.count < 1)
        goto out_close;
    put("  buffers: ");
    puti((s32)req.count);
    put("\n");

    for (i = 0; i < (int)req.count && i < NBUFS_MAX; i++) {
        ulong m;
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = (u32)i;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(54, vfd, (s32)IOWR(9, sizeof(buf)), (s32)&buf);
        rc_line("QUERYBUF", rc);
        if (rc != 0)
            goto out_close;
        maplen[i] = planes[0].length;
        /* mmap returns a pointer; only the kernel's -4095..-1 window is failure */
        m = (ulong)sys6(192 /* mmap2 */, 0, (s32)planes[0].length, 3, 1, vfd,
                        (s32)(planes[0].m.mem_offset >> 12));
        if (m >= (ulong)-4095) {
            rc_line("mmap FAILED", (s32)m);
            goto out_close;
        }
        map[i] = (void *)m;

        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = (u32)i;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(54, vfd, (s32)IOWR(15, sizeof(buf)), (s32)&buf);
        rc_line("QBUF", rc);
    }
    {
        int stype = BUF_CAPTURE_MPLANE;
        rc = sys3(54, vfd, (s32)IOC(1, 'V', 18, 4), (s32)&stype);
        rc_line("STREAMON", rc);
        if (rc != 0)
            goto out_close;
    }
    cma_line("capture-up");

    /* --- 3. MPI: one media pool, one H.264 channel at capture size ----- */
    MB_POOL_CONFIG_S pool_cfg;
    MB_POOL pool;
    MB_BLK blk;
    unsigned char *vir;
    VENC_CHN_ATTR_S attr;
    VENC_RECV_PIC_PARAM_S recv;
    VIDEO_FRAME_INFO_S fi;
    VENC_STREAM_S st;
    static VENC_PACK_S packs[8];
    int ofd = -1;

    if (!still) {
    rc = RK_MPI_SYS_Init();
    rc_line("SYS_Init", rc);
    if (rc != 0)
        goto out_streamoff;

    memset(&pool_cfg, 0, sizeof(pool_cfg));
    pool_cfg.u64MBSize = fsize;
    pool_cfg.u32MBCnt = poolcnt;
    /* NOCACHE on purpose: there is no exported RK_MPI_MB_FlushCache and the
     * library offers only the legacy RK_MPI_MMZ_* flush helpers, whose argument
     * order is not documented here. With a CACHED mapping the encoder's DMA
     * could read stale lines — which is exactly what a wrong-colour (magenta)
     * first frame looks like when the luma is fresh and the chroma is not. */
    pool_cfg.enRemapMode = MB_REMAP_MODE_NOCACHE;
    pool_cfg.enAllocType = MB_ALLOC_TYPE_DMA;
    pool_cfg.enDmaType = MB_DMA_TYPE_CMA;
    pool_cfg.bPreAlloc = RK_TRUE;
    pool_cfg.bNotDelete = RK_FALSE;
    pool = RK_MPI_MB_CreatePool(&pool_cfg);
    put("MB_CreatePool(" );
    puti((s32)fsize);
    put(") -> ");
    puthex((u32)pool);
    put("\n");
    cma_line("pool");
    if (pool == MB_INVALID_POOLID) {
        put("pool creation failed (CMA exhausted?)\n");
        RK_MPI_SYS_Exit();
        goto out_streamoff;
    }

    memset(&attr, 0, sizeof(attr));
    attr.stVencAttr.enType = RK_VIDEO_ID_AVC;
    attr.stVencAttr.u32MaxPicWidth = cw;
    attr.stVencAttr.u32MaxPicHeight = ch;
    attr.stVencAttr.u32PicWidth = cw;
    attr.stVencAttr.u32PicHeight = ch;
    attr.stVencAttr.u32VirWidth = stride;
    attr.stVencAttr.u32VirHeight = ch;
    attr.stVencAttr.u32BufSize = fsize < 524288 ? fsize : 524288;
    attr.stVencAttr.enPixelFormat = RK_FMT_YUV420SP;
    attr.stVencAttr.u32Profile = 66;   /* Constrained Baseline: what browsers accept */
    attr.stVencAttr.bByFrame = RK_TRUE;
    attr.stVencAttr.u32StreamBufCnt = 2;
    attr.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    attr.stRcAttr.stH264Cbr.u32Gop = 15;   /* 0.6 s at 25 fps: faster join */
    attr.stRcAttr.stH264Cbr.u32SrcFrameRateNum = 25;
    attr.stRcAttr.stH264Cbr.u32SrcFrameRateDen = 1;
    attr.stRcAttr.stH264Cbr.fr32DstFrameRateNum = 25;
    attr.stRcAttr.stH264Cbr.fr32DstFrameRateDen = 1;
    attr.stRcAttr.stH264Cbr.u32BitRate = 2000;
    attr.stRcAttr.stH264Cbr.u32StatTime = 1;
    attr.stGopAttr.enGopMode = VENC_GOPMODE_NORMALP;

    rc = RK_MPI_VENC_CreateChn(0, &attr);
    rc_line("VENC_CreateChn(0)", rc);
    if (rc != 0) {
        RK_MPI_SYS_Exit();
        goto out_streamoff;
    }

    memset(&recv, 0, sizeof(recv));
    recv.s32RecvPicNum = -1;
    rc = RK_MPI_VENC_StartRecvFrame(0, &recv);
    rc_line("VENC_StartRecvFrame", rc);
    cma_line("venc-up");

    ofd = (out[0] == '-' && out[1] == 0) ? -1
                                        : sys3(5 /* open */, (s32)out,
                                               0x241 /* WRONLY|CREAT|TRUNC */, 0644);
    rc_line("open out", ofd);
    if (ofd < 0 && g_udp_fd < 0) {
        RK_MPI_VENC_DestroyChn(0);
        RK_MPI_SYS_Exit();
        goto out_streamoff;
    }
    } /* !still */

    /* --- 4. loop: capture one NV12 frame, encode it -------------------- */
    t0 = ms_now();
    dn_reset(&dn_ctx); /* mode unknown: the first frame decides, stack.sh pins day */
    /* frames = 0 means "run until killed" (continuous producer, M2 soak) */
    for (i = 0; frames < want || want == 0; i++) {
        u32 idx, n;
        /* feed the watchdog before anything that can block for ~1 frame */
        if (wdfd >= 0)
            sys3(4, wdfd, (s32)"\0", 1);
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(54, vfd, (s32)IOWR(17, sizeof(buf)), (s32)&buf);
        if (rc != 0) {
            sleep_ms(50);
            continue;
        }
        idx = buf.index;
        n = planes[0].bytesused ? planes[0].bytesused : maplen[idx];
        if (n > maplen[idx])
            n = maplen[idx];
        if (n > fsize)
            n = fsize;

        /* Settle window: AE/AWB only get real statistics once frames flow, so
         * drop the first `warmup` seconds worth of frames *after* STREAMON
         * instead of sleeping before it. */
        if (settling) {
            last_mean = (int)luma_mean(map[idx], stride, ch, 16);
            settle_frames++;
            if ((settle_frames & 7) == 0) {
                put("settle f=");
                puti(settle_frames);
                put(" mean=");
                puti(last_mean);
                put("\n");
            }
            if (ms_now() - t0 >= warmup * 1000) {
                settling = 0;
                put("settle: done after ");
                puti(settle_frames);
                put(" frames, mean=");
                puti(last_mean);
                put("\n");
            }
            memset(planes, 0, sizeof(planes));
            memset(&buf, 0, sizeof(buf));
            buf.type = BUF_CAPTURE_MPLANE;
            buf.memory = MEMORY_MMAP;
            buf.index = idx;
            buf.length = NPLANES;
            buf.m.planes = planes;
            sys3(54, vfd, (s32)IOWR(15, sizeof(buf)), (s32)&buf);
            continue;
        }

        if (still) {
            /* snapshot mode: encoder skipped, dump the settled frame */
            int dfd = sys3(5, (s32)"/mnt/sdcard/snap.nv12", 0x241, 0644);
            if (dfd >= 0) {
                sys3(4, dfd, (s32)map[idx], (s32)n);
                sys3(6, dfd, 0, 0);
                put("hires: wrote ");
                puti((s32)n);
                put(" bytes\n");
            }
        } else {
        blk = RK_MPI_MB_GetMB(pool, fsize, RK_TRUE);
        if (!blk) {
            put("GetMB failed at frame ");
            puti(frames);
            put("\n");
            break;
        }
        vir = RK_MPI_MB_Handle2VirAddr(blk);
        if (g_rot180)
            rot180_nv12(vir, map[idx], cw, ch, stride);
        else
            memcpy(vir, map[idx], n);

        if (frames == 0 || (verbose && (frames & 7) == 0)) {
            /* image diagnostics: first frame always, then only when verbose -
             * this used to print every 8th frame, ~1 MB/hour in the log */
            /* first frame: what luck do we have with the image itself? repeat
             * every 8th frame so AWB convergence is visible over time
             * (frames % N pulls in __aeabi_idivmod, absent in -nostdlib). */
            u32 k, cnt = cw * ch, ymin = 255, ymax = 0;
            ulong sum = 0;
            for (k = 0; k < cnt; k++) {
                u32 v = vir[k];
                sum += v;
                if (v < ymin) ymin = v;
                if (v > ymax) ymax = v;
            }
            put("capture: idx=");
            puti((s32)idx);
            put(" seq=");
            puti((s32)buf.sequence);
            put(" used=");
            puti((s32)n);
            put(" mean=");
            puti((s32)udiv((u32)sum, cnt ? cnt : 1));
            put(" min=");
            puti((s32)ymin);
            put(" max=");
            puti((s32)ymax);
            put("\n");
            {
                /* Chroma means: the first end-to-end frame decoded magenta, and
                 * the raw capture was magenta too, so this number separates
                 * "AWB has not converged" (U/V far from 128) from a real colour
                 * or pixel-order problem. */
                u32 coff = stride * ch, cnum = (stride * ch) / 2, cn = 0;
                ulong su = 0, sv = 0;
                for (k = 0; k + 1 < cnum; k += 2) {
                    su += vir[coff + k];
                    sv += vir[coff + k + 1];
                    cn++;
                }
                put("  chroma meanU=");
                puti((s32)udiv((u32)su, cn ? cn : 1));
                put(" meanV=");
                puti((s32)udiv((u32)sv, cn ? cn : 1));
                put(" (neutral is 128/128)\n");
            }
            /* Keep the raw capture next to the stream: if the H.264 frame and
             * the raw NV12 disagree, the fault is in the encode path (cache or
             * chroma order), not in the ISP. */
            if (frames == 0) {
                int dfd = sys3(5, (s32)"/mnt/sdcard/vid_frame0.nv12",
                               0x241, 0644);
                if (dfd >= 0) {
                    sys3(4, dfd, (s32)map[idx], (s32)n);
                    sys3(6, dfd, 0, 0);
                    put("wrote raw frame0 -> /mnt/sdcard/vid_frame0.nv12 (");
                    puti((s32)n);
                    put(" bytes)\n");
                }
            }
        }

        memset(&fi, 0, sizeof(fi));
        fi.stVFrame.pMbBlk = blk;
        fi.stVFrame.u32Width = cw;
        fi.stVFrame.u32Height = ch;
        fi.stVFrame.u32VirWidth = stride;
        fi.stVFrame.u32VirHeight = ch;
        fi.stVFrame.enPixelFormat = RK_FMT_YUV420SP;
        fi.stVFrame.enCompressMode = COMPRESS_MODE_NONE;
        fi.stVFrame.enVideoFormat = VIDEO_FORMAT_LINEAR;
        fi.stVFrame.enDynamicRange = DYNAMIC_RANGE_SDR8;
        fi.stVFrame.u32TimeRef = ms_now() - t0;

        dn_verbose = verbose;
        /* snapshots and the day/night luma estimate must see the frame the encoder
         * saw - otherwise an upside-down camera streams the right way up while
         * /snapshot.jpg stays inverted (they read the raw capture buffer). */
        snap_tick(g_rot180 ? vir : map[idx], stride, cw, ch);
        dn_frame(g_rot180 ? vir : map[idx], stride, ch, frames);

        rc = RK_MPI_VENC_SendFrame(0, &fi, 1000);
        if (frames == 0)
            rc_line("VENC_SendFrame", rc);

        memset(&st, 0, sizeof(st));
        st.pstPack = packs;
        st.u32PackCount = 8;
        rc = RK_MPI_VENC_GetStream(0, &st, 2000);
        {
            int fbytes = 0;
            if (verbose) {
                put("f");
                puti(frames);
                put(" seq=");
                puti((s32)buf.sequence);
                put(" packs=");
                puti((s32)(rc == 0 ? st.u32PackCount : 0));
            }
            if (rc == 0) {
                u32 p;
                for (p = 0; p < st.u32PackCount; p++) {
                    unsigned char *data =
                        RK_MPI_MB_Handle2VirAddr(st.pstPack[p].pMbBlk);
                    u32 len = st.pstPack[p].u32Len;
                    u32 off = st.pstPack[p].u32Offset;
                    if (verbose && frames < 3) {
                        u32 z;
                        put(" [len=");
                        puti((s32)len);
                        put(" off=");
                        puti((s32)off);
                        put(" mb=");
                        puthex((u32)st.pstPack[p].pMbBlk);
                        put(" mbsz=");
                        puti((s32)RK_MPI_MB_GetSize(st.pstPack[p].pMbBlk));
                        put(" at0=");
                        for (z = 0; z < 4 && data; z++) {
                            puthex(data[z]);
                            put(" ");
                        }
                        put(" atoff=");
                        for (z = 0; z < 4 && data; z++) {
                            puthex(data[off + z]);
                            put(" ");
                        }
                        put("]");
                    }
                    if (data && len > 0) {
                        /* Write from the START of the pack's mb block, `len`
                         * bytes. Measured on hardware (frames 0..2, same mb
                         * handle): data+0 begins with 00 00 00 01 for every
                         * frame, while data+u32Offset is stale zeros, and the
                         * block size equals u32Len. u32Offset is ring-buffer
                         * bookkeeping for the channel, not a read offset — using
                         * it appended 19 AUs of garbage after the first. */
                        if (ofd >= 0)
                            sys3(4, ofd, (s32)data, (s32)len);
                        if (g_udp_fd >= 0)
                            ts_write_au(&tsc, data, len, ms_now() - t0);
                        total += (int)len;
                        fbytes += (int)len;
                    }
                }
                RK_MPI_VENC_ReleaseStream(0, &st);
                encoded++;
            }
            if (verbose) {
                put(" bytes=");
                puti(fbytes);
                put(" rc=");
                puti(rc);
                put("\n");
            }
        }
        RK_MPI_MB_ReleaseMB(blk);
        } /* !still */
        frames++;

        /* hand the buffer back so the ISP can fill it again */
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = idx;
        buf.length = NPLANES;
        buf.m.planes = planes;
        sys3(54, vfd, (s32)IOWR(15, sizeof(buf)), (s32)&buf);
    }

    put("frames captured: ");
    puti(frames);
    put(", encoded: ");
    puti(encoded);
    put(", bytes: ");
    puti(total);
    put("\n");
    sys3(6, ofd, 0, 0);
    sys3(36 /* sync */, 0, 0, 0);

    if (!still) {
        RK_MPI_VENC_DestroyChn(0);
        RK_MPI_SYS_Exit();
    }

out_streamoff:
    {
        int stype = BUF_CAPTURE_MPLANE;
        sys3(54, vfd, (s32)IOC(1, 'V', 19, 4), (s32)&stype); /* STREAMOFF */
    }
    for (i = 0; i < (int)req.count && i < NBUFS_MAX; i++)
        if (map[i])
            sys3(91 /* munmap */, (s32)map[i], (s32)maplen[i], 0);
out_close:
    sys3(6, vfd, 0, 0);
out_aiq:
    rk_aiq_uapi2_sysctl_stop(ctx, 0);
    rk_aiq_uapi2_sysctl_deinit(ctx);
    put("vid_probe: done\n");

    /* exit_group, not a return: librkaiq leaves worker threads and pool objects
     * behind and __uClibc_main's exit path faults on them after a clean
     * stop+deinit (see aiq_probe.c). */
    sys3(248, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(
    ".text\n"
    ".global _start\n"
    ".type _start, %function\n"
    "_start:\n"
    "  movw r0, #:lower16:real_main\n"
    "  movt r0, #:upper16:real_main\n"
    "  ldr r1, [sp]\n"          /* argc */
    "  add r2, sp, #4\n"        /* argv */
    "  mov r3, #0\n"            /* init */
    "  mov r4, #0\n"            /* fini */
    "  mov r5, #0\n"            /* rtld_fini */
    "  mov r6, sp\n"            /* stack_end */
    "  bl __uClibc_main\n"
    "  b .\n"
    ".size _start, .-_start\n");
