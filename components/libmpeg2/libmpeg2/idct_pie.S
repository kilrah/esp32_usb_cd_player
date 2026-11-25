/*
 * MPEG-2 IDCT with the ESP32-P4 PIE, bit-exact with libmpeg2's C IDCT (idct_row(), idct_col(),
 * mpeg2_idct_copy_c() / mpeg2_idct_add_c()) for legal streams: PIE adds saturate where C wraps, which only matters
 * for corrupt streams.
 *
 * void mpeg2_idct_row_pie(int16_t *block)                              row pass, in place
 * void mpeg2_idct_col_copy_pie(int16_t *block, uint8_t *dest, int stride)  column pass + clip + store, clears block
 * void mpeg2_idct_col_add_pie(int16_t *block, uint8_t *dest, int stride)   column pass + add + clip, clears block
 *   block: 64 x int16, 16-byte aligned; dest: 8-byte aligned
 *
 * Both passes run the same 1-D transform on 8 vectors of 8 x s16 at once: the column pass on the rows of the block
 * (lanes = columns), the row pass on the transposed block (lanes = rows; 8x8 transpose = 3 rounds of 4
 * esp.vunzip.16). Products (esp.vmul.s32.s16xs16) and everything after are s32 pairs (L = lanes 0-3, H = lanes
 * 4-7); with 8 q registers, intermediates go to a scratch area on the stack. The row pass reproduces the C
 * shortcut for rows with only a DC coefficient (block[0] >> 1, which rounds differently from the full transform)
 * with a lane mask.
 *
 * PIE scalar operands must be x8-x15 (s0, s1, a0-a5). esp.vmul.* shift their products right by SAR, so SAR is 0
 * while the transform runs.
 *
 * Part of the libmpeg2 port (GPL-2.0-or-later).
 */

    .section .rodata.mpeg2_idct_pie
    .align 4
idct_const_col:
    .word 65536                 /* rounding of d0 (column pass) */
    .hword 2048, 2048           /* x0 << 11, x2 << 11 */
    .hword 1108, 1568, 3784     /* W6, W2 - W6, W2 + W6 */
    .hword 565, 2276, 3406      /* W7, W1 - W7, W1 + W7 */
    .hword 2408, -799, 4017     /* W3, W5 - W3, W5 + W3 */
    .align 4
idct_const_row:
    .word 2048                  /* rounding of d0 (row pass) */
    .hword 2048, 2048
    .hword 1108, 1568, 3784
    .hword 565, 2276, 3406
    .hword 2408, -799, 4017
one16:
    .hword 1

    .text

    /* scratch slots for the transform: 32 bytes each (L at +0, H at +16) */
    .equ S_T0, 0
    .equ S_T1, 1
    .equ S_T2, 2
    .equ S_A0, 3
    .equ S_A1, 4
    .equ S_A2, 5
    .equ S_A3, 6
    .equ S_B0, 7
    .equ S_B3, 8
    .equ SLOTS_END, 288

    .macro SPAIR ql, qh, slot
    addi a4, sp, 32 * \slot
    esp.vst.128.ip \ql, a4, 16
    esp.vst.128.ip \qh, a4, 0
    .endm

    .macro LPAIR ql, qh, slot
    addi a4, sp, 32 * \slot
    esp.vld.128.ip \ql, a4, 16
    esp.vld.128.ip \qh, a4, 0
    .endm

    /* input vector k of the transform: 16 bytes at a3 + 16 k */
    .macro LROW q, k
    addi a4, a3, 16 * \k
    esp.vld.128.ip \q, a4, 0
    .endm

    .macro CONST16 q
    esp.vldbc.16.ip \q, a5, 2
    .endm

    .macro SETSAR n
    li a4, \n
    esp.movx.w.sar a4
    .endm

    .macro ADD2 dl, dh, xl, xh, yl, yh
    esp.vadd.s32 \dl, \xl, \yl
    esp.vadd.s32 \dh, \xh, \yh
    .endm
    .macro SUB2 dl, dh, xl, xh, yl, yh
    esp.vsub.s32 \dl, \xl, \yl
    esp.vsub.s32 \dh, \xh, \yh
    .endm

    /* acc = x * 181 (Horner over the bits 1011 0101): 4 values at once. The doubling is an add: esp.vsl.32 returns -1
     * for negative values on ESP32-P4 rev v3.x (rev v1.x shifts them normally). */
    .macro STEP_SHIFT
    esp.vadd.s32 q0, q0, q0
    esp.vadd.s32 q1, q1, q1
    esp.vadd.s32 q2, q2, q2
    esp.vadd.s32 q7, q7, q7
    .endm
    .macro STEP_ADD
    esp.vadd.s32 q0, q0, q5
    esp.vadd.s32 q1, q1, q6
    esp.vadd.s32 q2, q2, q3
    esp.vadd.s32 q7, q7, q4
    .endm

    /*
     * The 1-D transform of the 8 input vectors at a3 (a5 = constant table, SAR = 0). Leaves a0..a3 in S_A0..S_A3,
     * b0 in S_B0, b3 in S_B3, b2 in S_T2 and b1 in (q0, q1). Outputs are then x_k = a_k + b_k, x_7-k = a_k - b_k.
     */
    .macro TRANSFORM
    /* even part */
    esp.vldbc.32.ip q6, a5, 4       /* rounding */
    LROW q0, 0
    CONST16 q7                      /* 2048 */
    esp.vmul.s32.s16xs16 q1, q2, q0, q7
    ADD2 q1, q2, q1, q2, q6, q6     /* d0 = (x0 << 11) + rounding */
    LROW q0, 2
    CONST16 q7                      /* 2048 */
    esp.vmul.s32.s16xs16 q3, q4, q0, q7  /* d2 = x2 << 11 */
    ADD2 q5, q6, q1, q2, q3, q4
    SPAIR q5, q6, S_T0              /* t0 = d0 + d2 */
    SUB2 q1, q2, q1, q2, q3, q4
    SPAIR q1, q2, S_T1              /* t1 = d0 - d2 */

    LROW q0, 3                      /* d3 */
    LROW q3, 1                      /* d1 */
    esp.vadd.s16 q4, q0, q3
    CONST16 q7                      /* W6 */
    esp.vmul.s32.s16xs16 q5, q6, q4, q7  /* tmp = W6 * (d3 + d1) */
    CONST16 q7                      /* W2 - W6 */
    esp.vmul.s32.s16xs16 q1, q2, q3, q7
    ADD2 q1, q2, q1, q2, q5, q6     /* t2 = tmp + (W2 - W6) * d1 */
    SPAIR q1, q2, S_T2
    CONST16 q7                      /* W2 + W6 */
    esp.vmul.s32.s16xs16 q1, q2, q0, q7
    SUB2 q5, q6, q5, q6, q1, q2     /* t3 = tmp - (W2 + W6) * d3 */

    LPAIR q1, q2, S_T1
    ADD2 q3, q4, q1, q2, q5, q6
    SPAIR q3, q4, S_A1              /* a1 = t1 + t3 */
    SUB2 q1, q2, q1, q2, q5, q6
    SPAIR q1, q2, S_A2              /* a2 = t1 - t3 */
    LPAIR q1, q2, S_T0
    LPAIR q3, q4, S_T2
    ADD2 q5, q6, q1, q2, q3, q4
    SPAIR q5, q6, S_A0              /* a0 = t0 + t2 */
    SUB2 q1, q2, q1, q2, q3, q4
    SPAIR q1, q2, S_A3              /* a3 = t0 - t2 */

    /* odd part */
    LROW q0, 7                      /* d3 */
    LROW q3, 4                      /* d0 */
    esp.vadd.s16 q4, q0, q3
    CONST16 q7                      /* W7 */
    esp.vmul.s32.s16xs16 q5, q6, q4, q7  /* tmp = W7 * (d3 + d0) */
    CONST16 q7                      /* W1 - W7 */
    esp.vmul.s32.s16xs16 q1, q2, q3, q7
    ADD2 q1, q2, q1, q2, q5, q6
    SPAIR q1, q2, S_T0              /* t0 = tmp + (W1 - W7) * d0 */
    CONST16 q7                      /* W1 + W7 */
    esp.vmul.s32.s16xs16 q1, q2, q0, q7
    SUB2 q5, q6, q5, q6, q1, q2
    SPAIR q5, q6, S_T1              /* t1 = tmp - (W1 + W7) * d3 */

    LROW q0, 5                      /* d1 */
    LROW q3, 6                      /* d2 */
    esp.vadd.s16 q4, q0, q3
    CONST16 q7                      /* W3 */
    esp.vmul.s32.s16xs16 q5, q6, q4, q7  /* tmp = W3 * (d1 + d2) */
    CONST16 q7                      /* W5 - W3 */
    esp.vmul.s32.s16xs16 q1, q2, q3, q7
    ADD2 q1, q2, q1, q2, q5, q6     /* t2 = tmp + (W5 - W3) * d2 */
    CONST16 q7                      /* W5 + W3 */
    esp.vmul.s32.s16xs16 q3, q4, q0, q7
    SUB2 q5, q6, q5, q6, q3, q4     /* t3 = tmp - (W5 + W3) * d1 */

    LPAIR q3, q4, S_T0              /* t0 */
    esp.vadd.s32 q7, q3, q1
    addi a4, sp, 32 * S_B0
    esp.vst.128.ip q7, a4, 16
    esp.vadd.s32 q7, q4, q2
    esp.vst.128.ip q7, a4, 0        /* b0 = t0 + t2 */
    SUB2 q3, q4, q3, q4, q1, q2     /* t0 -= t2 */
    LPAIR q1, q2, S_T1              /* t1 */
    esp.vadd.s32 q7, q1, q5
    addi a4, sp, 32 * S_B3
    esp.vst.128.ip q7, a4, 16
    esp.vadd.s32 q7, q2, q6
    esp.vst.128.ip q7, a4, 0        /* b3 = t1 + t3 */
    SUB2 q1, q2, q1, q2, q5, q6     /* t1 -= t3 */

    ADD2 q5, q6, q3, q4, q1, q2     /* u = t0 + t1 */
    SUB2 q3, q4, q3, q4, q1, q2     /* v = t0 - t1 */
    SETSAR 8
    esp.vsr.s32 q5, q5
    esp.vsr.s32 q6, q6
    esp.vsr.s32 q3, q3
    esp.vsr.s32 q4, q4
    esp.orq q0, q5, q5              /* acc = x (leading 1) */
    esp.orq q1, q6, q6
    esp.orq q2, q3, q3
    esp.orq q7, q4, q4
    STEP_SHIFT                      /* 0 */
    STEP_SHIFT                      /* 1 */
    STEP_ADD
    STEP_SHIFT                      /* 1 */
    STEP_ADD
    STEP_SHIFT                      /* 0 */
    STEP_SHIFT                      /* 1 */
    STEP_ADD
    STEP_SHIFT                      /* 0 */
    STEP_SHIFT                      /* 1 */
    STEP_ADD                        /* b1 = (q0, q1), b2 = (q2, q7) */
    SPAIR q2, q7, S_T2              /* b2 */
    .endm

    /*
     * The 4 output pairs: OUTPUT macro_name calls \m ql, qh, k for every output k (ql, qh = s32 pair, unshifted).
     * Expects TRANSFORM's results; the macro may use q2, q7 and a4.
     */
    .macro OUTPUTS m
    LPAIR q3, q4, S_A1
    ADD2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 1
    SUB2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 6
    LPAIR q0, q1, S_T2              /* b2 */
    LPAIR q3, q4, S_A2
    ADD2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 2
    SUB2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 5
    LPAIR q3, q4, S_A0
    LPAIR q0, q1, S_B0
    ADD2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 0
    SUB2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 7
    LPAIR q3, q4, S_A3
    LPAIR q0, q1, S_B3
    ADD2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 3
    SUB2 q5, q6, q3, q4, q0, q1
    \m q5, q6, 4
    .endm

    /* 8x8 transpose of q0..q7 (8 x s16 each) in place */
    .macro TRANSPOSE
    esp.vunzip.16 q0, q1
    esp.vunzip.16 q2, q3
    esp.vunzip.16 q4, q5
    esp.vunzip.16 q6, q7
    esp.vunzip.16 q0, q2
    esp.vunzip.16 q4, q6
    esp.vunzip.16 q1, q3
    esp.vunzip.16 q5, q7
    esp.vunzip.16 q0, q4
    esp.vunzip.16 q1, q5
    esp.vunzip.16 q2, q6
    esp.vunzip.16 q3, q7
    .endm

    .macro LOAD8 base
    mv a4, \base
    esp.vld.128.ip q0, a4, 16
    esp.vld.128.ip q1, a4, 16
    esp.vld.128.ip q2, a4, 16
    esp.vld.128.ip q3, a4, 16
    esp.vld.128.ip q4, a4, 16
    esp.vld.128.ip q5, a4, 16
    esp.vld.128.ip q6, a4, 16
    esp.vld.128.ip q7, a4, 16
    .endm

    .macro STORE8 base
    mv a4, \base
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q1, a4, 16
    esp.vst.128.ip q2, a4, 16
    esp.vst.128.ip q3, a4, 16
    esp.vst.128.ip q4, a4, 16
    esp.vst.128.ip q5, a4, 16
    esp.vst.128.ip q6, a4, 16
    esp.vst.128.ip q7, a4, 16
    .endm

/* ------------------------------------------------------------------------------------------------------------- */
/* Row pass                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------- */

    .equ R_TT, SLOTS_END            /* transposed input, 8 x 16 bytes */
    .equ R_OUT, R_TT + 128          /* outputs (transposed), 8 x 16 bytes */
    .equ R_FRAME, R_OUT + 128

    /* output k of the row pass: >> 12, narrow to s16, store transposed */
    .macro ROW_OUT ql, qh, k
    esp.vsr.s32 \ql, \ql
    esp.vsr.s32 \qh, \qh
    esp.vunzip.16 \ql, \qh
    addi a4, sp, R_OUT + 16 * \k
    esp.vst.128.ip \ql, a4, 0
    .endm

    .global mpeg2_idct_row_pie
    .type mpeg2_idct_row_pie, @function
    .align 2
mpeg2_idct_row_pie:
    addi sp, sp, -R_FRAME
    LOAD8 a0
    TRANSPOSE                       /* q_k = coefficient k of every row */
    addi a3, sp, R_TT
    STORE8 a3

    la a5, idct_const_row
    SETSAR 0
    TRANSFORM
    SETSAR 12
    OUTPUTS ROW_OUT

    /* rows with only a DC coefficient: C writes block[0] >> 1 into the whole row */
    addi a4, sp, R_TT + 16
    esp.vld.128.ip q0, a4, 16       /* x1 */
    esp.vld.128.ip q1, a4, 16
    esp.orq q0, q0, q1
    esp.vld.128.ip q1, a4, 16
    esp.orq q0, q0, q1
    esp.vld.128.ip q1, a4, 16
    esp.orq q0, q0, q1
    esp.vld.128.ip q1, a4, 16
    esp.orq q0, q0, q1
    esp.vld.128.ip q1, a4, 16
    esp.orq q0, q0, q1
    esp.vld.128.ip q1, a4, 0        /* x7 */
    esp.orq q0, q0, q1
    esp.zero.q q1
    esp.vcmp.eq.s16 q3, q0, q1      /* q3 = mask: 0xffff in DC-only rows */
    esp.notq q5, q3                 /* q5 = keep the transform */
    addi a4, sp, R_TT
    esp.vld.128.ip q0, a4, 0        /* x0 */
    la a5, one16
    esp.vldbc.16.ip q7, a5, 0
    SETSAR 0
    esp.vmul.s32.s16xs16 q1, q2, q0, q7  /* widen */
    SETSAR 1
    esp.vsr.s32 q1, q1
    esp.vsr.s32 q2, q2
    esp.vunzip.16 q1, q2            /* q1 = x0 >> 1 */
    esp.andq q4, q1, q3             /* DC value where the shortcut applies */
    .irp k, 0, 1, 2, 3, 4, 5, 6, 7  /* out_k = shortcut ? x0 >> 1 : out_k */
    addi a4, sp, R_OUT + 16 * \k
    esp.vld.128.ip q0, a4, 0
    esp.andq q0, q0, q5
    esp.orq q0, q0, q4
    esp.vst.128.ip q0, a4, 0
    .endr

    addi a3, sp, R_OUT
    LOAD8 a3
    TRANSPOSE                       /* back to rows */
    STORE8 a0
    addi sp, sp, R_FRAME
    ret
    .size mpeg2_idct_row_pie, . - mpeg2_idct_row_pie

/* ------------------------------------------------------------------------------------------------------------- */
/* Column pass + clip + store / add                                                                              */
/* ------------------------------------------------------------------------------------------------------------- */

    .equ C_SAVE_S0, SLOTS_END
    .equ C_SAVE_S1, SLOTS_END + 4
    .equ C_FRAME, SLOTS_END + 32

    /* row k of the output: >> 17, narrow, (add dest), clip, store */
    .macro COL_OUT_COPY ql, qh, k
    COL_OUT \ql, \qh, \k, 0
    .endm
    .macro COL_OUT_ADD ql, qh, k
    COL_OUT \ql, \qh, \k, 1
    .endm
    .macro COL_OUT ql, qh, k, add
    esp.vsr.s32 \ql, \ql
    esp.vsr.s32 \qh, \qh
    esp.vunzip.16 \ql, \qh          /* \ql = 8 x s16 */
    li a4, \k
    mul a4, a4, a2
    add a4, a4, a1                  /* dest + k * stride */
    .if \add
    esp.vld.l.64.ip \qh, a4, 0      /* 8 dest pixels */
    esp.zero.q q7
    esp.vzip.8 \qh, q7              /* -> 8 x u16 */
    esp.vadd.s16 \ql, \ql, \qh
    .endif
    esp.vsat.s16 \ql, \ql, s0, s1   /* 0 .. 255 */
    esp.vunzip.8 \ql, \qh           /* low bytes */
    esp.vst.l.64.ip \ql, a4, 0
    .endm

    .macro IDCT_COL name, outm
    .global \name
    .type \name, @function
    .align 2
\name:
    addi sp, sp, -C_FRAME
    sw s0, C_SAVE_S0(sp)
    sw s1, C_SAVE_S1(sp)
    li s0, 0
    li s1, 255
    mv a3, a0
    la a5, idct_const_col
    SETSAR 0
    TRANSFORM
    SETSAR 17
    OUTPUTS \outm

    /* clear the block */
    esp.zero.q q0
    mv a4, a0
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16
    esp.vst.128.ip q0, a4, 16

    lw s0, C_SAVE_S0(sp)
    lw s1, C_SAVE_S1(sp)
    addi sp, sp, C_FRAME
    ret
    .size \name, . - \name
    .endm

    IDCT_COL mpeg2_idct_col_copy_pie, COL_OUT_COPY
    IDCT_COL mpeg2_idct_col_add_pie, COL_OUT_ADD
