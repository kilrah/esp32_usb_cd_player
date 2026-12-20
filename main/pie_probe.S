/* Semantics probes for PIE instructions: void probe_x(const void *a, const void *b, void *out, int scalar)
 * a0 = a, a1 = b, a2 = out (32 bytes written: two q registers), a3 = scalar
 * SPDX-License-Identifier: GPL-3.0-or-later */
    .text

    .macro PROBE name
    .global \name
    .type \name, @function
    .align 2
\name:
    .endm

PROBE probe_vmul_s32_s16xs16          /* out = q2, q3 of vmul.s32.s16xs16 q2, q3, a, b */
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vmul.s32.s16xs16 q2, q3, q0, q1
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_vunzip_16                 /* q0 = a, q1 = b, vunzip.16 q0, q1 -> out = q0, q1 */
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vunzip.16 q0, q1
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    ret

PROBE probe_vunzip_8
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vunzip.8 q0, q1
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    ret

PROBE probe_vldext_u8                 /* vldext.u8.ip q0, q1 from a -> out = q0, q1 */
    esp.vldext.u8.ip q0, q1, a0, 0
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    ret

PROBE probe_vldext_s16
    esp.vldext.s16.ip q0, q1, a0, 0
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    ret

PROBE probe_vsat_s16                  /* vsat.s16 q2, a, lo=0, hi=scalar */
    esp.vld.128.ip q0, a0, 0
    li a4, 0
    esp.vsat.s16 q2, q0, a4, a3
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q2, a2, 16
    ret

PROBE probe_vadd_s16                  /* saturating or wrapping? */
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vadd.s16 q2, q0, q1
    esp.vadd.s32 q3, q0, q1
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_vsr_s32                   /* vsr.s32 / vsl.32 by SAR = scalar */
    esp.vld.128.ip q0, a0, 0
    esp.movx.w.sar a3
    esp.vsr.s32 q2, q0
    esp.vsl.32 q3, q0
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_vsub_s32
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vsub.s32 q2, q0, q1
    esp.vsub.s16 q3, q0, q1
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_vzip_8                    /* q0 = a, q1 = b, vzip.8 q0, q1 -> out = q0, q1 */
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vzip.8 q0, q1
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    ret

PROBE probe_vld_l64_zip               /* q1 = all 0xAA, vld.l.64 of a into q1, zero q7, vzip.8 q1, q7 */
    esp.vld.128.ip q1, a1, 0
    esp.vld.l.64.ip q1, a0, 0
    esp.zero.q q7
    esp.vzip.8 q1, q7
    esp.vst.128.ip q1, a2, 16
    esp.vst.128.ip q7, a2, 16
    ret

PROBE probe_vldbc_walk                /* a0 = table: vldbc.32.ip q0 (+4), vldbc.16.ip q1 (+2), q2 (+2), q3 (+2); out q0..q3, then a0 */
    esp.vldbc.32.ip q0, a0, 4
    esp.vldbc.16.ip q1, a0, 2
    esp.vldbc.16.ip q2, a0, 2
    esp.vldbc.16.ip q3, a0, 2
    esp.vst.128.ip q0, a2, 16
    esp.vst.128.ip q1, a2, 16
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    sw a0, 0(a2)
    ret

PROBE probe_vmul_sar0_after17         /* SAR = 17, then movx.w.sar 0, vmul.s32.s16xs16 of a*b (as the IDCT does) */
    li a4, 17
    esp.movx.w.sar a4
    li a4, 0
    esp.movx.w.sar a4
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vmul.s32.s16xs16 q2, q3, q0, q1
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_vmul_sar                  /* SAR = a3, vmul.s32.s16xs16 of a*b */
    esp.movx.w.sar a3
    esp.vld.128.ip q0, a0, 0
    esp.vld.128.ip q1, a1, 0
    esp.vmul.s32.s16xs16 q2, q3, q0, q1
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q3, a2, 16
    ret

PROBE probe_read_sar                  /* returns SAR after setting it to a3 */
    esp.movx.w.sar a3
    esp.movx.r.sar a0
    ret
