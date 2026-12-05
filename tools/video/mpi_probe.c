/*
 * mpi_probe.c - smallest possible librockit MPI client.
 *
 * Purpose: prove, on the camera, that the RK MPI runtime can be brought up from
 * OUR process (not baize_eufy's), using the device's own librockit.so. Nothing
 * is captured and no channel is created - just SYS_Init / SYS_Exit and the
 * version/state handshake. Everything else (VI, VENC, bind, GetStream) is added
 * one call at a time on top of this, so a failure points at one call.
 *
 * Build: see build.sh. It links the DEVICE's librockit.so by absolute path with
 * -nostdlib -nostartfiles and an explicit interpreter, exactly like
 * tools/audio/build.sh - the host has no uClibc sysroot and never needs one.
 *
 * Runs freestanding: raw write/exit_group syscalls, no libc, no stdio.
 */
typedef int s32;
typedef unsigned int u32;
typedef unsigned long u32p;

extern int RK_MPI_SYS_Init(void);
extern int RK_MPI_SYS_Exit(void);

/* ---- freestanding runtime (raw syscalls only) ------------------------- */
static s32 sys_write(s32 fd, const void *buf, u32 len)
{
    register s32 r0 __asm__("r0") = fd;
    register const void *r1 __asm__("r1") = buf;
    register u32 r2 __asm__("r2") = len;
    register s32 r7 __asm__("r7") = 4; /* __NR_write */
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}

static u32 slen(const char *s)
{
    u32 n = 0;
    while (s[n])
        n++;
    return n;
}

static void put(const char *s) { sys_write(1, s, slen(s)); }

static void puti(s32 v)
{
    char b[12];
    int i = 11;
    u32 u = (v < 0) ? (u32)(-v) : (u32)v;
    b[i] = '\0';
    do {
        b[--i] = (char)('0' + (u % 10));
        u /= 10;
    } while (u);
    if (v < 0)
        b[--i] = '-';
    put(&b[i]);
}

int real_main(int argc, char **argv)
{
    s32 rc;
    (void)argc;
    (void)argv;

    put("mpi_probe: calling RK_MPI_SYS_Init()\n");
    rc = RK_MPI_SYS_Init();
    put("mpi_probe: SYS_Init rc=");
    puti(rc);
    put("\n");

    if (rc != 0) {
        put("mpi_probe: MPI runtime not usable from this process yet\n");
        return 1;
    }

    rc = RK_MPI_SYS_Exit();
    put("mpi_probe: SYS_Exit rc=");
    puti(rc);
    put("\n");
    return 0;
}

/* Naked entry: argc from [sp], argv from sp+4. Reading sp inside an ordinary C
 * function is wrong - the compiler pushes registers first (see memory-bank). */
__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile(
        "ldr    r0, [sp]        \n\t"
        "add    r1, sp, #4      \n\t"
        "bl     real_main       \n\t"
        "mov    r7, #248        \n\t" /* __NR_exit_group */
        "svc    #0              \n\t"
        "b      .               \n\t");
}
