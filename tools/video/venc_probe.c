/*
 * venc_probe.c - encode one synthetic NV12 frame to H.264 with RK MPI VENC.
 *
 * Why: there is no V4L2 M2M encoder node on this device (the video4linux list
 * is stream_cif_*, rkisp_*, rkcif_* only), so the only way to turn captured NV12
 * into a stream is /dev/mpi/venc via librockit. VI was refused with EBUSY, but
 * VENC is a separate channel; this tool answers whether the encoder works at
 * all, with no capture path involved.
 *
 * It builds a gradient frame in an MPI media buffer, sends it once, and writes
 * whatever comes back to a file, so a success is visible as a non-empty Annex-B
 * stream whose first bytes are 00 00 00 01 67 (SPS).
 *
 * Usage: venc_probe [outfile] [frames]     default /mnt/sdcard/venc.h264 5
 */
#include <stddef.h>
#include "rk_common.h"
#include "rk_comm_video.h"
#include "rk_comm_venc.h"
#include "rk_comm_rc.h"
#include "rk_comm_mb.h"
#include "rk_errno.h"

typedef int s32;
typedef unsigned int u32;

#define W 1280
#define H 720
#define VIRW 1280
#define VIRH 720
#define FRAME_SIZE (VIRW * VIRH * 3 / 2)

/* declared here rather than including rk_mpi_sys.h / rk_debug.h, which pull in
 * <stdio.h>; this tool is built freestanding */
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
static void rc_line(const char *l, int rc)
{
    put(l);
    put(" rc=");
    puti(rc);
    put(" ");
    puthex((u32)rc);
    put("\n");
}

extern int __uClibc_main(int (*main)(int, char **, char **), int argc,
                         char **argv, void (*init)(void), void (*fini)(void),
                         void (*rtld_fini)(void), void *stack_end);

int real_main(int argc, char **argv, char **envp)
{
    const char *out = (argc >= 2) ? argv[1] : "/mnt/sdcard/venc.h264";
    int want = 5;
    if (argc >= 3) {
        const char *v = argv[2];
        want = 0;
        while (*v >= '0' && *v <= '9')
            want = want * 10 + (*v++ - '0');
        if (want <= 0)
            want = 5;
    }
    VENC_CHN_ATTR_S attr;
    VENC_RECV_PIC_PARAM_S recv;
    VIDEO_FRAME_INFO_S fi;
    VENC_STREAM_S st;
    static VENC_PACK_S packs[8];
    MB_POOL_CONFIG_S pool_cfg;
    MB_POOL pool;
    MB_BLK blk;
    unsigned char *vir;
    int fd, rc, i, total = 0;
    (void)envp;

    put("sizeof VENC_CHN_ATTR_S=");
    puti((s32)sizeof(attr));
    put(" VIDEO_FRAME_INFO_S=");
    puti((s32)sizeof(fi));
    put(" VENC_STREAM_S=");
    puti((s32)sizeof(st));
    put("\n");

    rc = RK_MPI_SYS_Init();
    rc_line("SYS_Init", rc);
    if (rc != 0)
        return 1;

    memset(&pool_cfg, 0, sizeof(pool_cfg));
    pool_cfg.u64MBSize = FRAME_SIZE;
    pool_cfg.u32MBCnt = 4;
    pool_cfg.enRemapMode = MB_REMAP_MODE_CACHED;
    pool_cfg.enAllocType = MB_ALLOC_TYPE_DMA;
    pool_cfg.enDmaType = MB_DMA_TYPE_CMA;
    pool_cfg.bPreAlloc = RK_TRUE;
    pool_cfg.bNotDelete = RK_FALSE;
    pool = RK_MPI_MB_CreatePool(&pool_cfg);
    put("MB_CreatePool -> ");
    puthex((u32)pool);
    put("\n");
    if (pool == MB_INVALID_POOLID) {
        put("pool creation failed\n");
        return 1;
    }

    memset(&attr, 0, sizeof(attr));
    attr.stVencAttr.enType = RK_VIDEO_ID_AVC;
    attr.stVencAttr.u32MaxPicWidth = W;
    attr.stVencAttr.u32MaxPicHeight = H;
    attr.stVencAttr.u32PicWidth = W;
    attr.stVencAttr.u32PicHeight = H;
    attr.stVencAttr.u32VirWidth = VIRW;
    attr.stVencAttr.u32VirHeight = VIRH;
    attr.stVencAttr.u32BufSize = FRAME_SIZE;
    attr.stVencAttr.enPixelFormat = RK_FMT_YUV420SP;
    attr.stVencAttr.u32Profile = 100;
    attr.stVencAttr.bByFrame = RK_TRUE;
    attr.stVencAttr.u32StreamBufCnt = 4;
    attr.stRcAttr.enRcMode = VENC_RC_MODE_H264CBR;
    attr.stRcAttr.stH264Cbr.u32Gop = 30;
    attr.stRcAttr.stH264Cbr.u32SrcFrameRateNum = 15;
    attr.stRcAttr.stH264Cbr.u32SrcFrameRateDen = 1;
    attr.stRcAttr.stH264Cbr.fr32DstFrameRateNum = 15;
    attr.stRcAttr.stH264Cbr.fr32DstFrameRateDen = 1;
    attr.stRcAttr.stH264Cbr.u32BitRate = 2000;
    attr.stRcAttr.stH264Cbr.u32StatTime = 1;
    attr.stGopAttr.enGopMode = VENC_GOPMODE_NORMALP;

    rc = RK_MPI_VENC_CreateChn(0, &attr);
    rc_line("VENC_CreateChn(0)", rc);
    if (rc != 0)
        return 1;

    memset(&recv, 0, sizeof(recv));
    recv.s32RecvPicNum = -1;
    rc = RK_MPI_VENC_StartRecvFrame(0, &recv);
    rc_line("VENC_StartRecvFrame", rc);

    if (argc >= 4 && argv[3][0] == 'h') {
        /* {1s, 0} times 40, via nanosleep: no CPU burn, no watchdog risk */
        s32 ts[2];
        int k;
        ts[0] = 1;
        ts[1] = 0;
        put("holding for fd inspection\n");
        for (k = 0; k < 40; k++)
            sys3(162 /* nanosleep */, (s32)ts, 0, 0);
    }

    fd = sys3(5 /* open */, (s32)out, 0x241 /* WRONLY|CREAT|TRUNC */, 0644);
    if (fd < 0) {
        rc_line("open out failed", fd);
        return 1;
    }

    for (i = 0; i < want; i++) {
        u32 k;
        blk = RK_MPI_MB_GetMB(pool, FRAME_SIZE, RK_TRUE);
        if (!blk) {
            put("GetMB failed at frame ");
            puti(i);
            put("\n");
            break;
        }
        vir = RK_MPI_MB_Handle2VirAddr(blk);
        /* gradient luma + neutral chroma: something a decoder can show */
        for (k = 0; k < (u32)(VIRW * VIRH); k++)
            vir[k] = (unsigned char)((k % VIRW) * 255 / VIRW);
        for (k = (u32)(VIRW * VIRH); k < FRAME_SIZE; k++)
            vir[k] = 128;

        memset(&fi, 0, sizeof(fi));
        fi.stVFrame.pMbBlk = blk;
        fi.stVFrame.u32Width = W;
        fi.stVFrame.u32Height = H;
        fi.stVFrame.u32VirWidth = VIRW;
        fi.stVFrame.u32VirHeight = VIRH;
        fi.stVFrame.enPixelFormat = RK_FMT_YUV420SP;
        fi.stVFrame.enCompressMode = COMPRESS_MODE_NONE;
        fi.stVFrame.enVideoFormat = VIDEO_FORMAT_LINEAR;
        fi.stVFrame.enDynamicRange = DYNAMIC_RANGE_SDR8;
        fi.stVFrame.u32TimeRef = (u32)i;

        rc = RK_MPI_VENC_SendFrame(0, &fi, 1000);
        if (i == 0)
            rc_line("VENC_SendFrame", rc);

        memset(&st, 0, sizeof(st));
        st.pstPack = packs;
        st.u32PackCount = 8;
        rc = RK_MPI_VENC_GetStream(0, &st, 2000);
        if (i == 0)
            rc_line("VENC_GetStream", rc);
        if (rc == 0) {
            u32 p;
            for (p = 0; p < st.u32PackCount; p++) {
                unsigned char *data =
                    RK_MPI_MB_Handle2VirAddr(st.pstPack[p].pMbBlk);
                u32 len = st.pstPack[p].u32Len;
                u32 off = st.pstPack[p].u32Offset;
                if (data && len > off) {
                    sys3(4, fd, (s32)(data + off), (s32)(len - off));
                    total += (int)(len - off);
                }
            }
            RK_MPI_VENC_ReleaseStream(0, &st);
        }
        RK_MPI_MB_ReleaseMB(blk);
    }

    put("encoded bytes: ");
    puti(total);
    put(" over ");
    puti(i);
    put(" frames\n");

    sys3(6, fd, 0, 0);
    sys3(36 /* sync */, 0, 0, 0);
    RK_MPI_VENC_DestroyChn(0);
    RK_MPI_SYS_Exit();
    put("done\n");
    sys3(248, 0, 0, 0);
    __builtin_unreachable();
}

__asm__(
    ".text\n"
    ".global _start\n"
    ".type _start, %function\n"
    "_start:\n"
    "  ldr r0, =real_main\n"
    "  ldr r1, [sp]\n"
    "  add r2, sp, #4\n"
    "  mov r3, #0\n"
    "  mov r4, #0\n"
    "  mov r5, #0\n"
    "  mov r6, sp\n"
    "  bl __uClibc_main\n"
    "  b .\n"
    ".size _start, .-_start\n");
