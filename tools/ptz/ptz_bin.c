/*
 * ptz_bin - freestanding ARM tool to drive the eufy C220 pan/tilt motors.
 *
 * No libc, no PT_INTERP: linked -nostdlib -static so it runs on the device's
 * uClibc rootfs (there is no aarch32 glibc there, and we have no uClibc
 * toolchain). We only need open/close/ioctl/read/write/atoi/puts, all of which
 * are trivial raw syscalls on ARM.
 *
 * Everything below was recovered statically:
 *   - motor_drv.ko  : ioctl type 0x6d, dispatch on cmd & 0xff, subcommands
 *                     1,2,4,6,8,99; INIT does _copy_from_user of 0x5c bytes
 *                     then motor_gpio_init() on 8 GPIOs.
 *   - baize_eufy PAL: the 92-byte config struct is 8 consecutive ints laid out
 *                     in memory +0x40..+0x54 and copied to +0x38..+0x54, so
 *                     the GPIO numbers live at payload int[14..21], interleaved
 *                     H,V per winding:
 *                       +0x38 H72  +0x3c V68  +0x40 H73  +0x44 V69
 *                       +0x48 H74  +0x4c V70  +0x50 H75  +0x54 V71
 *                     (matches config/tl_motor.json exactly).
 *                     GO takes 16 bytes: {axis, homing-flag, speed, steps};
 *                     speed is int[2], not a byte, and is a percentage of
 *                     INIT int[2]/int[3] piped through a 200 pps driver cap.
 *                     Full field map: motor_drv_re.md.
 *
 * Build: ./build.sh
 */

typedef unsigned int u32;
typedef int s32;
typedef unsigned char u8;

#define O_RDWR 2
#define O_RDONLY 0

/* ---- raw syscalls (ARM EABI, r7 = number, r0 = return) ---- */
static inline s32 sys_open(const char *p, s32 flags, s32 mode) {
    register s32 r0 __asm__("r0") = (s32)p;
    register s32 r1 __asm__("r1") = flags;
    register s32 r2 __asm__("r2") = mode;
    register s32 r7 __asm__("r7") = 5; /* __NR_open */
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_close(s32 fd) {
    register s32 r0 __asm__("r0") = fd;
    register s32 r7 __asm__("r7") = 6;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return r0;
}
static inline s32 sys_ioctl(s32 fd, unsigned long cmd, unsigned long arg) {
    register s32 r0 __asm__("r0") = fd;
    register unsigned long r1 __asm__("r1") = cmd;
    register unsigned long r2 __asm__("r2") = arg;
    register s32 r7 __asm__("r7") = 54; /* __NR_ioctl */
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

/* ---- tiny helpers (no libc) ---- */
static void puts_(const char *s) {
    u32 n = 0;
    while (s[n]) n++;
    sys_write(1, s, n);
}
/* Divide by 10 without pulling in libgcc's __aeabi_idivmod (which needs
   raise() and therefore errno/libc). umull makes this a single wide multiply. */
static u32 div10_(u32 n) {
    unsigned long long p = (unsigned long long)n * 0xCCCCCCCDULL;
    return (u32)(p >> 35);
}
static void puti_(s32 v) {
    char buf[12];
    int i = 11;
    u32 u, q, r;
    buf[i--] = 0;
    u = (v < 0) ? (u32)(-v) : (u32)v;
    if (u == 0) buf[i--] = '0';
    while (u > 0) {
        q = div10_(u);
        r = u - q * 10;
        buf[i--] = (char)('0' + r);
        u = q;
    }
    if (v < 0) buf[i--] = '-';
    puts_(&buf[i + 1]);
}
static s32 atoi_(const char *s) {
    s32 v = 0, neg = 0;
    while (*s == ' ') s++;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ---- ioctl command numbers ---- */
#define MOTOR_INIT      0x6d01u
#define MOTOR_POS_GET   0x6d02u
#define MOTOR_GO        0x6d03u
#define MOTOR_STOP      0x6d05u
#define MOTOR_HOME      0x6d06u   /* arg: 0=h,1=v,2=both - drives to zero, sets reset flag */
#define MOTOR_REMAIN    0x6d08u
#define MOTOR_VERSION   0x6d63u

#define DEVPATH "/dev/motor"

/* 92-byte INIT payload: int[23] (0x5c). GPIOs live at int[7..14]. */
static u32 init_cfg[23];

static void build_init_cfg(void) {
    int i;
    for (i = 0; i < 23; i++) init_cfg[i] = 0;

    /* The driver _copy_from_user()s these 92 bytes straight over
       g_motor_status, so payload int[k] IS the int at g_motor_status+4k.
       Per-axis fields are INTERLEAVED: axis 0 at +off, axis 1 at +off+4.
       See motor_drv_re.md for the disassembly backing every line. */

    /* travel limits in steps: 352 deg / 75 deg at 11.377 steps/deg
       (tl_motor.json stepsPerDegree 11377 == milli-steps/deg) */
    init_cfg[0]  = 4004;   /* +0x00  H limit (clamps the position counter) */
    init_cfg[1]  = 853;    /* +0x04  V limit */

    /* max pps: pps = GO_speed * this / 100, driver-capped at 200 pps */
    init_cfg[2]  = 800;    /* +0x08  H maxPpsHz */
    init_cfg[3]  = 800;    /* +0x0c  V maxPpsHz */

    init_cfg[4]  = 11377;  /* +0x10  H min-move deadband, milli-steps */
    init_cfg[5]  = 11377;  /* +0x14  V  (the vendor passes stepsPerDegree here) */
    init_cfg[6]  = 11377;  /* +0x18  H warm-up region, milli-steps */
    init_cfg[7]  = 11377;  /* +0x1c  V */

    init_cfg[8]  = 0;      /* +0x20  H homing bound A (unused: GO int[1]==0) */
    init_cfg[9]  = 0;      /* +0x24  V */
    init_cfg[10] = 4004;   /* +0x28  H limitMaxAngle in steps (352 deg) */
    init_cfg[11] = 853;    /* +0x2c  V (75 deg) */

    init_cfg[12] = 0;      /* +0x30  H extra uncounted pulses after a reversal */
    init_cfg[13] = 0;      /* +0x34  V */

    /* GPIOs are interleaved H,V per winding: +0x38,0x3c,0x40,...,0x54
       (tl_motor.json: H 72,73,74,75  V 68,69,70,71)
       NOTE: the vendor swaps windings 1 and 3 when the board-version ADC
       (/sys/bus/iio/devices/iio:device0/in_voltage0_raw) lands in one of its
       "reverse" bands; this unit reads 914, i.e. inside the 879-946 band, so the
       app would send 72,68,75,71,74,70,73,69. Both orders turn smoothly and only
       the positive direction is mirrored, so we keep the JSON order and fix
       direction in apiPTZ instead. See vendor_motor_payloads.md. */
    init_cfg[14] = 72; init_cfg[15] = 68;   /* winding 0 */
    init_cfg[16] = 73; init_cfg[17] = 69;   /* winding 1 */
    init_cfg[18] = 74; init_cfg[19] = 70;   /* winding 2 */
    init_cfg[20] = 75; init_cfg[21] = 71;   /* winding 3 */

    init_cfg[22] = 1;      /* +0x58  moveMode (tl_motor.json "moveMode": 1) */
}

static s32 open_motor(void) {
    s32 fd = sys_open(DEVPATH, O_RDWR, 0);
    if (fd < 0) {
        puts_("error: cannot open " DEVPATH " (errno ");
        puti_(fd);
        puts_(")\n");
    }
    return fd;
}

static int cmd_init(void) {
    s32 fd = open_motor();
    s32 r;
    if (fd < 0) return 1;
    build_init_cfg();
    r = sys_ioctl(fd, MOTOR_INIT, (unsigned long)init_cfg);
    sys_close(fd);
    if (r < 0) { puts_("INIT failed: "); puti_(r); puts_("\n"); return 1; }
    puts_("INIT ok\n");
    return 0;
}

static int cmd_home(s32 axis) {
    s32 fd, r;
    u32 a = (u32)axis;
    fd = open_motor();
    if (fd < 0) return 1;
    r = sys_ioctl(fd, MOTOR_HOME, (unsigned long)&a);
    sys_close(fd);
    if (r < 0) { puts_("HOME failed: "); puti_(r); puts_("\n"); return 1; }
    puts_("HOME started axis="); puti_(axis);
    puts_(" (drives to zero; needs the mechanism to stall at the stop)\n");
    return 0;
}

static int cmd_pos(void) {
    s32 fd, r;
    u8 buf[12];
    fd = open_motor();
    if (fd < 0) return 1;
    r = sys_ioctl(fd, MOTOR_POS_GET, (unsigned long)buf);
    sys_close(fd);
    if (r < 0) { puts_("POS failed: "); puti_(r); puts_("\n"); return 1; }
    /* 12 bytes: byte[0] horizontal state, byte[1] vertical state,
       int[1] horizontal position, int[2] vertical position */
    puts_("h_state="); puti_(buf[0]);
    puts_(" v_state="); puti_(buf[1]);
    puts_(" h_pos="); puti_((s32)(buf[4] | (buf[5] << 8) | (buf[6] << 16) | (buf[7] << 24)));
    puts_(" v_pos="); puti_((s32)(buf[8] | (buf[9] << 8) | (buf[10] << 16) | (buf[11] << 24)));
    puts_("\n");
    return 0;
}

static int cmd_stop(void) {
    s32 fd = open_motor();
    s32 r;
    if (fd < 0) return 1;
    r = sys_ioctl(fd, MOTOR_STOP, 0);
    sys_close(fd);
    if (r < 0) { puts_("STOP failed: "); puti_(r); puts_("\n"); return 1; }
    puts_("STOP ok\n");
    return 0;
}

static int cmd_status(void) {
    /* 0x6d06 is a HOMING command, not a read (motor_ioctl+0x384). Reading state
       is MOTOR_POS_GET; keep this as an alias so old habits do not home the cam. */
    return cmd_pos();
}

static int cmd_ver(void) {
    s32 fd = open_motor();
    s32 r;
    u8 buf[4];
    int i;
    if (fd < 0) return 1;
    for (i = 0; i < 4; i++) buf[i] = 0;
    r = sys_ioctl(fd, MOTOR_VERSION, (unsigned long)buf);
    sys_close(fd);
    if (r < 0) { puts_("GET_VERSION failed: "); puti_(r); puts_("\n"); return 1; }
    puts_("version: ");
    puti_(buf[0]); puts_("."); puti_(buf[1]); puts_("."); puti_(buf[2]);
    puts_("\n");
    return 0;
}

/* GO: 16-byte payload = four 32-bit ints (motor_ioctl+0x12e, subcmd 3):
     int[0] axis  : indexes g_motor_status/hrtimer (0=h,1=v). Unchecked by the
                    driver, so only 0/1 are safe.
     int[1] flag  : only the low byte is used, and only as the HOMING direction
                    flag (+0x5d), which is read solely while +0x5e is set. For a
                    normal move it is dead. Keep 0: non-zero also enables the
                    +0x20/+0x28 bound checks in motor_timer_fn.
     int[2] speed : pps = speed * INIT_int[2] / 100            (driver caps 200)
     int[3] steps : signed RELATIVE step count. 0 -> return 0, no motion.
   Sending the speed in int[1] (which this tool used to do) leaves int[2] == 0,
   the timer period becomes 0, the hrtimer is never re-armed and exactly one
   pulse is emitted per GO call. */
static int cmd_go(s32 axis, s32 steps, s32 speed, s32 mode) {
    s32 fd;
    s32 r;
    u32 p[4];
    if (axis != 0 && axis != 1) { puts_("axis must be 0 (horizontal) or 1 (vertical)\n"); return 1; }
    if (speed <= 0) speed = 100;
    if (speed > 255) speed = 255;
    fd = open_motor();
    if (fd < 0) return 1;
    p[0] = (u32)axis;
    p[1] = (u32)(mode & 0xff);  /* homing direction flag; must stay 0 for GO */
    p[2] = (u32)speed;
    p[3] = (u32)steps;   /* signed: a negative target drives the other way */
    if (p[3] == 0) p[3] = 1;
    r = sys_ioctl(fd, MOTOR_GO, (unsigned long)p);
    sys_close(fd);
    if (r < 0) { puts_("GO failed: "); puti_(r); puts_("\n"); return 1; }
    puts_("GO ok axis="); puti_(axis); puts_(" steps="); puti_(steps);
    puts_(" speed="); puti_(speed); puts_(" mode="); puti_(mode); puts_("\n");
    return 0;
}

static inline void sys_exit_group(s32 code) {
    register s32 r0 __asm__("r0") = code;
    register s32 r7 __asm__("r7") = 248; /* __NR_exit_group */
    __asm__ volatile("svc 0" : : "r"(r0), "r"(r7) : "memory");
    __builtin_unreachable();
}

extern int real_main(int argc, char **argv);

/*
 * Entry point. This MUST be naked.
 *
 * The previous version read sp from an inline asm block inside an ordinary C
 * function, but the compiler emitted `push {r7, lr}` before the asm, so sp
 * pointed at the saved registers rather than at [argc][argv..]. argc therefore
 * read a garbage/zero word, the `argc < 2` branch was taken every time, and
 * every invocation - including `ptz_bin ver` - printed the usage text and
 * exited 1. Found on hardware 2026-11-29; the disassembly that proved it was
 *
 *     104c0:  b580        push {r7, lr}      <- sp moved before it was read
 *     104c2:  466b        mov  r3, sp
 *     104c4:  6818        ldr  r0, [r3, #0]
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
    u32 r;
    (void)r;
    if (argc < 2) {
        puts_("usage: ptz_bin init|pos|stop|home <0|1|2>|ver|go <axis 0|1> <steps> [speed] [mode]\n");
        return 1;
    }
    if (streq(argv[1], "init"))   return cmd_init();
    if (streq(argv[1], "pos"))    return cmd_pos();
    if (streq(argv[1], "stop"))   return cmd_stop();
    if (streq(argv[1], "status")) return cmd_status();
    if (streq(argv[1], "ver"))    return cmd_ver();
    if (streq(argv[1], "home"))   return cmd_home(argc > 2 ? atoi_(argv[2]) : 2);
    if (streq(argv[1], "go")) {
        if (argc < 4) { puts_("go needs <axis> <steps> [speed] [mode]\n"); return 1; }
        return cmd_go(atoi_(argv[2]), atoi_(argv[3]),
                      argc > 4 ? atoi_(argv[4]) : 0,
                      argc > 5 ? atoi_(argv[5]) : 0);
    }
    puts_("unknown command: "); puts_(argv[1]); puts_("\n");
    return 1;
}
