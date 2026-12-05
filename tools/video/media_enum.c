/*
 * media_enum.c - list the media controller graph of /dev/media0.
 *
 * Why: librkaiq's sysctl_init() wants the *sensor entity name*, not a driver
 * name. On this SoC that is normally something like "m00_b_os03b10 4-0036",
 * not "os03b10", and passing the wrong name crashes AIQ instead of failing
 * cleanly. This tool prints every entity so we can hand AIQ the right string.
 *
 * Structures and ioctl numbers are hand-declared (freestanding build, no kernel
 * headers); sizes match linux/media.h (both structs are 256 bytes).
 *
 * Usage: media_enum [dev]        default /dev/media0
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

#define IOC(dir, type, nr, size)                                             \
    ((unsigned long)(((dir) << 30) | ((size) << 16) | ((type) << 8) | (nr)))
#define IOWR(type, nr, size) IOC(3, type, nr, size)

#define MEDIA_ENT_ID_FLAG_NEXT 0x80000000u

struct media_device_info {
    char driver[16];
    char model[32];
    char serial[40];
    char bus_info[32];
    u32 media_version;
    u32 hw_revision;
    u32 driver_version;
    u32 reserved[31];
};

struct media_entity_desc {
    u32 id;
    char name[32];
    u32 type;
    u32 revision;
    u32 flags;
    u32 group_id;
    u16 pads;
    u16 links;
    u32 reserved[4];
    union {
        struct {
            u32 major;
            u32 minor;
        } dev;
        struct {
            u32 card;
            u32 device;
            u32 subdevice;
        } alsa;
        struct {
            u32 major;
            u32 minor;
        } v4l;
        struct {
            u32 major;
            u32 minor;
        } fb;
        int dvb;
        u8 raw[184];
    };
};

int real_main(int argc, char **argv)
{
    const char *dev = (argc >= 2) ? argv[1] : "/dev/media0";
    struct media_device_info info;
    struct media_entity_desc ent;
    int fd, rc, n = 0;

    put("sizeof info=");
    puti((s32)sizeof(info));
    put(" ent=");
    puti((s32)sizeof(ent));
    put("\n");

    fd = sys3(5 /* open */, (s32)dev, 2 /* O_RDWR */, 0);
    put("open ");
    put(dev);
    put(" -> ");
    puti(fd);
    put("\n");
    if (fd < 0)
        return 1;

    memset(&info, 0, sizeof(info));
    rc = sys3(54 /* ioctl */, fd, (s32)IOWR('|', 0, sizeof(info)), (s32)&info);
    put("DEVICE_INFO rc=");
    puti(rc);
    if (rc == 0) {
        put(" driver=");
        put(info.driver);
        put(" model=");
        put(info.model);
        put("\n");
    } else {
        put("\n");
    }

    {
        u32 next = MEDIA_ENT_ID_FLAG_NEXT; /* id 0 + NEXT = first entity */
        for (;;) {
            u32 id;
            memset(&ent, 0, sizeof(ent));
            ent.id = next;
        rc = sys3(54, fd, (s32)IOWR('|', 1, sizeof(ent)), (s32)&ent);
        if (rc != 0)
            break;
        next = (ent.id & ~MEDIA_ENT_ID_FLAG_NEXT) | MEDIA_ENT_ID_FLAG_NEXT;
        id = ent.id & ~MEDIA_ENT_ID_FLAG_NEXT;
        put("  [");
        puti((s32)id);
        put("] type=");
        puthex(ent.type);
        put(" pads=");
        puti((s32)ent.pads);
        put(" links=");
        puti((s32)ent.links);
        put(" name=");
        put(ent.name);
        put("\n");
            n++;
            if (n > 60)
                break;
        }
    }

    put("entities: ");
    puti(n);
    put("\n");
    sys3(6 /* close */, fd, 0, 0);
    return 0;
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
