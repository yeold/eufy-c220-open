/*
 * ts_mux.c - minimal MPEG-TS muxer, H.264 only, no libc, no allocation.
 *
 * Why hand-written: the camera has no muxer (no V4L2 M2M node, no ffmpeg on the
 * device, and librockit only hands out the elementary stream). M2 wants
 * "MPEG-TS over UDP" because it is the cheapest way to prove the pipeline end to
 * end before the RTSP server exists: `ffplay udp://@:5000` either works or not.
 *
 * Layout: PAT (PID 0x0000), PMT (PID 0x1000), video ES (PID 0x0100,
 * stream_type 0x1B = H.264), PCR on the video PID at every access unit, PTS and
 * DTS for every AU (VENC on this device has no B-frames, so PTS == DTS). The
 * tables are re-sent at the head of every AU so a player can join mid-stream.
 *
 * Verified on the host by tools/video/ts_test.c: mux an Annex-B file, then
 * ffprobe must report h264 in an mpegts container and `ffmpeg -f null -` decode
 * it clean.
 */
#ifndef TS_MUX_C
#define TS_MUX_C

typedef unsigned char ts_u8;
typedef unsigned int ts_u32;
typedef unsigned long long ts_u64;

#define TS_PKT         188
#define TS_PID_PAT     0x0000
#define TS_PID_PMT     0x1000
#define TS_PID_VIDEO   0x0100
#define TS_STREAM_H264 0x1B

typedef void (*ts_send_fn)(const ts_u8 *pkt, int len, void *user);

typedef struct ts_ctx_s {
    ts_send_fn send;
    void *user;
    ts_u8 cc_pat, cc_pmt, cc_video;
} ts_ctx;

/* MPEG-2 CRC32: MSB-first, init 0xFFFFFFFF, no final inversion. */
static ts_u32 ts_crc32(const ts_u8 *p, int n)
{
    ts_u32 crc = 0xFFFFFFFFu;
    int i, b;
    for (i = 0; i < n; i++) {
        crc ^= (ts_u32)p[i] << 24;
        for (b = 0; b < 8; b++)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
    }
    return crc;
}

/*
 * Emit one 188-byte packet. `pcr_ms` >= 0 puts a PCR in an adaptation field.
 * The adaptation field is always sized so the packet ends exactly at 188 bytes;
 * at most 176 payload bytes fit next to a PCR, otherwise 184.
 */
static void ts_packet(ts_ctx *c, ts_u32 pid, ts_u8 *cc, int pusi,
                      const ts_u8 *payload, int len, int pcr_ms)
{
    ts_u8 pkt[TS_PKT];
    int i, pos, copy = len;
    int has_pcr = (pcr_ms >= 0);
    int max_payload = has_pcr ? 176 : 184;

    if (copy > max_payload)
        copy = max_payload;
    if (!has_pcr && copy == 183)
        copy = 182; /* an adaptation field must have at least one byte */

    pkt[0] = 0x47;
    pkt[1] = (ts_u8)((pusi ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
    pkt[2] = (ts_u8)(pid & 0xFF);

    if (has_pcr || copy < max_payload) {
        int af_len = 183 - copy; /* 4 header + 1 len byte + af_len + copy = 188 */
        int w = 5, end = 5 + af_len;
        pkt[3] = (ts_u8)(0x30 | (*cc & 0x0F)); /* adaptation field + payload */
        pkt[4] = (ts_u8)af_len;
        if (has_pcr) {
            ts_u64 base = (ts_u64)pcr_ms * 90;
            pkt[w++] = 0x10; /* PCR_flag */
            pkt[w++] = (ts_u8)(base >> 25);
            pkt[w++] = (ts_u8)(base >> 17);
            pkt[w++] = (ts_u8)(base >> 9);
            pkt[w++] = (ts_u8)(base >> 1);
            pkt[w++] = (ts_u8)(((base & 1) << 7) | 0x7E);
            pkt[w++] = 0x00; /* PCR extension (9 reserved bits + 0) */
        } else {
            pkt[w++] = 0x00; /* no flags */
        }
        while (w < end)
            pkt[w++] = 0xFF;
        pos = end;
    } else {
        pkt[3] = (ts_u8)(0x10 | (*cc & 0x0F)); /* payload only */
        pos = 4;
    }

    for (i = 0; i < copy; i++)
        pkt[pos + i] = payload[i];
    for (i = pos + copy; i < TS_PKT; i++)
        pkt[i] = 0xFF;

    *cc = (ts_u8)((*cc + 1) & 0x0F);
    c->send(pkt, TS_PKT, c->user);
}

/* A PSI section goes in one packet: pointer_field 0x00, section, 0xFF padding. */
static void ts_psi(ts_ctx *c, ts_u32 pid, ts_u8 *cc, const ts_u8 *section, int n)
{
    ts_u8 buf[184];
    int i;
    for (i = 0; i < 184; i++)
        buf[i] = 0xFF;
    buf[0] = 0x00;
    for (i = 0; i < n && i < 183; i++)
        buf[1 + i] = section[i];
    ts_packet(c, pid, cc, 1, buf, 184, -1);
}

static void ts_tables(ts_ctx *c)
{
    ts_u8 s[24];
    int n;
    ts_u32 crc;

    /* PAT: one program (number 1) pointing at the PMT PID. */
    n = 0;
    s[n++] = 0x00;                     /* table_id */
    s[n++] = 0xB0;                     /* section_syntax_indicator + len hi */
    s[n++] = 0x0D;                     /* section_length = 13 */
    s[n++] = 0x00; s[n++] = 0x01;      /* transport_stream_id */
    s[n++] = 0xC1;                     /* version 0, current_next 1 */
    s[n++] = 0x00; s[n++] = 0x00;
    s[n++] = 0x00; s[n++] = 0x01;      /* program_number */
    s[n++] = (ts_u8)(0xE0 | ((TS_PID_PMT >> 8) & 0x1F));
    s[n++] = (ts_u8)(TS_PID_PMT & 0xFF);
    crc = ts_crc32(s, n);
    s[n++] = (ts_u8)(crc >> 24); s[n++] = (ts_u8)(crc >> 16);
    s[n++] = (ts_u8)(crc >> 8);  s[n++] = (ts_u8)crc;
    ts_psi(c, TS_PID_PAT, &c->cc_pat, s, n);

    /* PMT: PCR on the video PID, a single H.264 stream. */
    n = 0;
    s[n++] = 0x02;
    s[n++] = 0xB0;
    s[n++] = 0x12;                     /* section_length = 18 */
    s[n++] = 0x00; s[n++] = 0x01;      /* program_number */
    s[n++] = 0xC1;
    s[n++] = 0x00; s[n++] = 0x00;
    s[n++] = (ts_u8)(0xE0 | ((TS_PID_VIDEO >> 8) & 0x1F)); /* PCR_PID */
    s[n++] = (ts_u8)(TS_PID_VIDEO & 0xFF);
    s[n++] = 0xF0; s[n++] = 0x00;      /* program_info_length */
    s[n++] = TS_STREAM_H264;           /* stream_type */
    s[n++] = (ts_u8)(0xE0 | ((TS_PID_VIDEO >> 8) & 0x1F));
    s[n++] = (ts_u8)(TS_PID_VIDEO & 0xFF);
    s[n++] = 0xF0; s[n++] = 0x00;      /* ES_info_length */
    crc = ts_crc32(s, n);
    s[n++] = (ts_u8)(crc >> 24); s[n++] = (ts_u8)(crc >> 16);
    s[n++] = (ts_u8)(crc >> 8);  s[n++] = (ts_u8)crc;
    ts_psi(c, TS_PID_PMT, &c->cc_pmt, s, n);
}

static void ts_init(ts_ctx *c, ts_send_fn send, void *user)
{
    int i;
    ts_u8 *p = (ts_u8 *)c;
    for (i = 0; i < (int)sizeof(*c); i++)
        p[i] = 0;
    c->send = send;
    c->user = user;
}

static void ts_put_ts(ts_u8 *b, int prefix, ts_u64 v)
{
    b[0] = (ts_u8)((prefix << 4) | (((v >> 30) & 7) << 1) | 1);
    b[1] = (ts_u8)((v >> 22) & 0xFF);
    b[2] = (ts_u8)((((v >> 15) & 0x7F) << 1) | 1);
    b[3] = (ts_u8)((v >> 7) & 0xFF);
    b[4] = (ts_u8)(((v & 0x7F) << 1) | 1);
}

/* One access unit (Annex-B as VENC_GetStream delivers it) as a PES, then TS. */
static void ts_write_au(ts_ctx *c, const ts_u8 *au, ts_u32 len, ts_u32 ms)
{
    ts_u8 buf[TS_PKT];
    ts_u64 pts = (ts_u64)ms * 90;
    int off = 0, first = 1, i, hdr;

    if (!len || !c->send)
        return;

    ts_tables(c);

    while (off < (int)len) {
        int room, copy;
        if (first) {
            /* PES header: start code, unbounded length, PTS+DTS (10 bytes) */
            buf[0] = 0x00; buf[1] = 0x00; buf[2] = 0x01; buf[3] = 0xE0;
            buf[4] = 0x00; buf[5] = 0x00;
            buf[6] = 0x80;
            buf[7] = 0xC0;
            buf[8] = 0x0A;
            ts_put_ts(&buf[9], 0x3, pts);
            ts_put_ts(&buf[14], 0x1, pts);
            hdr = 19;
            room = 176 - hdr; /* PCR comes with the first packet */
            copy = (int)len;
            if (copy > room)
                copy = room;
            for (i = 0; i < copy; i++)
                buf[hdr + i] = au[off + i];
            ts_packet(c, TS_PID_VIDEO, &c->cc_video, 1, buf, hdr + copy,
                      (int)ms);
            off += copy;
            first = 0;
        } else {
            copy = (int)len - off;
            if (copy > 184)
                copy = 184;
            ts_packet(c, TS_PID_VIDEO, &c->cc_video, 0, au + off, copy, -1);
            off += copy;
        }
    }
}

#endif /* TS_MUX_C */
