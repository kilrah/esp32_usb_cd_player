/*
 * MPEG-2 motion compensation, full-pel cases, with the ESP32-P4 PIE (128-bit SIMD).
 *
 * void f(uint8_t *dest, const uint8_t *ref, int stride, int height)    a0 = dest, a1 = ref, a2 = stride, a3 = height
 *
 * dest is aligned (16 bytes for the 16-wide luma functions, 8 for the 8-wide chroma ones: frame buffers are aligned
 * and the strides are multiples of 16 / 8). ref has any alignment: two aligned loads (esp.ld.128.usar sets
 * SAR_BYTE to the misalignment) and esp.src.q extract the 16 bytes. The second load reads up to 31 bytes past the
 * row: frame buffers need that much slack at the end.
 *
 * PIE instructions only take the registers x8-x15 (s0, s1, a0-a5) as address/scalar operands.
 *
 * Rounded average (a + b + 1) >> 1 = (a | b) - ((a ^ b) >> 1), bytewise: the shift is done on 32-bit lanes and the
 * bits shifted in from the neighbouring byte are masked off.
 *
 * Part of the libmpeg2 port (GPL-2.0-or-later).
 */

    .section .rodata.mpeg2_pie
    .align 4
mask_7f:
    .word 0x7f7f7f7f

    .text

    .macro LOAD_REF qd
    esp.ld.128.usar.ip q0, a1, 16
    esp.ld.128.usar.ip q1, a1, -16
    esp.src.q \qd, q0, q1
    .endm

    .macro AVG_SETUP
    la a4, mask_7f
    esp.vldbc.32.ip q7, a4, 0
    li a5, 1
    esp.movx.w.sar a5
    .endm

    /* q4 = avg(q2, q3); uses q5, q7 (mask), SAR = 1 */
    .macro AVG
    esp.orq q4, q2, q3
    esp.xorq q5, q2, q3
    esp.vsr.u32 q5, q5
    esp.andq q5, q5, q7
    esp.vsub.u8 q4, q4, q5
    .endm

    .macro NEXT_ROW
    add a1, a1, a2
    add a0, a0, a2
    addi a3, a3, -1
    .endm

    .global mpeg2_mc_put_o_16_pie
    .type mpeg2_mc_put_o_16_pie, @function
    .align 2
mpeg2_mc_put_o_16_pie:
1:
    LOAD_REF q2
    esp.vst.128.ip q2, a0, 0
    NEXT_ROW
    bnez a3, 1b
    ret
    .size mpeg2_mc_put_o_16_pie, . - mpeg2_mc_put_o_16_pie

    .global mpeg2_mc_put_o_8_pie
    .type mpeg2_mc_put_o_8_pie, @function
    .align 2
mpeg2_mc_put_o_8_pie:
1:
    LOAD_REF q2
    esp.vst.l.64.ip q2, a0, 0
    NEXT_ROW
    bnez a3, 1b
    ret
    .size mpeg2_mc_put_o_8_pie, . - mpeg2_mc_put_o_8_pie

    .global mpeg2_mc_avg_o_16_pie
    .type mpeg2_mc_avg_o_16_pie, @function
    .align 2
mpeg2_mc_avg_o_16_pie:
    AVG_SETUP
1:
    LOAD_REF q2
    esp.vld.128.ip q3, a0, 0
    AVG
    esp.vst.128.ip q4, a0, 0
    NEXT_ROW
    bnez a3, 1b
    ret
    .size mpeg2_mc_avg_o_16_pie, . - mpeg2_mc_avg_o_16_pie

    .global mpeg2_mc_avg_o_8_pie
    .type mpeg2_mc_avg_o_8_pie, @function
    .align 2
mpeg2_mc_avg_o_8_pie:
    AVG_SETUP
1:
    LOAD_REF q2
    esp.vld.l.64.ip q3, a0, 0
    AVG
    esp.vst.l.64.ip q4, a0, 0
    NEXT_ROW
    bnez a3, 1b
    ret
    .size mpeg2_mc_avg_o_8_pie, . - mpeg2_mc_avg_o_8_pie

/* ------------------------------------------------------------------------------------------------------------- */
/* Half-pel cases: x = avg2(ref[i], ref[i+1]), y = avg2(ref[i], ref[i+stride]), xy = (4 neighbours + 2) >> 2     */
/* (avg variants then average with dest). xy is summed in 16-bit lanes: bytes are widened with esp.vzip.8 against */
/* a zero register (low 8 bytes -> first register, high 8 -> second).                                            */
/* ------------------------------------------------------------------------------------------------------------- */

    .section .rodata.mpeg2_pie
    .align 2
const_2:
    .hword 2

    .text

    /* qd = 16 bytes at ref + off (+ stride if below) */
    .macro LDU qd, off, below
    .if \below
    add a4, a1, a2
    .if \off
    addi a4, a4, 1
    .endif
    .else
    addi a4, a1, \off
    .endif
    esp.ld.128.usar.ip q0, a4, 16
    esp.ld.128.usar.ip q1, a4, -16
    esp.src.q \qd, q0, q1
    .endm

    /* d = avg2(x, y) bytewise; needs q7 = 0x7f mask and SAR = 1; uses q5 */
    .macro AVGQ d, x, y
    esp.xorq q5, \x, \y
    esp.orq \d, \x, \y
    esp.vsr.u32 q5, q5
    esp.andq q5, q5, q7
    esp.vsub.u8 \d, \d, q5
    .endm

    .macro LDD qd, w
    .if \w == 16
    esp.vld.128.ip \qd, a0, 0
    .else
    esp.vld.l.64.ip \qd, a0, 0
    .endif
    .endm

    .macro STD qs, w
    .if \w == 16
    esp.vst.128.ip \qs, a0, 0
    .else
    esp.vst.l.64.ip \qs, a0, 0
    .endif
    .endm

    .macro MC_HALF name, pred, op, w
    .global \name
    .type \name, @function
    .align 2
\name:
1:
    .ifc \pred, xy
    LDU q2, 0, 0
    LDU q3, 1, 0
    LDU q4, 0, 1
    LDU q5, 1, 1
    esp.zero.q q6
    esp.vzip.8 q2, q6               /* q2 = a[0..7], q6 = a[8..15] as u16 */
    esp.zero.q q7
    esp.vzip.8 q3, q7
    esp.vadd.s16 q2, q2, q3
    esp.vadd.s16 q6, q6, q7
    esp.zero.q q7
    esp.vzip.8 q4, q7
    esp.vadd.s16 q2, q2, q4
    esp.vadd.s16 q6, q6, q7
    esp.zero.q q7
    esp.vzip.8 q5, q7
    esp.vadd.s16 q2, q2, q5
    esp.vadd.s16 q6, q6, q7
    la a5, const_2
    esp.vldbc.16.ip q7, a5, 0
    esp.vadd.s16 q2, q2, q7
    esp.vadd.s16 q6, q6, q7
    li a4, 2
    esp.movx.w.sar a4
    esp.vsr.u32 q2, q2              /* >> 2; the bits from the next lane don't reach the low byte */
    esp.vsr.u32 q6, q6
    esp.vunzip.8 q2, q6             /* q2 = 16 result bytes */
    .ifc \op, avg
    la a5, mask_7f
    esp.vldbc.32.ip q7, a5, 0
    li a4, 1
    esp.movx.w.sar a4
    LDD q3, \w
    AVGQ q4, q2, q3
    STD q4, \w
    .else
    STD q2, \w
    .endif
    .else
    la a5, mask_7f
    esp.vldbc.32.ip q7, a5, 0
    li a4, 1
    esp.movx.w.sar a4
    LDU q2, 0, 0
    .ifc \pred, x
    LDU q3, 1, 0
    .else
    LDU q3, 0, 1
    .endif
    AVGQ q4, q2, q3
    .ifc \op, avg
    LDD q3, \w
    AVGQ q4, q4, q3
    .endif
    STD q4, \w
    .endif
    NEXT_ROW
    bnez a3, 1b
    ret
    .size \name, . - \name
    .endm

    MC_HALF mpeg2_mc_put_x_16_pie, x, put, 16
    MC_HALF mpeg2_mc_put_y_16_pie, y, put, 16
    MC_HALF mpeg2_mc_put_xy_16_pie, xy, put, 16
    MC_HALF mpeg2_mc_put_x_8_pie, x, put, 8
    MC_HALF mpeg2_mc_put_y_8_pie, y, put, 8
    MC_HALF mpeg2_mc_put_xy_8_pie, xy, put, 8
    MC_HALF mpeg2_mc_avg_x_16_pie, x, avg, 16
    MC_HALF mpeg2_mc_avg_y_16_pie, y, avg, 16
    MC_HALF mpeg2_mc_avg_xy_16_pie, xy, avg, 16
    MC_HALF mpeg2_mc_avg_x_8_pie, x, avg, 8
    MC_HALF mpeg2_mc_avg_y_8_pie, y, avg, 8
    MC_HALF mpeg2_mc_avg_xy_8_pie, xy, avg, 8
