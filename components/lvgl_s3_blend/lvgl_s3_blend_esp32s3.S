/*
 * ESP32-S3 SIMD: RGB565 / RGB565_SWAPPED, eight pixels per block.
 *
 * void lemonade_lvgl_s3_blend_rgb565_blocks(
 *     uint16_t *dest, int32_t blocks, const uint16_t *params);
 *
 * params: fg_r, fg_g, fg_b, mix5, 0x1f, 0x3f, 1, 2048, 32
 * dest 必须 16 字节对齐；调用方负责行首、尾部及 stride。
 */

#ifdef LEMONADE_LVGL_S3_BLEND

    .text
    // Both instructions overwrite BOTH registers. Only out is live on exit.
    .macro s3_swap16 input, out
    ee.vunzip.8    \input, \out
    ee.vzip.8      \out, \input
    .endm

    .macro s3_load_dest swapped
    .if \swapped
    ee.vld.128.ip  q3, a2, 0
    s3_swap16 q3, q0
    .else
    ee.vld.128.ip  q0, a2, 0
    .endif
    .endm

    .macro s3_store_pixels pixels, swapped, increment
    .if \swapped
    s3_swap16 \pixels, q0
    ee.vst.128.ip  q0, a2, \increment
    .else
    ee.vst.128.ip  \pixels, a2, \increment
    .endif
    .endm

    // q0 = native pixels, q4 = mix5, q5/q6/q7 = 31/63/1.
    // Returns packed native pixels in q1. Preserves q4 across blocks.
    .macro s3_mix_solid
    // R = (pixel >> 11) & 31; G = (pixel >> 5) & 63; B = pixel & 31.
    movi.n        a6, 11
    wsr.sar       a6
    ee.vmul.s16   q1, q0, q7
    movi.n        a6, 5
    wsr.sar       a6
    ee.vmul.s16   q2, q0, q7
    ee.andq       q3, q0, q5
    ee.andq       q1, q1, q5
    ee.andq       q2, q2, q6

    // 每个通道：bg + ((fg - bg) * mix5 >> 5)。
    mov           a5, a4
    ee.vldbc.16.ip q7, a5, 2      // foreground R
    ee.vsubs.s16  q0, q7, q1
    ee.vmul.s16   q0, q0, q4      // SAR is still 5
    ee.vadds.s16  q1, q1, q0

    ee.vldbc.16.ip q6, a5, 2      // foreground G; mask 63 is no longer needed
    ee.vsubs.s16  q0, q6, q2
    ee.vmul.s16   q0, q0, q4
    ee.vadds.s16  q2, q2, q0

    ee.vldbc.16.ip q5, a5, 2      // foreground B; mask 31 is no longer needed
    ee.vsubs.s16  q0, q5, q3
    ee.vmul.s16   q0, q0, q4
    ee.vadds.s16  q3, q3, q0

    // 重新打包为 (R << 11) | (G << 5) | B。
    addi          a5, a4, 14
    ee.vldbc.16.ip q7, a5, 2      // 2048
    ee.vldbc.16.ip q6, a5, 2      // 32
    movi.n        a6, 0
    wsr.sar       a6
    ee.vmul.s16   q1, q1, q7
    ee.vmul.s16   q2, q2, q6
    ee.orq        q1, q1, q2
    ee.orq        q1, q1, q3
    .endm

    .macro s3_solid_kernel name, swapped
    .align 4
    .global \name
    .type \name, @function
\name:
    entry          a1, 16
    addi           a5, a4, 6
    ee.vldbc.16.ip q4, a5, 0      // mix5 survives s3_mix_solid
.Lsolid_loop\@:
    addi           a5, a4, 8
    ee.vldbc.16.ip q5, a5, 2
    ee.vldbc.16.ip q6, a5, 2
    ee.vldbc.16.ip q7, a5, 2
    s3_load_dest \swapped
    s3_mix_solid
    s3_store_pixels q1, \swapped, 16
    addi.n         a3, a3, -1
    bnez           a3, .Lsolid_loop\@
    retw.n
    .size \name, .-\name
    .endm

    s3_solid_kernel lemonade_lvgl_s3_blend_rgb565_blocks, 0
    s3_solid_kernel lemonade_lvgl_s3_blend_rgb565_blocks_swapped, 1

/* Eight A8 samples per block. a2 = aligned RGB565, a3 = blocks,
 * a4 = solid params with scale in slot 3, then 4 and raw foreground,
 * a5 = 8-byte aligned A8. No RGB565 staging for either byte order. */
    .macro s3_a8_kernel name, swapped
    .align 4
    .global \name
    .type \name, @function
\name:
    entry          a1, 16
    mov            a7, a5
    l16ui          a8, a4, 6
    movi           a9, 256
.Lmask_loop\@:
    l32i           a10, a7, 0
    l32i           a11, a7, 4
    or             a12, a10, a11
    beqz           a12, .Lmask_skip\@
    bne            a8, a9, .Lmask_mix\@
    and            a12, a10, a11
    addi.n         a12, a12, 1
    bnez           a12, .Lmask_mix\@
    addi           a5, a4, 20
    ee.vldbc.16.ip q1, a5, 0
    ee.vst.128.ip  q1, a2, 0
    j              .Lmask_skip\@

.Lmask_mix\@:
    // Zip the low eight mask bytes with zero to form unsigned 16-bit lanes.
    ee.vld.l.64.ip q4, a7, 0
    ee.zero.q      q5
    ee.vzip.8      q4, q5
    addi           a5, a4, 6
    ee.vldbc.16.ip q1, a5, 2
    ee.vldbc.16.ip q5, a5, 2
    ee.vldbc.16.ip q6, a5, 2
    ee.vldbc.16.ip q7, a5, 2
    beq            a8, a9, .Lmask_quantize\@
    movi.n         a6, 8
    wsr.sar        a6
    ee.vmul.s16    q4, q4, q1
.Lmask_quantize\@:
    addi           a5, a4, 18
    ee.vldbc.16.ip q2, a5, 0
    movi.n         a6, 3
    wsr.sar        a6
    ee.vadds.s16   q4, q4, q2
    ee.vmul.s16    q4, q4, q7
    s3_load_dest \swapped
    s3_mix_solid
    s3_store_pixels q1, \swapped, 0
.Lmask_skip\@:
    addi           a7, a7, 8
    addi           a2, a2, 16
    addi.n         a3, a3, -1
    bnez           a3, .Lmask_loop\@
    retw.n
    .size \name, .-\name
    .endm

    s3_a8_kernel lemonade_lvgl_s3_a8_rgb565, 0
    s3_a8_kernel lemonade_lvgl_s3_a8_rgb565_swapped, 1

/* a2 = aligned mask, a3 = positive block count, a4 = byte to broadcast. */
    .align 4
    .global lemonade_lvgl_s3_fill_a8_blocks
    .type lemonade_lvgl_s3_fill_a8_blocks, @function
lemonade_lvgl_s3_fill_a8_blocks:
    entry          a1, 16
    ee.vldbc.8.ip  q0, a4, 0
.Ls3_a8_fill:
    ee.vst.128.ip  q0, a2, 16
    addi.n         a3, a3, -1
    bnez           a3, .Ls3_a8_fill
    retw.n
    .size lemonade_lvgl_s3_fill_a8_blocks, .-lemonade_lvgl_s3_fill_a8_blocks

/* Combine eight radius samples with an existing A8 row, both 8-byte aligned.
 * a4 points to {LV_OPA_MIN, LV_OPA_MAX - 1, 1, 255, 0x8081}. */
    .align 4
    .global lemonade_lvgl_s3_merge_a8
    .type lemonade_lvgl_s3_merge_a8, @function
lemonade_lvgl_s3_merge_a8:
    entry          a1, 16
    ee.vld.l.64.ip q0, a2, 0
    ee.vld.l.64.ip q1, a3, 0
    ee.zero.q      q2
    ee.zero.q      q3
    ee.vzip.8      q0, q2
    ee.vzip.8      q1, q3
    ee.vldbc.16.ip q2, a4, 2
    ee.vldbc.16.ip q3, a4, 2
    ee.vldbc.16.ip q4, a4, 2
    ee.vldbc.16.ip q5, a4, 2
    // Signed shifts give all-ones masks for old > MIN and old >= MAX.
    ee.vsubs.s16   q6, q2, q0
    ee.vsubs.s16   q7, q3, q0
    movi.n         a5, 8
    wsr.sar        a5
    ee.vmul.s16    q6, q6, q4
    ee.vmul.s16    q7, q7, q4
    ee.andq        q0, q0, q6
    ee.andq        q7, q7, q5
    ee.orq         q0, q0, q7
    // LV_UDIV255(product) = (product * 0x8081u) >> 23.
    movi.n         a5, 0
    wsr.sar        a5
    ee.vldbc.16.ip q2, a4, 0
    ee.vmul.u16    q0, q0, q1
    movi.n         a5, 23
    wsr.sar        a5
    ee.vmul.u16    q0, q0, q2
    ee.vunzip.8    q0, q1
    ee.vst.l.64.ip q0, a2, 0
    retw.n
    .size lemonade_lvgl_s3_merge_a8, .-lemonade_lvgl_s3_merge_a8

/* q0 = bg, q1 = fg, q2 = (alpha + 4) >> 3. Result in q3.
 * The unsigned shifts extract packed channels. Only the deltas are signed. */
    .macro s3_mix_image
    mov            a11, a6
    ee.vldbc.16.ip q6, a11, 2    // 1
    ee.vldbc.16.ip q7, a11, 2    // 31
    movi.n         a12, 11
    wsr.sar        a12
    ee.vmul.u16    q3, q0, q6
    ee.vmul.u16    q4, q1, q6
    ee.vsubs.s16   q5, q4, q3
    movi.n         a12, 5
    wsr.sar        a12
    ee.vmul.s16    q5, q5, q2
    ee.vadds.s16   q3, q3, q5

    ee.vmul.u16    q4, q0, q6
    ee.vmul.u16    q5, q1, q6
    ee.vldbc.16.ip q6, a11, 2    // 63
    ee.andq        q4, q4, q6
    ee.andq        q5, q5, q6
    ee.vsubs.s16   q5, q5, q4
    ee.vmul.s16    q5, q5, q2
    ee.vadds.s16   q4, q4, q5

    ee.andq        q6, q0, q7
    ee.andq        q7, q1, q7
    ee.vsubs.s16   q5, q7, q6
    ee.vmul.s16    q5, q5, q2
    ee.vadds.s16   q5, q6, q5

    ee.vldbc.16.ip q6, a11, 2    // 2048
    ee.vldbc.16.ip q7, a11, 0    // 32
    movi.n         a12, 0
    wsr.sar        a12
    ee.vmul.u16    q3, q3, q6
    ee.vmul.u16    q4, q4, q7
    ee.orq         q3, q3, q4
    ee.orq         q3, q3, q5
    .endm

/* For a misaligned source, the caller reserves the two boundary blocks
 * whenever a rounded load would cross the clipped row. a3 stays unchanged. */
    .macro s3_read_565 reg
    bnez           a8, .Lunaligned\@
    ee.vld.128.ip  \reg, a3, 0
    j              .Lloaded\@
.Lunaligned\@:
    mov            a11, a3
    ee.ld.128.usar.ip \reg, a11, 16
    ee.vld.128.ip  q4, a11, 0
    ee.src.q       \reg, \reg, q4
.Lloaded\@:
    .endm

/* Form two BGRx vectors from exactly eight packed BGR triples. q0 and q1
 * initially hold bytes 0..15 and 8..23. Only the low three bytes of each
 * shifted window are significant. No planar scratch or fourth-byte overread. */
    .macro s3_read_bgr
    mov            a11, a3
    bnez           a8, .Lbgr_unaligned\@
    ee.vld.l.64.ip q0, a11, 8
    ee.vld.h.64.ip q0, a11, 0
    ee.vld.l.64.ip q1, a11, 8
    ee.vld.h.64.ip q1, a11, 0
    j              .Lbgr_windows\@
.Lbgr_unaligned\@:
    ee.ld.128.usar.ip q0, a11, 16
    ee.vld.128.ip  q2, a11, 0
    ee.src.q       q0, q0, q2
    addi           a11, a3, 8
    ee.ld.128.usar.ip q1, a11, 16
    ee.vld.128.ip  q2, a11, 0
    ee.src.q       q1, q1, q2
.Lbgr_windows\@:
    movi.n         a11, 1
    wur.sar_byte   a11
    ee.src.q       q1, q1, q0     // 9
    movi.n         a11, 3
    wur.sar_byte   a11
    ee.src.q       q2, q0, q1     // 3
    ee.src.q       q3, q2, q1     // 6
    ee.src.q       q4, q1, q0     // 12
    ee.src.q       q5, q4, q0     // 15
    ee.src.q       q6, q5, q0     // 18
    ee.src.q       q7, q6, q0     // 21
    ee.vzip.32     q0, q3
    ee.vzip.32     q2, q1
    ee.vzip.32     q4, q6
    ee.vzip.32     q5, q7
    ee.vzip.32     q0, q2         // 0, 3, 6, 9
    ee.vzip.32     q4, q5         // 12, 15, 18, 21
    ee.vunzip.16   q0, q4         // BG, Rx
    ee.orq         q1, q4, q4
    .endm

    .macro s3_read_bgra
    mov            a11, a3
    bnez           a8, .Lbgra_unaligned\@
    ee.vld.128.ip  q0, a11, 16
    ee.vld.128.ip  q1, a11, 0
    j              .Lbgra_loaded\@
.Lbgra_unaligned\@:
    ee.ld.128.usar.ip q0, a11, 16
    ee.vld.128.ip  q1, a11, 16
    ee.vld.128.ip  q2, a11, 0
    ee.src.q       q0, q0, q1
    ee.src.q       q1, q1, q2
.Lbgra_loaded\@:
    ee.vunzip.16   q0, q1         // BG, RA
    .endm

    // q0 = BG, q1 = RA. Keep the eight alpha bytes in the low half of q2.
    .macro s3_pack_bgr bpp
    addi           a11, a6, 16
    ee.vldbc.16.ip q3, a11, 2     // 0x00f8
    ee.vldbc.16.ip q4, a11, 2     // 0xfc00
    ee.vldbc.16.ip q5, a11, 0     // 256
    ee.vldbc.16.ip q6, a6, 0      // 1
    ee.andq        q7, q1, q3
    .if \bpp == 4
    ee.vunzip.8    q1, q2
    .endif
    ee.andq        q3, q0, q3
    ee.andq        q4, q0, q4
    movi.n         a11, 0
    wsr.sar        a11
    ee.vmul.u16    q1, q7, q5
    movi.n         a11, 5
    wsr.sar        a11
    ee.vmul.u16    q4, q4, q6
    movi.n         a11, 3
    wsr.sar        a11
    ee.vmul.u16    q3, q3, q6
    ee.orq         q1, q1, q4
    ee.orq         q1, q1, q3
    .endm

/* a2 = aligned destination, a3 = source, a4 = aligned A8 or null,
 * a5 = blocks, a6 = image constants, a7 = source has per-pixel alpha.
 * a8 = source misalignment, a9 = opacity scale (256 means no scaling).
 * The source, destination and mask each advance exactly once per block. */
    .macro s3_image_kernel name, bpp, src_swap, dst_swap
    .align 4
    .global \name
    .type \name, @function
\name:
    entry          a1, 16
    .if \bpp == 3
    extui          a8, a3, 0, 3
    .else
    extui          a8, a3, 0, 4
    .endif
    l16ui          a9, a6, 12
    movi           a10, 256
.Limage_loop\@:
    beqz           a4, .Lread\@
    l32i           a13, a4, 0
    l32i           a14, a4, 4
    or             a11, a13, a14
    beqz           a11, .Lnext\@
.Lread\@:
    .if \bpp == 2
    .if \src_swap
    s3_read_565 q3
    s3_swap16 q3, q1
    .else
    s3_read_565 q1
    .endif
    .elseif \bpp == 3
    s3_read_bgr
    s3_pack_bgr 3
    .else
    s3_read_bgra
    s3_pack_bgr 4
    beqz           a7, .Lno_alpha\@
    ee.movi.32.a   q2, a13, 0
    ee.movi.32.a   q2, a14, 1
    or             a11, a13, a14
    beqz           a11, .Lnext\@
    beqz           a4, .Lsingle_alpha\@
    ee.zero.q      q3
    ee.vzip.8      q2, q3
    ee.vld.l.64.ip q4, a4, 0
    ee.zero.q      q5
    ee.vzip.8      q4, q5
    // MIX3 = (alpha * mask * opa) >> 16. Keep all 16 product bits.
    movi.n         a11, 0
    wsr.sar        a11
    ee.vmul.u16    q2, q2, q4
    movi.n         a11, 16
    j              .Lscale\@
.Lno_alpha\@:
    .endif

    bnez           a4, .Lmask_alpha\@
    bne            a9, a10, .Lfixed\@
.Lopaque\@:
    s3_store_pixels q1, \dst_swap, 0
    j              .Lnext\@
.Lfixed\@:
    addi           a11, a6, 10
    ee.vldbc.16.ip q2, a11, 0     // fixed mix5
    j              .Lmix\@
.Lmask_alpha\@:
    ee.vld.l.64.ip q2, a4, 0
.Lsingle_alpha\@:
    ee.zero.q      q3
    ee.vzip.8      q2, q3
    bne            a9, a10, .Lmix2\@
    and            a11, a13, a14
    addi.n         a11, a11, 1
    beqz           a11, .Lopaque\@
    j              .Lquantize\@
.Lmix2\@:
    movi.n         a11, 8
.Lscale\@:
    wsr.sar        a11
    addi           a11, a6, 12
    ee.vldbc.16.ip q3, a11, 0
    ee.vmul.u16    q2, q2, q3
.Lquantize\@:
    addi           a11, a6, 14
    ee.vldbc.16.ip q3, a11, 0
    ee.vldbc.16.ip q4, a6, 0
    movi.n         a11, 3
    wsr.sar        a11
    ee.vadds.s16   q2, q2, q3
    ee.vmul.u16    q2, q2, q4
.Lmix\@:
    s3_load_dest \dst_swap
    s3_mix_image
    s3_store_pixels q3, \dst_swap, 0
.Lnext\@:
    beqz           a4, .Ladvance\@
    addi           a4, a4, 8
.Ladvance\@:
    addi           a3, a3, (\bpp * 8)
    addi           a2, a2, 16
    addi.n         a5, a5, -1
    bnez           a5, .Limage_loop\@
    retw.n
    .size \name, .-\name
    .endm

    s3_image_kernel lemonade_lvgl_s3_565_to_native,  2, 0, 0
    s3_image_kernel lemonade_lvgl_s3_565_to_swapped, 2, 0, 1
    s3_image_kernel lemonade_lvgl_s3_swap_to_native, 2, 1, 0
    s3_image_kernel lemonade_lvgl_s3_swap_to_swapped, 2, 1, 1
    s3_image_kernel lemonade_lvgl_s3_bgr_to_native,  3, 0, 0
    s3_image_kernel lemonade_lvgl_s3_bgr_to_swapped, 3, 0, 1
    s3_image_kernel lemonade_lvgl_s3_bgra_to_native, 4, 0, 0
    s3_image_kernel lemonade_lvgl_s3_bgra_to_swapped, 4, 0, 1

/* Opaque 565 copy in either direction. No destination read. */
    .macro s3_copy_kernel name, swap
    .align 4
    .global \name
    .type \name, @function
\name:
    entry          a1, 16
    extui          a8, a3, 0, 4
    bnez           a8, .Lcopy_shifted\@
.Lcopy\@:
    ee.vld.128.ip  q1, a3, 16
    s3_store_pixels q1, \swap, 16
    addi.n         a4, a4, -1
    bnez           a4, .Lcopy\@
    retw.n
.Lcopy_shifted\@:
    ee.ld.128.usar.ip q2, a3, 16
.Lcopy_shift_loop\@:
    ee.vld.128.ip  q3, a3, 16
    ee.src.q       q1, q2, q3
    ee.orq         q2, q3, q3
    s3_store_pixels q1, \swap, 16
    addi.n         a4, a4, -1
    bnez           a4, .Lcopy_shift_loop\@
    retw.n
    .size \name, .-\name
    .endm

    s3_copy_kernel lemonade_lvgl_s3_copy_rgb565_blocks, 0
    s3_copy_kernel lemonade_lvgl_s3_swap_rgb565_blocks, 1

/* 不透明纯色填充：params 指向 16 字节对齐、重复 8 次的原始 RGB565 颜色。 */
    .align 4
    .global lemonade_lvgl_s3_fill_rgb565_blocks
    .type   lemonade_lvgl_s3_fill_rgb565_blocks, @function

lemonade_lvgl_s3_fill_rgb565_blocks:
    entry         a1, 16
    ee.vld.128.ip q0, a4, 0
.Ls3_fill_loop:
    ee.vst.128.ip q0, a2, 16
    addi.n        a3, a3, -1
    bnez          a3, .Ls3_fill_loop
    retw.n

    .size lemonade_lvgl_s3_fill_rgb565_blocks, .-lemonade_lvgl_s3_fill_rgb565_blocks

#endif
