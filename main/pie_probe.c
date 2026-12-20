/* Prints what the PIE probe functions do, to pin down lane orders and saturation
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef void probe_fn(const void *a, const void *b, void *out, int s);
extern probe_fn probe_vmul_s32_s16xs16, probe_vunzip_16, probe_vunzip_8, probe_vldext_u8, probe_vldext_s16,
       probe_vsat_s16, probe_vadd_s16, probe_vsr_s32, probe_vsub_s32;

static void p16(const char *t, const void *v, int n)
{
    const int16_t *x = v;
    printf("  %-8s", t);
    for (int i = 0; i < n; i++) printf(" %6d", x[i]);
    printf("\n");
}

static void p32(const char *t, const void *v, int n)
{
    const int32_t *x = v;
    printf("  %-8s", t);
    for (int i = 0; i < n; i++) printf(" %9ld", (long)x[i]);
    printf("\n");
}

static void p8(const char *t, const void *v, int n)
{
    const uint8_t *x = v;
    printf("  %-8s", t);
    for (int i = 0; i < n; i++) printf(" %02x", x[i]);
    printf("\n");
}

extern probe_fn probe_vzip_8;

void pie_probe(void)
{
    {
        static uint8_t z0[16] __attribute__((aligned(16))) = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        static uint8_t z1[16] __attribute__((aligned(16))) = {0};
        static uint8_t zo[32] __attribute__((aligned(16)));
        printf("PROBE vzip.8 (1..16, zeros):\n");
        probe_vzip_8(z0, z1, zo, 0);
        p8("q0", zo, 16);
        p8("q1", zo + 16, 16);
    }
    static int16_t a[8] __attribute__((aligned(16))) = {1, 2, 3, 4, 5, 6, 7, -8};
    static int16_t b[8] __attribute__((aligned(16))) = {1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000};
    static int16_t out[16] __attribute__((aligned(16)));
    printf("PROBE vmul.s32.s16xs16 a*b (a=1..7,-8; b=1000..8000):\n");
    probe_vmul_s32_s16xs16(a, b, out, 0);
    p32("q2", out, 4);
    p32("q3", out + 8, 4);

    static int16_t u0[8] __attribute__((aligned(16))) = {0x0100, 0x0302, 0x0504, 0x0706, 0x0908, 0x0b0a, 0x0d0c, 0x0f0e};
    static int16_t u1[8] __attribute__((aligned(16))) = {0x1110, 0x1312, 0x1514, 0x1716, 0x1918, 0x1b1a, 0x1d1c, 0x1f1e};
    printf("PROBE vunzip.16 (bytes 00..0f, 10..1f):\n");
    probe_vunzip_16(u0, u1, out, 0);
    p8("q0", out, 16);
    p8("q1", out + 8, 16);
    printf("PROBE vunzip.8:\n");
    probe_vunzip_8(u0, u1, out, 0);
    p8("q0", out, 16);
    p8("q1", out + 8, 16);

    static uint8_t bytes[16] __attribute__((aligned(16))) = {0, 1, 2, 127, 128, 200, 255, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    printf("PROBE vldext.u8 (0 1 2 127 128 200 255 7 8 ...):\n");
    probe_vldext_u8(bytes, NULL, out, 0);
    p16("q0", out, 8);
    p16("q1", out + 8, 8);
    printf("PROBE vldext.s16 (a):\n");
    probe_vldext_s16(a, NULL, out, 0);
    p32("q0", out, 4);
    p32("q1", out + 8, 4);

    static int16_t s[8] __attribute__((aligned(16))) = {-300, -1, 0, 100, 255, 256, 1000, -32768};
    printf("PROBE vsat.s16 lo 0 hi 255 (-300 -1 0 100 255 256 1000 -32768):\n");
    probe_vsat_s16(s, NULL, out, 255);
    p16("q2", out, 8);

    static int16_t big[8] __attribute__((aligned(16))) = {30000, -30000, 100, 0, 30000, -30000, 1, 2};
    printf("PROBE vadd.s16 / vadd.s32 big+big:\n");
    probe_vadd_s16(big, big, out, 0);
    p16("s16", out, 8);
    p32("s32", out + 8, 4);
    printf("PROBE vsub.s32 / vsub.s16 big-(-big):\n");
    static int16_t nbig[8] __attribute__((aligned(16))) = {-30000, 30000, -100, 0, -30000, 30000, -1, -2};
    probe_vsub_s32(big, nbig, out, 0);
    p32("s32", out, 4);
    p16("s16", out + 8, 8);

    static int32_t w[4] __attribute__((aligned(16))) = {-1000, 1000, -65536, 123456789};
    printf("PROBE vsr.s32 / vsl.32 by 4 (-1000 1000 -65536 123456789):\n");
    probe_vsr_s32(w, NULL, out, 4);
    p32("vsr.s32", out, 4);
    p32("vsl.32", out + 8, 4);
}

extern probe_fn probe_vld_l64_zip;
extern void mpeg2_idct_copy_pie(int16_t *, uint8_t *, int);
extern void mpeg2_idct_add_pie(int, int16_t *, uint8_t *, int);
extern void (*const mpeg2_idct_copy_ref)(int16_t *, uint8_t *, int);
extern void (*const mpeg2_idct_add_ref)(int, int16_t *, uint8_t *, int);

/** PIE semantics probes and the IDCT unit test (C vs PIE), printed on the console */
void pie_selftest(void)
{
    pie_probe();
    {
        static uint8_t a[16] __attribute__((aligned(16))) = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        static uint8_t b[16] __attribute__((aligned(16)));
        static uint8_t o[32] __attribute__((aligned(16)));
        memset(b, 0xAA, sizeof(b));
        printf("PROBE vld.l.64 (1..8) into q1 = 0xAA.., vzip.8 q1, zero:\n");
        probe_vld_l64_zip(a, b, o, 0);
        p8("q1", o, 16);
        p8("q7", o + 16, 16);
        printf("PROBE same with a + 8 (8-byte aligned, not 16):\n");
        probe_vld_l64_zip(a + 8, b, o, 0);
        p8("q1", o, 16);
    }

    static int16_t b1[64] __attribute__((aligned(16))), b2[64] __attribute__((aligned(16)));
    static uint8_t d1[720 * 10], d2[720 * 10];
    static const int density[] = {1, 2, 4, 8, 16, 32, 64};
    static const int range[] = {16, 128, 512, 2047};
    uint32_t seed = 777;
    int bad[2] = {0, 0}, tests = 0;
#define RND() (seed = seed * 1103515245 + 12345, seed >> 8)
    for (int add = 0; add < 2; add++) {
        for (unsigned di = 0; di < 7; di++) {
            for (unsigned ri = 0; ri < 4; ri++) {
                for (int rep = 0; rep < 100; rep++) {
                    memset(b1, 0, sizeof(b1));
                    for (int k = 0; k < density[di]; k++) {
                        int pos = k == 0 ? 0 : (int)(RND() % 64);
                        b1[pos] = (int)(RND() % (2 * range[ri] + 1)) - range[ri];
                    }
                    memcpy(b2, b1, sizeof(b1));
                    for (int i = 0; i < 720 * 10; i++) {
                        d1[i] = d2[i] = RND();
                    }
                    int dx = (RND() % 4) * 8;
                    if (add) {
                        mpeg2_idct_add_ref(63, b1, d1 + 720 + 64 + dx, 720);
                        mpeg2_idct_add_pie(63, b2, d2 + 720 + 64 + dx, 720);
                    } else {
                        mpeg2_idct_copy_ref(b1, d1 + 720 + 64 + dx, 720);
                        mpeg2_idct_copy_pie(b2, d2 + 720 + 64 + dx, 720);
                    }
                    tests++;
                    if (memcmp(d1, d2, sizeof(d1)) != 0) {
                        bad[add]++;
                    }
                }
            }
        }
    }
    printf("IDCT unit test on this chip: copy %d, add %d mismatches of %d blocks each\n", bad[0], bad[1], tests / 2);
}

extern probe_fn probe_vldbc_walk, probe_vmul_sar0_after17;

void pie_selftest2(void)
{
    static const struct __attribute__((packed, aligned(16))) {
        uint32_t w;
        int16_t h[3];
    } tbl = {65536, {2048, 1108, -799}};
    static int32_t out[20] __attribute__((aligned(16)));
    probe_vldbc_walk(&tbl, NULL, out, 0);
    printf("PROBE vldbc walk: q0 %ld %ld %ld %ld | q1 (s16) %d %d | q2 %d %d | q3 %d %d | a0 advanced by %ld\n",
           (long)out[0], (long)out[1], (long)out[2], (long)out[3], ((int16_t *)&out[4])[0], ((int16_t *)&out[4])[7],
           ((int16_t *)&out[8])[0], ((int16_t *)&out[8])[7], ((int16_t *)&out[12])[0], ((int16_t *)&out[12])[7],
           (long)(out[16] - (int32_t)(intptr_t)&tbl));
    static int16_t a[8] __attribute__((aligned(16))) = {1, 2, 3, 4, 5, 6, 7, -8};
    static int16_t b[8] __attribute__((aligned(16))) = {1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000};
    probe_vmul_sar0_after17(a, b, out, 0);
    printf("PROBE vmul after SAR 17 -> 0: %ld %ld %ld %ld %ld %ld %ld %ld\n", (long)out[0], (long)out[1], (long)out[2],
           (long)out[3], (long)out[4], (long)out[5], (long)out[6], (long)out[7]);
}

extern probe_fn probe_vmul_sar;
extern int probe_read_sar(const void *, const void *, void *, int);

void pie_selftest3(void)
{
    static int16_t a[8] __attribute__((aligned(16))) = {-1, 2, -3, 100, -100, 3000, -3000, -8};
    static int16_t b[8] __attribute__((aligned(16))) = {1000, -2000, 3000, -4000, 2841, 2841, -2841, 8000};
    static int32_t out[8] __attribute__((aligned(16)));
    printf("PROBE vmul.s32.s16xs16 by SAR; expected:");
    for (int i = 0; i < 8; i++) printf(" %ld", (long)a[i] * b[i]);
    printf("\n");
    static const int sars[] = {0, 1, 2, 8, 16, 17, 31, 0};
    for (unsigned k = 0; k < sizeof(sars) / sizeof(sars[0]); k++) {
        probe_vmul_sar(a, b, out, sars[k]);
        printf("  SAR %2d (reads back %d):", sars[k], probe_read_sar(NULL, NULL, NULL, sars[k]));
        for (int i = 0; i < 8; i++) printf(" %ld", (long)out[i]);
        printf("\n");
    }
}

extern void mpeg2_idct_col_copy_pie(int16_t *, uint8_t *, int);

void pie_selftest4(void)
{
    static int16_t blk[64] __attribute__((aligned(16)));
    static uint8_t dc[64] __attribute__((aligned(16))), dp[64] __attribute__((aligned(16)));
    static const struct { int pos, val; } cases[] = {{0, 400}, {1, 200}, {8, 200}, {9, -300}};
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        memset(blk, 0, sizeof(blk));
        blk[0] = 400;
        blk[cases[k].pos] = cases[k].val;
        mpeg2_idct_copy_ref(blk, dc, 8);
        memset(blk, 0, sizeof(blk));
        blk[0] = 400;
        blk[cases[k].pos] = cases[k].val;
        mpeg2_idct_copy_pie(blk, dp, 8);
        printf("IDCT case [0]=400 [%d]=%d:\n", cases[k].pos, cases[k].val);
        for (int r = 0; r < 8; r++) {
            printf("  C ");
            for (int c = 0; c < 8; c++) printf(" %3d", dc[8 * r + c]);
            printf("   PIE");
            for (int c = 0; c < 8; c++) printf(" %3d", dp[8 * r + c]);
            printf("\n");
        }
    }
}
