/*
 * ctl_probe.c - snapshot and replay the rv1103b-acodec ALSA control state.
 *
 * Why: while the vendor app runs, /dev/snd/pcmC0D0c captures fine
 * (S16_LE/2ch/16000, period 256). Kill the app and *every* HW_PARAMS our mic
 * tool tries returns EINVAL - the codec's capture route (ADC mux, capture
 * volume, mic bias) is powered down and nothing in the PCM parameter space can
 * fix that. So the mixer state has to be copied across the kill.
 *
 * The ABI sizes were established by probing this kernel rather than assuming:
 *   SNDRV_CTL_IOCTL_ELEM_LIST  accepts sizeof == 72
 *   SNDRV_CTL_IOCTL_ELEM_READ  accepts sizeof == 712   (not the classic 580)
 * A wrong size is ENOTTY and the ioctl never reaches the handler, which is the
 * same trap that made the first mic attempt fail - hence probe(), not guess().
 *
 * Usage:
 *   ctl_probe list            print numid, name and the first integer values
 *   ctl_probe dump  <file>    append one 712-byte elem_value blob per control
 *   ctl_probe replay <file>   write those blobs back (ELEM_WRITE)
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int s32;

static s32 sys3(s32 nr, s32 a, s32 b, s32 c)
{
    register s32 r0 __asm__("r0") = a;
    register s32 r1 __asm__("r1") = b;
    register s32 r2 __asm__("r2") = c;
    register s32 r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}

#define NR_read 3
#define NR_write 4
#define NR_open 5
#define NR_close 6
#define NR_ioctl 54
#define NR_lseek 19

static void *memset_(void *d, int c, unsigned n)
{
    u8 *p = d;
    while (n--)
        *p++ = (u8)c;
    return d;
}
static void *memcpy_(void *d, const void *s, unsigned n)
{
    u8 *dp = d;
    const u8 *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}
static unsigned slen(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    return n;
}
static void put(const char *s) { sys3(NR_write, 1, (s32)s, (s32)slen(s)); }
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
static int eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* ---- control ABI ------------------------------------------------------ */
struct snd_ctl_elem_id { /* 64 bytes */
    u32 numid;
    s32 iface;
    u32 device;
    u32 subdevice;
    char name[44];
    u32 index;
};
struct ctl_list { /* 72 bytes as accepted by this kernel */
    u32 offset, space, used, count;
    struct snd_ctl_elem_id *pids;
    u8 reserved[50];
};
#define VALUE_SIZE 712
/* This kernel's snd_ctl_elem_value is 712 bytes with the value array at offset
 * 72: id(64) + indirect(4) + one padded word, then 160 u32. Reading at 68 looks
 * plausible (id + indirect) but shifts everything by one word, which is why
 * every control appeared to have "0/195" and every write was accepted while the
 * control kept its old value. */
struct ctl_value {
    struct snd_ctl_elem_id id; /* 64 */
    u32 indirect;              /* 64 */
    u32 pad;                   /* 68 */
    u32 value[160];            /* 72 .. 712 */
};

#define ALSA_IOC(dir, t, nr, size)                                           \
    ((unsigned long)(((dir) << 30) | ((size) << 16) | ((t) << 8) | (nr)))
#define CTL_LIST ALSA_IOC(3, 'U', 0x10, sizeof(struct ctl_list))
/* snd_ctl_elem_info: id, type, access, count, owner, then the value union.
 * Its size is as non-standard on this kernel as the value struct, so it is
 * probed at runtime (see info_size()). */
struct ctl_info {
    struct snd_ctl_elem_id id;
    u32 type;
    u32 access;
    u32 count;
    s32 owner;
    s32 min;
    s32 max;
    s32 step;
    u8 tail[512];
};
#define CTL_READ ALSA_IOC(3, 'U', 0x12, VALUE_SIZE)
#define CTL_WRITE ALSA_IOC(3, 'U', 0x13, VALUE_SIZE)

#define CTL_DEV "/dev/snd/controlC0"

static struct snd_ctl_elem_id ids[64];
static struct ctl_value val;

static int get_count(int fd)
{
    struct ctl_list l;
    int rc;
    memset_(&l, 0, sizeof l);
    rc = sys3(NR_ioctl, fd, (s32)CTL_LIST, (s32)&l);
    if (rc != 0)
        return rc;
    return (int)l.count;
}

static int get_ids(int fd, int count)
{
    struct ctl_list l;
    int rc;
    memset_(&l, 0, sizeof l);
    memset_(ids, 0, sizeof ids);
    l.offset = 0;
    l.space = (count > 64) ? 64 : (u32)count;
    l.pids = ids;
    rc = sys3(NR_ioctl, fd, (s32)CTL_LIST, (s32)&l);
    if (rc != 0)
        return rc;
    return (int)l.used;
}

int real_main(int argc, char **argv)
{
    const char *cmd = (argc >= 2) ? argv[1] : "list";
    int fd, rc, count, used, i;

    fd = sys3(NR_open, (s32)CTL_DEV, 2 /* O_RDWR */, 0);
    if (fd < 0) {
        put("ctl: open failed ");
        puti(fd);
        put("\n");
        return 1;
    }
    count = get_count(fd);
    if (count < 0) {
        put("ctl: count failed ");
        puti(count);
        put("\n");
        return 1;
    }
    used = get_ids(fd, count);
    put("ctl: count=");
    puti(count);
    put(" used=");
    puti(used);
    put("\n");

    if (eq(cmd, "list")) {
        for (i = 0; i < used && i < 64; i++) {
            memset_(&val, 0, sizeof val);
            val.id = ids[i];
            rc = sys3(NR_ioctl, fd, (s32)CTL_READ, (s32)&val);
            put("  ");
            puti((s32)ids[i].numid);
            put(" ");
            ids[i].name[43] = 0;
            put(ids[i].name);
            put(" rc=");
            puti(rc);
            if (rc == 0) {
                put(" v=");
                puti((s32)val.value[0]);
                put("/");
                puti((s32)val.value[1]);
            }
            put("\n");
        }
        sys3(NR_close, fd, 0, 0);
        return 0;
    }

    if (eq(cmd, "dump")) {
        int ofd;
        if (argc < 3) {
            put("ctl: dump needs a file\n");
            return 1;
        }
        ofd = sys3(NR_open, (s32)argv[2], 0x241 /* WRONLY|CREAT|TRUNC */, 0644);
        if (ofd < 0) {
            put("ctl: open out failed\n");
            return 1;
        }
        for (i = 0; i < used && i < 64; i++) {
            memset_(&val, 0, sizeof val);
            val.id = ids[i];
            rc = sys3(NR_ioctl, fd, (s32)CTL_READ, (s32)&val);
            if (rc != 0)
                continue;
            sys3(NR_write, ofd, (s32)&val, VALUE_SIZE);
        }
        sys3(NR_close, ofd, 0, 0);
        sys3(36 /* sync */, 0, 0, 0);
        put("ctl: dumped ");
        puti(used);
        put(" controls\n");
        sys3(NR_close, fd, 0, 0);
        return 0;
    }

    if (eq(cmd, "replay")) {
        int ifd, ok = 0, bad = 0;
        if (argc < 3) {
            put("ctl: replay needs a file\n");
            return 1;
        }
        ifd = sys3(NR_open, (s32)argv[2], 0 /* O_RDONLY */, 0);
        if (ifd < 0) {
            put("ctl: open in failed\n");
            return 1;
        }
        for (;;) {
            s32 n = sys3(NR_read, ifd, (s32)&val, VALUE_SIZE);
            if (n < (s32)VALUE_SIZE)
                break;
            rc = sys3(NR_ioctl, fd, (s32)CTL_WRITE, (s32)&val);
            if (rc == 0)
                ok++;
            else
                bad++;
        }
        sys3(NR_close, ifd, 0, 0);
        put("ctl: replayed ok=");
        puti(ok);
        put(" failed=");
        puti(bad);
        put("\n");
        sys3(NR_close, fd, 0, 0);
        return 0;
    }

    if (eq(cmd, "setoff")) {
        /* setoff <numid> <value> <value-offset>: write with the value array at a
         * chosen byte offset, then read back. This kernel splits elem_read and
         * elem_write, and a write that "succeeds" while the control keeps its old
         * value means we are stuffing the wrong field. */
        u32 want = 0, v0 = 0, off = 0;
        const char *a;
        int k;
        u8 *raw = (u8 *)&val;
        if (argc < 4) {
            put("ctl: setoff needs numid value offset\n");
            sys3(NR_close, fd, 0, 0);
            return 1;
        }
        for (a = argv[2]; *a >= '0' && *a <= '9'; a++)
            want = want * 10 + (u32)(*a - '0');
        for (a = argv[3]; *a >= '0' && *a <= '9'; a++)
            v0 = v0 * 10 + (u32)(*a - '0');
        if (argc >= 5)
            for (a = argv[4]; *a >= '0' && *a <= '9'; a++)
                off = off * 10 + (u32)(*a - '0');
        for (k = 0; k < used && k < 64; k++) {
            if (ids[k].numid != want)
                continue;
            memset_(&val, 0, sizeof val);
            val.id = ids[k];
            if (off + 4 <= VALUE_SIZE) {
                u32 *p = (u32 *)(raw + off);
                *p = v0;
            }
            rc = sys3(NR_ioctl, fd, (s32)CTL_WRITE, (s32)&val);
            {
                static struct ctl_value chk;
                int rc2;
                memset_(&chk, 0, sizeof chk);
                chk.id = ids[k];
                rc2 = sys3(NR_ioctl, fd, (s32)CTL_READ, (s32)&chk);
                put("ctl: setoff ");
                puti((s32)want);
                put(" off=");
                puti((s32)off);
                put(" write rc=");
                puti(rc);
                put(" readback rc=");
                puti(rc2);
                put(" v0=");
                puti((s32)chk.value[0]);
                put("\n");
            }
            sys3(NR_close, fd, 0, 0);
            return 0;
        }
        put("ctl: numid not found\n");
        sys3(NR_close, fd, 0, 0);
        return 1;
    }

    if (eq(cmd, "set")) {
        /* set <numid> <v0> [v1]: read-modify-write one control, so a switch can
         * be flipped without a full snapshot (e.g. "ADC MIC Left Switch"). */
        u32 want = 0, v0 = 0, v1 = 0;
        const char *a;
        int k;
        if (argc < 4) {
            put("ctl: set needs numid and a value\n");
            sys3(NR_close, fd, 0, 0);
            return 1;
        }
        a = argv[2];
        while (*a >= '0' && *a <= '9')
            want = want * 10 + (u32)(*a++ - '0');
        a = argv[3];
        while (*a >= '0' && *a <= '9')
            v0 = v0 * 10 + (u32)(*a++ - '0');
        if (argc >= 5) {
            a = argv[4];
            while (*a >= '0' && *a <= '9')
                v1 = v1 * 10 + (u32)(*a++ - '0');
        }
        for (k = 0; k < used && k < 64; k++) {
            if (ids[k].numid != want)
                continue;
            memset_(&val, 0, sizeof val);
            val.id = ids[k];
            rc = sys3(NR_ioctl, fd, (s32)CTL_READ, (s32)&val);
            put("ctl: read ");
            puti((s32)want);
            put(" rc=");
            puti(rc);
            val.value[0] = v0;
            /* only touch value[1] for stereo controls: with count==1 the extra
             * word made the kernel accept the write and keep the old value. */
            if (v1)
                val.value[1] = v1;
            rc = sys3(NR_ioctl, fd, (s32)CTL_WRITE, (s32)&val);
            put(" write rc=");
            puti(rc);
            /* read back: a control can accept a write and still report the old
             * value (volatile, or the widget is powered down) */
            {
                static struct ctl_value chk;
                int rc2;
                memset_(&chk, 0, sizeof chk);
                chk.id = ids[k];
                rc2 = sys3(NR_ioctl, fd, (s32)CTL_READ, (s32)&chk);
                put(" readback rc=");
                puti(rc2);
                put(" v0=");
                puti((s32)chk.value[0]);
                put(" v1=");
                puti((s32)chk.value[1]);
            }
            put("\n");
            sys3(NR_close, fd, 0, 0);
            return rc == 0 ? 0 : 1;
        }
        put("ctl: numid not found\n");
        sys3(NR_close, fd, 0, 0);
        return 1;
    }

    if (eq(cmd, "info")) {
        /* find the size this kernel wants for ELEM_INFO, then dump access
         * flags and ranges for every control (or just the numids given). */
        static struct ctl_info inf;
        unsigned sz = 0, cand;
        int k;
        for (cand = 200; cand <= 1200; cand += 4) {
            memset_(&inf, 0, sizeof inf);
            rc = sys3(NR_ioctl, fd, (s32)ALSA_IOC(3, 'U', 0x11, cand), (s32)&inf);
            if (rc != -25) {
                sz = cand;
                break;
            }
        }
        put("ctl: info size=");
        puti((s32)sz);
        put("\n");
        if (!sz) {
            sys3(NR_close, fd, 0, 0);
            return 1;
        }
        for (k = 0; k < used && k < 64; k++) {
            memset_(&inf, 0, sizeof inf);
            inf.id = ids[k];
            rc = sys3(NR_ioctl, fd, (s32)ALSA_IOC(3, 'U', 0x11, sz), (s32)&inf);
            put("  ");
            puti((s32)ids[k].numid);
            put(" ");
            ids[k].name[43] = 0;
            put(ids[k].name);
            put(" rc=");
            puti(rc);
            if (rc == 0) {
                put(" type=");
                puti((s32)inf.type);
                put(" access=0x");
                {
                    static const char hex[] = "0123456789abcdef";
                    int sh;
                    for (sh = 28; sh >= 0; sh -= 4) {
                        u8 d = (u8)((inf.access >> sh) & 0xf);
                        char c[2];
                        c[0] = hex[d];
                        c[1] = 0;
                        put(c);
                    }
                }
                put(" count=");
                puti((s32)inf.count);
                put(" min=");
                puti(inf.min);
                put(" max=");
                puti(inf.max);
                put(" step=");
                puti(inf.step);
            }
            put("\n");
        }
        sys3(NR_close, fd, 0, 0);
        return 0;
    }

    put("ctl: usage: ctl_probe list|dump <file>|replay <file>\n");
    sys3(NR_close, fd, 0, 0);
    return 1;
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
