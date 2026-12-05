/*
 * ts_test.c - host-side check for ts_mux.c. Splits an Annex-B file into access
 * units and muxes it to MPEG-TS at a fixed 25 fps, so the muxer can be verified
 * with ffprobe before it ever touches the camera.
 *
 *   gcc -O2 -o ts_test ts_test.c && ./ts_test vid.h264 out.ts
 *   ffprobe -show_entries stream=codec_name,width,height -of default=nw=1 out.ts
 */
#include <stdio.h>
#include <stdlib.h>

#include "ts_mux.c"

static FILE *g_out;

static void write_bytes(const ts_u8 *p, int n, void *user)
{
    (void)user;
    fwrite(p, 1, (size_t)n, g_out);
}

int main(int argc, char **argv)
{
    const char *in = argc > 1 ? argv[1] : "vid.h264";
    const char *out = argc > 2 ? argv[2] : "out.ts";
    FILE *f = fopen(in, "rb");
    long size;
    unsigned char *d;
    ts_ctx ctx;
    long i = 0;
    int nals = 0, aus = 0;
    long au_start = -1, slice_start;
    int au_has_slice = 0;

    if (!f) {
        perror(in);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    d = malloc((size_t)size);
    if (!d || fread(d, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "read failed\n");
        return 1;
    }
    fclose(f);

    g_out = fopen(out, "wb");
    if (!g_out) {
        perror(out);
        return 1;
    }
    ts_init(&ctx, write_bytes, NULL);

    while (i + 3 < size) {
        /* find the next start code (00 00 01 or 00 00 00 01) */
        if (!(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) {
            i++;
            continue;
        }
        {
            long sc = i;
            int type = d[i + 3] & 0x1F;
            nals++;
            if (type == 1 || type == 5) { /* a slice starts a new AU */
                slice_start = sc;
                if (au_has_slice && au_start >= 0) {
                    ts_write_au(&ctx, d + au_start, (unsigned)(slice_start - au_start),
                                (unsigned)(aus * 40));
                    aus++;
                    au_start = slice_start;
                } else if (au_start < 0) {
                    au_start = sc;
                }
                au_has_slice = 1;
            } else if (au_start < 0) {
                au_start = sc;
            }
            i = sc + 3;
        }
    }
    if (au_start >= 0)
        ts_write_au(&ctx, d + au_start, (unsigned)(size - au_start),
                    (unsigned)(aus * 40)), aus++;

    fclose(g_out);
    printf("nals=%d aus=%d -> %s\n", nals, aus, out);
    free(d);
    return 0;
}
