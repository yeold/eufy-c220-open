/*
 * v4l2_probe.c - capture NV12 from the ISP main path with plain V4L2 ioctls.
 *
 * Why: RK_MPI_VI_EnableChn stays BUSY on this device (see own-stack-plan.md)
 * and Rockchip's docs say VI needs RKAIQ. `video7` is `rkisp_mainpath`, an
 * ordinary V4L2 node, so the ISP may hand frames to anyone who asks. This probe
 * answers exactly that: no MPI, no AIQ, no encoder.
 *
 * Hardware finding that shapes this file: the node advertises
 * caps=0x84201000, i.e. V4L2_CAP_VIDEO_CAPTURE_MPLANE (0x1000) and NOT
 * single-planar capture. Single-planar ioctls (type=1) therefore return EINVAL;
 * everything here uses the multi-planar type (9) with a one-entry plane array.
 *
 * Structures are declared by hand (the cross toolchain has no kernel headers)
 * and ioctl numbers are built from explicit sizes, so an ABI disagreement shows
 * up as ENOTTY instead of a silently corrupted stack.
 *
 * Usage on the device:  v4l2_probe [dev] [frames] [outfile]
 * default: /dev/video7, 5 frames, /mnt/sdcard/v4l2.nv12
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int s32;
typedef unsigned long ulong;

void *memset(void *d, int c, unsigned n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}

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

#define NR_write 4
#define NR_open 5
#define NR_close 6
#define NR_ioctl 54
#define NR_munmap 91
#define NR_nanosleep 162
#define NR_mmap2 192

/* 32-bit unsigned divide. The freestanding build has no libgcc, so `/` on u32
 * would pull in __aeabi_uidiv and fail to link (same trap as tools/ptz). */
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

static void puthex(u32 v)
{
    char b[11];
    int i = 10;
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
    ts[0] = ms / 1000;
    ts[1] = (ms % 1000) * 1000000L;
    sys3(NR_nanosleep, (s32)ts, 0, 0);
}

/* ---- V4L2 ABI (hand-declared, 32-bit) ---------------------------------- */
#define BUF_CAPTURE_MPLANE 9
#define MEMORY_MMAP        1
#define FIELD_NONE         1
#define FMT_NV12           0x3231564e
#define NPLANES            1
#define NBUFS              4

#define IOC(dir, type, nr, size)                                             \
    ((unsigned long)(((dir) << 30) | ((size) << 16) | ((type) << 8) | (nr)))
#define IOWR(nr, size) IOC(3, 'V', nr, size) /* READ|WRITE */
#define IOR_(nr, size) IOC(2, 'V', nr, size)

struct timeval_abi {
    long tv_sec;
    long tv_usec;
};
struct v4l2_timecode {
    u32 type, flags;
    u8 frames, seconds, minutes, hours;
    u8 userbits[4];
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
    u16 reserved[6];
} __attribute__((packed));
struct v4l2_pix_format_mplane {
    u32 width, height, pixelformat, field, colorspace;
    struct v4l2_plane_pix_format plane_fmt[8];
    u8 num_planes;
    u8 flags;
    u8 ycbcr_enc;
    u8 quantization;
    u8 xfer_func;
    u8 reserved[7];
} __attribute__((packed));
struct v4l2_format {
    u32 type;
    union {
        struct v4l2_pix_format_mplane pix_mp;
        u8 raw_data[200];
    } fmt;
};
struct v4l2_requestbuffers {
    u32 count, type, memory, capabilities;
    u8 flags;
    u8 reserved[3];
};
struct v4l2_capability {
    u8 driver[16], card[32], bus_info[32];
    u32 version, capabilities, device_caps, reserved[3];
};

int real_main(int argc, char **argv)
{
    const char *dev = (argc >= 2) ? argv[1] : "/dev/video7";
    int want = (argc >= 3) ? (argv[2][0] - '0') : 5;
    const char *out = (argc >= 4) ? argv[3] : "/mnt/sdcard/v4l2.nv12";
    struct v4l2_capability cap;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    struct v4l2_plane planes[NPLANES];
    struct v4l2_pix_format_mplane *pm = &fmt.fmt.pix_mp;
    void *map[NBUFS];
    unsigned maplen[NBUFS];
    int fd, i, rc, frames = 0;
    unsigned long cmd;

    put("sizeof cap=");
    puti((s32)sizeof(cap));
    put(" fmt=");
    puti((s32)sizeof(fmt));
    put(" reqbufs=");
    puti((s32)sizeof(req));
    put(" buffer=");
    puti((s32)sizeof(buf));
    put(" plane=");
    puti((s32)sizeof(struct v4l2_plane));
    put("\n");

    fd = sys3(NR_open, (s32)dev, 2, 0);
    rc_line("open", fd);
    if (fd < 0)
        return 1;

    memset(&cap, 0, sizeof(cap));
    rc = sys3(NR_ioctl, fd, (s32)IOR_(0, sizeof(cap)), (s32)&cap);
    rc_line("QUERYCAP", rc);
    if (rc == 0) {
        put("  ");
        put((char *)cap.driver);
        put(" / ");
        put((char *)cap.card);
        put(" caps=");
        puthex(cap.capabilities);
        put("\n");
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = BUF_CAPTURE_MPLANE;
    cmd = IOWR(4, sizeof(fmt));
    rc = sys3(NR_ioctl, fd, (s32)cmd, (s32)&fmt);
    rc_line("G_FMT", rc);
    if (rc == 0) {
        put("  now ");
        puti((s32)pm->width);
        put("x");
        puti((s32)pm->height);
        put(" ");
        putcc(pm->pixelformat);
        put(" planes=");
        puti((s32)pm->num_planes);
        put(" size0=");
        puti((s32)pm->plane_fmt[0].sizeimage);
        put(" bpl0=");
        puti((s32)pm->plane_fmt[0].bytesperline);
        put("\n");
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = BUF_CAPTURE_MPLANE;
    pm->width = 2304;
    pm->height = 1296;
    pm->pixelformat = FMT_NV12;
    pm->field = FIELD_NONE;
    pm->num_planes = NPLANES;
    cmd = IOWR(5, sizeof(fmt));
    rc = sys3(NR_ioctl, fd, (s32)cmd, (s32)&fmt);
    rc_line("S_FMT(NV12 2304x1296)", rc);
    if (rc == 0) {
        put("  set ");
        puti((s32)pm->width);
        put("x");
        puti((s32)pm->height);
        put(" ");
        putcc(pm->pixelformat);
        put(" planes=");
        puti((s32)pm->num_planes);
        put(" size0=");
        puti((s32)pm->plane_fmt[0].sizeimage);
        put(" bpl0=");
        puti((s32)pm->plane_fmt[0].bytesperline);
        put("\n");
    }

    memset(&req, 0, sizeof(req));
    req.count = NBUFS;
    req.type = BUF_CAPTURE_MPLANE;
    req.memory = MEMORY_MMAP;
    cmd = IOWR(8, sizeof(req));
    rc = sys3(NR_ioctl, fd, (s32)cmd, (s32)&req);
    rc_line("REQBUFS", rc);
    if (rc != 0 || req.count < 1) {
        sys3(NR_close, fd, 0, 0);
        return 1;
    }
    put("  buffers: ");
    puti((s32)req.count);
    put("\n");

    for (i = 0; i < (int)req.count; i++) {
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = (u32)i;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(NR_ioctl, fd, (s32)IOWR(9, sizeof(buf)), (s32)&buf);
        rc_line("QUERYBUF", rc);
        if (rc != 0) {
            sys3(NR_close, fd, 0, 0);
            return 1;
        }
        maplen[i] = planes[0].length;
        {
            /* mmap returns a pointer, not an errno-first int: on 32-bit ARM a
             * valid mapping can be >= 0x80000000, which reads as negative when
             * cast to s32. Treat only the kernel's -4095..-1 window as failure. */
            unsigned long m = (unsigned long)sys6(NR_mmap2, 0,
                                                  (s32)planes[0].length, 3, 1,
                                                  fd,
                                                  (s32)(planes[0].m.mem_offset >> 12));
            if (m >= (unsigned long)-4095) {
                rc_line("mmap FAILED", (s32)m);
                sys3(NR_close, fd, 0, 0);
                return 1;
            }
            map[i] = (void *)m;
        }
        put("  buf ");
        puti(i);
        put(" len=");
        puti((s32)maplen[i]);
        put(" off=");
        puti((s32)planes[0].m.mem_offset);
        put("\n");

        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = (u32)i;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(NR_ioctl, fd, (s32)IOWR(15, sizeof(buf)), (s32)&buf);
        rc_line("QBUF", rc);
    }

    {
        /* VIDIOC_STREAMON is _IOW('V',18,enum v4l2_buf_type): it wants a
         * POINTER to the type, not the value, and the direction bit is WRITE. */
        int stype = BUF_CAPTURE_MPLANE;
        rc = sys3(NR_ioctl, fd, (s32)IOC(1, 'V', 18, 4), (s32)&stype);
        rc_line("STREAMON", rc);
    }

    for (i = 0; i < want * 20 && frames < want; i++) {
        u32 idx;
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.length = NPLANES;
        buf.m.planes = planes;
        rc = sys3(NR_ioctl, fd, (s32)IOWR(17, sizeof(buf)), (s32)&buf);
        if (rc != 0) {
            sleep_ms(50);
            continue;
        }
        if (frames == 0) {
            put("first frame: idx=");
            puti((s32)buf.index);
            put(" seq=");
            puti((s32)buf.sequence);
            put(" used=");
            puti((s32)planes[0].bytesused);
            put(" len=");
            puti((s32)maplen[buf.index]);
            put("\n");
            {
                int ofd = sys3(NR_open, (s32)out, 0x241, 0644);
                if (ofd >= 0) {
                    unsigned n = planes[0].bytesused ? planes[0].bytesused
                                                     : maplen[buf.index];
                    if (n > maplen[buf.index])
                        n = maplen[buf.index];
                    sys3(NR_write, ofd, (s32)map[buf.index], (s32)n);
                    sys3(NR_close, ofd, 0, 0);
                    put("wrote ");
                    puti((s32)n);
                    put(" bytes -> ");
                    put(out);
                    put("\n");
                }
            }
        }
        {
            const unsigned char *yp = map[buf.index];
            unsigned long sum = 0;
            unsigned k, ymin = 255, ymax = 0;
            unsigned cnt = pm->width * pm->height;
            if (cnt > maplen[buf.index])
                cnt = maplen[buf.index];
            for (k = 0; k < cnt; k++) {
                unsigned v = yp[k];
                sum += v;
                if (v < ymin) ymin = v;
                if (v > ymax) ymax = v;
            }
            put("  frame ");
            puti(frames);
            put(" mean=");
            puti((s32)udiv((u32)sum, cnt ? cnt : 1));
            put(" min=");
            puti((s32)ymin);
            put(" max=");
            puti((s32)ymax);
            put("\n");
        }
        frames++;
        sleep_ms(300);
        idx = buf.index;
        memset(planes, 0, sizeof(planes));
        memset(&buf, 0, sizeof(buf));
        buf.type = BUF_CAPTURE_MPLANE;
        buf.memory = MEMORY_MMAP;
        buf.index = idx;
        buf.length = NPLANES;
        buf.m.planes = planes;
        sys3(NR_ioctl, fd, (s32)IOWR(15, sizeof(buf)), (s32)&buf);
    }

    put("frames captured: ");
    puti(frames);
    put("\n");

    {
        int stype = BUF_CAPTURE_MPLANE;
        sys3(NR_ioctl, fd, (s32)IOC(1, 'V', 19, 4), (s32)&stype); /* STREAMOFF */
    }
    for (i = 0; i < (int)req.count; i++)
        sys3(NR_munmap, (s32)map[i], (s32)maplen[i], 0);
    sys3(NR_close, fd, 0, 0);
    return frames > 0 ? 0 : 1;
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
