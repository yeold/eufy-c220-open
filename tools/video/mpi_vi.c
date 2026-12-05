/*
 * mpi_vi.c - bring up VI (and later VENC) from our own process, against the
 * camera's librockit.so, using Rockchip's public rockit MPI headers.
 *
 * The headers in ./include/ come from the public luckfox-pico tree
 * (media/rockit/rockit/mpi/sdk/include), the same 2025 rockit lineage as the
 * camera's library (rockit version: git-432e70d13, built 2025-03-04). They are
 * used here as a hypothesis: every call prints its return code so the device
 * tells us which struct or which call is wrong, one step at a time.
 *
 * Verbs:
 *   mpi_vi sizes    - print sizeof the structs we are going to pass
 *   mpi_vi devattr  - RK_MPI_VI_GetDevAttr(0) and report whether it is configured
 *   mpi_vi probe    - GetDevAttr; if unconfigured SetDevAttr+EnableDev; then a
 *                     VI channel at SIZE, EnableChn, one GetChnFrame, teardown
 *
 * Freestanding: no libc. memset/memcpy are provided here because -nostdlib
 * means the compiler-generated calls have nothing to bind to.
 */
#include <stddef.h>
#include "rk_mpi_vi.h"
#include "rk_comm_vi.h"
#include "rk_comm_video.h"
#include "rk_errno.h"

typedef int s32;
typedef unsigned int u32;

/* Declared here rather than including rk_mpi_sys.h: that header pulls in
 * rk_debug.h -> <stdio.h>, and this tool is built freestanding (-nostdlib, no
 * libc headers in the cross toolchain). We only need these two entry points. */
extern int RK_MPI_SYS_Init(void);
extern int RK_MPI_SYS_Exit(void);

/* ---- freestanding runtime --------------------------------------------- */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--)
        *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}

static s32 sys_write(s32 fd, const void *buf, u32 len)
{
    register s32 r0 __asm__("r0") = fd;
    register const void *r1 __asm__("r1") = buf;
    register u32 r2 __asm__("r2") = len;
    register s32 r7 __asm__("r7") = 4;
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

/* Print one result line: "<label> rc=<dec> <hex>" */
static void rc_line(const char *label, s32 rc)
{
    put(label);
    put(" rc=");
    puti(rc);
    put(" ");
    puthex((u32)rc);
    put("\n");
}

static void str_copy(char *d, const char *s, u32 max)
{
    u32 i = 0;
    for (; s[i] && i + 1 < max; i++)
        d[i] = s[i];
    d[i] = 0;
}

/* ---- VI ----------------------------------------------------------------- */
#define VI_SIZE_W 2304
#define VI_SIZE_H 1296
#define VI_FPS    15

static s32 vi_fill_dev_attr(VI_DEV_ATTR_S *a)
{
    memset(a, 0, sizeof(*a));
    a->enIntfMode = VI_MODE_MIPI;
    a->enWorkMode = VI_WORK_MODE_1Multiplex;
    a->enDataSeq = VI_DATA_SEQ_YUYV;
    a->enInputDataType = VI_DATA_TYPE_YUV;
    a->stMaxSize.u32Width = VI_SIZE_W;
    a->stMaxSize.u32Height = VI_SIZE_H;
    a->enDataRate = DATA_RATE_X1;
    a->enPixFmt = RK_FMT_YUV420SP;
    a->enMemMode = VI_RAW_MEM_COMPACT;
    a->enBufType = VI_V4L2_MEMORY_TYPE_MMAP;
    a->u32BufCount = 4;
    a->enHdrMode = VI_MODE_NORMAL;
    return 0;
}

static s32 vi_fill_chn_attr(VI_CHN_ATTR_S *a, const char *entity)
{
    memset(a, 0, sizeof(*a));
    a->stSize.u32Width = VI_SIZE_W;
    a->stSize.u32Height = VI_SIZE_H;
    a->enPixelFormat = RK_FMT_YUV420SP;
    a->enDynamicRange = DYNAMIC_RANGE_SDR8;
    a->enVideoFormat = VIDEO_FORMAT_LINEAR;
    a->enCompressMode = COMPRESS_MODE_NONE;
    a->bMirror = RK_FALSE;
    a->bFlip = RK_FALSE;
    a->u32Depth = 0;
    a->stFrameRate.s32SrcFrameRate = VI_FPS;
    a->stFrameRate.s32DstFrameRate = VI_FPS;
    a->enAllocBufType = VI_ALLOC_BUF_TYPE_INTERNAL;
    a->stIspOpt.u32BufCount = 4;
    a->stIspOpt.enCaptureType = VI_V4L2_CAPTURE_TYPE_VIDEO_CAPTURE_MPLANE;
    a->stIspOpt.enMemoryType = VI_V4L2_MEMORY_TYPE_MMAP;
    a->stIspOpt.stMaxSize.u32Width = VI_SIZE_W;
    a->stIspOpt.stMaxSize.u32Height = VI_SIZE_H;
    a->stIspOpt.stWindow.s32X = 0;
    a->stIspOpt.stWindow.s32Y = 0;
    a->stIspOpt.stWindow.u32Width = VI_SIZE_W;
    a->stIspOpt.stWindow.u32Height = VI_SIZE_H;
    str_copy(a->stIspOpt.aEntityName, entity, MAX_VI_ENTITY_NAME_LEN);
    return 0;
}

static int do_devattr(VI_DEV_ATTR_S *dev, int *configured)
{
    s32 rc = RK_MPI_VI_GetDevAttr(0, dev);
    rc_line("VI_GetDevAttr(0)", rc);
    if (rc == RK_ERR_VI_NOT_CONFIG) {
        put("VI dev 0 is NOT configured\n");
        *configured = 0;
        return 0;
    }
    if (rc != RK_SUCCESS) {
        put("VI dev 0 unusable\n");
        return -1;
    }
    put("VI dev 0 is configured: mode=");
    puti((s32)dev->enIntfMode);
    put(" workmode=");
    puti((s32)dev->enWorkMode);
    put(" max=");
    puti((s32)dev->stMaxSize.u32Width);
    put("x");
    puti((s32)dev->stMaxSize.u32Height);
    put(" pixfmt=");
    puti((s32)dev->enPixFmt);
    put("\n");
    *configured = 1;
    return 0;
}

static int cmd_sizes(void)
{
    put("sizeof VI_DEV_ATTR_S      = ");
    puti((s32)sizeof(VI_DEV_ATTR_S));
    put("\nsizeof VI_CHN_ATTR_S      = ");
    puti((s32)sizeof(VI_CHN_ATTR_S));
    put("\nsizeof VIDEO_FRAME_INFO_S = ");
    puti((s32)sizeof(VIDEO_FRAME_INFO_S));
    put("\nsizeof VI_ISP_OPT_S       = ");
    puti((s32)sizeof(VI_ISP_OPT_S));
    put("\n");
    return 0;
}

static int cmd_devattr(void)
{
    VI_DEV_ATTR_S dev;
    int configured = 0;
    s32 rc = RK_MPI_SYS_Init();
    rc_line("SYS_Init", rc);
    if (rc != RK_SUCCESS)
        return 1;
    if (do_devattr(&dev, &configured) != 0) {
        RK_MPI_SYS_Exit();
        return 1;
    }
    RK_MPI_SYS_Exit();
    return 0;
}

static int cmd_probe(const char *entity, s32 chn_id, int userstart)
{
    VI_DEV_ATTR_S dev;
    VI_CHN_ATTR_S chn;
    VIDEO_FRAME_INFO_S frame;
    int configured = 0;
    s32 rc;

    rc = RK_MPI_SYS_Init();
    rc_line("SYS_Init", rc);
    if (rc != RK_SUCCESS)
        return 1;

    if (do_devattr(&dev, &configured) != 0)
        goto out_sys;

    /* An already-"configured" dev that reports all-zero attributes is a stub
     * answer, not a real configuration: force the setup path in that case. */
    if (configured && dev.stMaxSize.u32Width == 0) {
        put("dev reports configured but attributes are empty -> forcing setup\n");
        configured = 0;
    }

    if (!configured) {
        vi_fill_dev_attr(&dev);
        rc = RK_MPI_VI_SetDevAttr(0, &dev);
        rc_line("VI_SetDevAttr(0)", rc);
        if (rc != RK_SUCCESS)
            goto out_sys;
        rc = RK_MPI_VI_EnableDev(0);
        rc_line("VI_EnableDev(0)", rc);
        if (rc != RK_SUCCESS)
            goto out_sys;
    }

    {
        VI_DEV_BIND_PIPE_S bind;
        memset(&bind, 0, sizeof(bind));
        bind.u32Num = 1;
        bind.PipeId[0] = 0;
        bind.bDataOffline = RK_FALSE;
        bind.bUserStartPipe[0] = userstart ? RK_TRUE : RK_FALSE;
        rc = RK_MPI_VI_SetDevBindPipe(0, &bind);
        rc_line("VI_SetDevBindPipe(0 -> pipe0)", rc);
    }

    if (userstart) {
        VI_PIPE_ATTR_S pipe;
        memset(&pipe, 0, sizeof(pipe));
        pipe.bIspBypass = RK_FALSE;
        pipe.u32MaxW = VI_SIZE_W;
        pipe.u32MaxH = VI_SIZE_H;
        pipe.enPixFmt = RK_FMT_YUV420SP;
        pipe.enCompressMode = COMPRESS_MODE_NONE;
        pipe.enBitWidth = DATA_BITWIDTH_8;
        pipe.stFrameRate.s32SrcFrameRate = VI_FPS;
        pipe.stFrameRate.s32DstFrameRate = VI_FPS;
        pipe.enMemMode = VI_RAW_MEM_COMPACT;
        pipe.enHdrMode = VI_MODE_NORMAL;
        rc = RK_MPI_VI_CreatePipe(0, &pipe);
        rc_line("VI_CreatePipe(pipe0)", rc);
        if (rc != RK_SUCCESS && rc != RK_ERR_EXIST)
            goto out_sys;
        rc = RK_MPI_VI_StartPipe(0);
        rc_line("VI_StartPipe(pipe0)", rc);
        if (rc != RK_SUCCESS && rc != RK_ERR_EXIST)
            goto out_sys;
    }

    vi_fill_chn_attr(&chn, entity);
    put("entity ");
    put(entity);
    put(" chn ");
    puti(chn_id);
    put("\n");
    rc = RK_MPI_VI_SetChnAttr(0, chn_id, &chn);
    rc_line("VI_SetChnAttr(pipe0)", rc);
    if (rc != RK_SUCCESS)
        goto out_sys;

    rc = RK_MPI_VI_EnableChn(0, chn_id);
    rc_line("VI_EnableChn(pipe0,chn0)", rc);
    if (rc != RK_SUCCESS)
        goto out_sys;

    rc = RK_MPI_VI_GetChnFrame(0, chn_id, &frame, 2000);
    rc_line("VI_GetChnFrame(2000ms)", rc);
    if (rc == RK_SUCCESS) {
        put("frame: ");
        puti((s32)frame.stVFrame.u32Width);
        put("x");
        puti((s32)frame.stVFrame.u32Height);
        put(" fmt=");
        puti((s32)frame.stVFrame.enPixelFormat);
        put(" seq=");
        puti((s32)frame.stVFrame.u32TimeRef);
        put(" mb=");
        puthex((u32)frame.stVFrame.pMbBlk);
        put("\n");
        RK_MPI_VI_ReleaseChnFrame(0, chn_id, &frame);
    }

    RK_MPI_VI_DisableChn(0, chn_id);
    if (userstart) {
        RK_MPI_VI_StopPipe(0);
        RK_MPI_VI_DestroyPipe(0);
    }
    if (!configured)
        RK_MPI_VI_DisableDev(0);

out_sys:
    RK_MPI_SYS_Exit();
    return 0;
}

int real_main(int argc, char **argv)
{
    const char *verb = (argc >= 2) ? argv[1] : "sizes";

    if (verb[0] == 's')
        return cmd_sizes();
    if (verb[0] == 'd' && verb[1] == 'e' && verb[2] == 'v')
        return cmd_devattr();
    if (verb[0] == 'p') {
        int usr = (verb[5] == '_' && verb[6] == 'u'); /* "probe_usr" */
        const char *entity = (argc >= 3) ? argv[2] : "rkisp_mainpath";
        s32 chn_id = (argc >= 4) ? (s32)(argv[3][0] - '0') : 0;
        return cmd_probe(entity, chn_id, usr);
    }

    put("usage: mpi_vi sizes|devattr|probe|probe_usr [entity] [chn]\n");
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
