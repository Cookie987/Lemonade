#include "lvgl_s3_blend.h"

#ifdef LEMONADE_LVGL_S3_BLEND

#include "src/draw/sw/blend/lv_draw_sw_blend_private.h"
#include "src/draw/sw/lv_draw_sw_mask_private.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" void lemonade_lvgl_s3_a8_rgb565(uint16_t *dest, int32_t blocks, const uint16_t *params,
                                            const uint8_t *mask);
extern "C" void lemonade_lvgl_s3_a8_rgb565_swapped(uint16_t *dest, int32_t blocks, const uint16_t *params,
                                                    const uint8_t *mask);
extern "C" void lemonade_lvgl_s3_fill_a8_blocks(uint8_t *dest, std::size_t blocks, const uint8_t *value);
extern "C" void lemonade_lvgl_s3_merge_a8(uint64_t *mask, const uint64_t *coverage, const uint16_t *params);

extern "C" {
using SolidKernel = void(uint16_t *dest, int32_t blocks, const uint16_t *params);
SolidKernel lemonade_lvgl_s3_blend_rgb565_blocks;
SolidKernel lemonade_lvgl_s3_blend_rgb565_blocks_swapped;
SolidKernel lemonade_lvgl_s3_fill_rgb565_blocks;

using CopyKernel = void(uint16_t *dest, const uint8_t *src, int32_t blocks);
CopyKernel lemonade_lvgl_s3_copy_rgb565_blocks;
CopyKernel lemonade_lvgl_s3_swap_rgb565_blocks;

using ImageKernel = void(uint16_t *dest, const uint8_t *src, const uint8_t *mask, int32_t blocks,
                         const uint16_t *params, int32_t has_alpha);
ImageKernel lemonade_lvgl_s3_565_to_native;
ImageKernel lemonade_lvgl_s3_565_to_swapped;
ImageKernel lemonade_lvgl_s3_swap_to_native;
ImageKernel lemonade_lvgl_s3_swap_to_swapped;
ImageKernel lemonade_lvgl_s3_bgr_to_native;
ImageKernel lemonade_lvgl_s3_bgr_to_swapped;
ImageKernel lemonade_lvgl_s3_bgra_to_native;
ImageKernel lemonade_lvgl_s3_bgra_to_swapped;
}

// The source-local lv_memset alias also covers lv_memzero on descriptors.
// Preserve byte semantics for arbitrary pointers, lengths and values.
extern "C" void lemonade_lvgl_s3_mask_set(void *buf, uint8_t value, std::size_t len) {
  auto *p = static_cast<uint8_t *>(buf);
  if (len >= 32) {
    const std::size_t head = (16 - (reinterpret_cast<uintptr_t>(p) & 15)) & 15;
    if (head) {
      std::memset(p, value, head);
      p += head;
      len -= head;
    }
    const std::size_t blocks = len / 16;
    lemonade_lvgl_s3_fill_a8_blocks(p, blocks, &value);
    p += blocks * 16;
    len -= blocks * 16;
  }
  if (len)
    std::memset(p, value, len);
}

#if LV_DRAW_SW_COMPLEX
namespace {

inline void clear_span(uint8_t *row, int32_t begin, int32_t end) {
  if (end <= begin)
    return;
  if (end - begin < 32)
    std::memset(row + begin, 0, end - begin);
  else
    lemonade_lvgl_s3_mask_set(row + begin, 0, end - begin);
}

// LVGL's radius callback passes coverage FIRST, existing mask SECOND.
// The latter gets the 2/253 cutoffs. Its division is by 255, unlike MIX2.
inline void merge_edge(uint8_t &mask, uint8_t coverage) {
  if (mask >= LV_OPA_MAX)
    mask = coverage;
  else if (mask <= LV_OPA_MIN)
    mask = 0;
  else
    mask = static_cast<uint8_t>(LV_UDIV255(static_cast<uint32_t>(mask) * coverage));
}

// The two edges read the same cache row in opposite directions. Stage only
// eight bytes at a time to support arbitrary clip and circle-cache offsets.
template <bool Reverse>
inline void merge_span(uint8_t *row, const uint8_t *aa, int32_t len, bool inverse) {
  alignas(16) static constexpr uint16_t params[] = {LV_OPA_MIN, LV_OPA_MAX - 1, 1, 255, 0x8081};
  while (len >= 8) {
    alignas(8) uint64_t values, coverage;
    std::memcpy(&values, row, 8);
    if (values) {
      std::memcpy(&coverage, Reverse ? aa + len - 8 : aa, 8);
      if constexpr (Reverse)
        coverage = __builtin_bswap64(coverage);
      if (inverse)
        coverage = ~coverage;
      if (values == UINT64_MAX)
        values = coverage;
      else
        lemonade_lvgl_s3_merge_a8(&values, &coverage, params);
      std::memcpy(row, &values, 8);
    }
    if constexpr (!Reverse)
      aa += 8;
    row += 8;
    len -= 8;
  }
  for (int32_t i = 0; i < len; ++i) {
    const uint8_t a = aa[Reverse ? len - 1 - i : i];
    merge_edge(row[i], inverse ? 255 - a : a);
  }
}

lv_draw_sw_mask_res_t radius_row(const lv_draw_sw_mask_radius_param_t &p, uint8_t *row,
                                 int32_t x, int32_t y, int32_t len) {
  const auto &rect = p.cfg.rect;
  const bool inverse = p.cfg.outer;
  if (y < rect.y1 || y > rect.y2)
    return inverse ? LV_DRAW_SW_MASK_RES_FULL_COVER : LV_DRAW_SW_MASK_RES_TRANSP;

  const int32_t r = p.cfg.radius;
  const int32_t dy = std::min(y - rect.y1, rect.y2 - y);
  const int32_t start = rect.x1 - x;
  const int32_t stop = rect.x2 - x + 1;
  const auto clip = [len](int32_t i) { return std::clamp<int32_t>(i, 0, len); };
  if (dy >= r || (start + r <= 0 && len < stop - r)) {
    if (inverse) {
      clear_span(row, clip(start), clip(stop));
    } else {
      if (start > len || stop <= 0)
        return LV_DRAW_SW_MASK_RES_TRANSP;
      if (start == 0 && stop == len)
        return LV_DRAW_SW_MASK_RES_FULL_COVER;
      clear_span(row, 0, clip(start));
      clear_span(row, clip(stop), len);
    }
    return LV_DRAW_SW_MASK_RES_CHANGED;
  }

  // Reuse LVGL's 4x AA circle cache. Clip each contiguous edge once,
  // including split borders where only one side of the circle is visible.
  const auto &circle = *p.circle;
  const int32_t cy = r - 1 - dy;
  const int32_t offset = circle.opa_start_on_y[cy];
  const int32_t n = circle.opa_start_on_y[cy + 1] - offset;
  const auto *aa = circle.cir_opa + offset;
  const int32_t inset = r - circle.x_start_on_y[cy];
  const int32_t left = start + inset;
  const int32_t right = stop - inset;
  const int32_t left_start = left - n;
  const int32_t right_end = right + n;
  const int32_t l0 = clip(left_start), l1 = clip(left);
  const int32_t r0 = clip(right), r1 = clip(right_end);
  if (l1 > l0)
    merge_span<false>(row + l0, aa + (l0 - left_start), l1 - l0, inverse);
  if (r1 > r0)
    merge_span<true>(row + r0, aa + (right_end - r1), r1 - r0, inverse);
  if (inverse) {
    clear_span(row, l1, r0);
  } else {
    clear_span(row, 0, l0);
    clear_span(row, r1, len);
  }
  return LV_DRAW_SW_MASK_RES_CHANGED;
}

}  // namespace

extern "C" lv_draw_sw_mask_res_t lemonade_lvgl_s3_radius_apply(void **masks, lv_opa_t *row,
                                                               int32_t x, int32_t y, int32_t len) {
  // Fill uses one radius. Borders compose the inverted inner radius with
  // the outer one. Dispatch other mask lists before modifying the buffer.
  const auto is_radius = [](const void *mask) {
    return static_cast<const lv_draw_sw_mask_common_dsc_t *>(mask)->type == LV_DRAW_SW_MASK_TYPE_RADIUS;
  };
  if (!masks[0] || !is_radius(masks[0]) || (masks[1] && (!is_radius(masks[1]) || masks[2])))
    return lv_draw_sw_mask_apply(masks, row, x, y, len);
  const auto first = radius_row(*static_cast<const lv_draw_sw_mask_radius_param_t *>(masks[0]), row, x, y, len);
  if (!masks[1] || first == LV_DRAW_SW_MASK_RES_TRANSP)
    return first;
  const auto second = radius_row(*static_cast<const lv_draw_sw_mask_radius_param_t *>(masks[1]), row, x, y, len);
  return second == LV_DRAW_SW_MASK_RES_FULL_COVER ? first : second;
}
#endif

namespace {

// 与 LVGL 9.6 的 lv_color_16_16_mix_inlined() 保持逐位一致。
uint16_t mix_rgb565(uint16_t fg, uint16_t bg, uint8_t opa) {
  if (opa == 0 || fg == bg)
    return bg;
  if (opa == 255)
    return fg;

  const uint32_t mix5 = (static_cast<uint32_t>(opa) + 4) >> 3;
  const uint32_t fg_prep = (fg | (static_cast<uint32_t>(fg) << 16)) & 0x07E0F81Fu;
  const uint32_t bg_prep = (bg | (static_cast<uint32_t>(bg) << 16)) & 0x07E0F81Fu;
  const uint32_t result = ((((fg_prep - bg_prep) * mix5) >> 5) + bg_prep) & 0x07E0F81Fu;
  return static_cast<uint16_t>((result >> 16) | result);
}

inline uint16_t swap_rgb565(uint16_t value) {
  return static_cast<uint16_t>((value << 8) | (value >> 8));
}

inline uint16_t mix_rgb565_pixel(uint16_t fg, uint16_t bg, uint8_t opa, bool swapped) {
  if (swapped)
    bg = swap_rgb565(bg);
  bg = mix_rgb565(fg, bg, opa);
  return swapped ? swap_rgb565(bg) : bg;
}

bool valid_fill_dsc(const _lv_draw_sw_blend_fill_dsc_t *dsc) {
  if (dsc == nullptr || dsc->dest_buf == nullptr || dsc->dest_w <= 0 || dsc->dest_h <= 0 ||
      dsc->dest_stride <= 0 || static_cast<int64_t>(dsc->dest_w) * 2 > dsc->dest_stride) {
    return false;
  }
  const auto dest_addr = reinterpret_cast<uintptr_t>(dsc->dest_buf);
  return (dest_addr & 1) == 0 && (dsc->dest_stride & 1) == 0;
}

void make_blend_params(uint16_t fg, uint8_t opa, uint16_t *params) {
  const uint32_t mix5 = (static_cast<uint32_t>(opa) + 4) >> 3;
  params[0] = static_cast<uint16_t>((fg >> 11) & 0x1F);
  params[1] = static_cast<uint16_t>((fg >> 5) & 0x3F);
  params[2] = static_cast<uint16_t>(fg & 0x1F);
  params[3] = static_cast<uint16_t>(mix5);
  params[4] = 0x1F;
  params[5] = 0x3F;
  params[6] = 1;
  params[7] = 2048;
  params[8] = 32;
}

void blend_rows(const _lv_draw_sw_blend_fill_dsc_t *dsc, SolidKernel *kernel, const uint16_t *params,
                bool swapped, uint16_t fg) {
  const uint8_t opa = dsc->opa;
  int32_t width = dsc->dest_w;
  int32_t height = dsc->dest_h;
  if (dsc->dest_stride == width * 2) {
    width *= height;
    height = 1;
  }

  auto *row_bytes = static_cast<uint8_t *>(dsc->dest_buf);
  for (int32_t y = 0; y < height; ++y) {
    auto *row = reinterpret_cast<uint16_t *>(row_bytes);
    int32_t x = 0;

    // EE 对齐加载/存储要求 16 字节对齐；每行独立处理行首。
    const uintptr_t row_addr = reinterpret_cast<uintptr_t>(row);
    const int32_t head = std::min<int32_t>(width, ((16 - (row_addr & 15)) & 15) / 2);
    for (; x < head; ++x)
      row[x] = mix_rgb565_pixel(fg, row[x], opa, swapped);

    const int32_t blocks = (width - x) / 8;
    if (blocks > 0) {
      kernel(row + x, blocks, params);
      x += blocks * 8;
    }

    for (; x < width; ++x)
      row[x] = mix_rgb565_pixel(fg, row[x], opa, swapped);

    row_bytes += dsc->dest_stride;
  }
}

int blend_color_with_opa_impl(const void *dsc_ptr, bool swapped) {
  const auto *dsc = static_cast<const _lv_draw_sw_blend_fill_dsc_t *>(dsc_ptr);
  if (!valid_fill_dsc(dsc) || dsc->mask_buf != nullptr || dsc->opa >= LV_OPA_MAX)
    return LV_RESULT_INVALID;
  if (dsc->opa == 0)
    return LV_RESULT_OK;

  const uint16_t fg = lv_color_to_u16(dsc->color);

  // 汇编每次处理 8 个像素。参数由 C++ 预先拆成通道，循环内只做广播读取。
  alignas(16) uint16_t params[9];
  make_blend_params(fg, dsc->opa, params);

  const auto kernel = swapped ? lemonade_lvgl_s3_blend_rgb565_blocks_swapped : lemonade_lvgl_s3_blend_rgb565_blocks;
  blend_rows(dsc, kernel, params, swapped, fg);
  return LV_RESULT_OK;
}

template <bool Swapped, bool MixOpa>
int blend_color_with_mask_impl(const void *dsc_ptr) {
  const auto *dsc = static_cast<const _lv_draw_sw_blend_fill_dsc_t *>(dsc_ptr);
  if (!valid_fill_dsc(dsc) || !dsc->mask_buf || dsc->mask_stride < dsc->dest_w)
    return LV_RESULT_INVALID;

  const int32_t width = dsc->dest_w;
  const auto head_pixels = [](const void *row) -> int32_t {
    return ((16 - (reinterpret_cast<uintptr_t>(row) & 15)) & 15) / 2;
  };
  // Let LVGL handle narrow glyphs when no row can contain a full vector.
  if (width < 8 || ((dsc->dest_h == 1 || !(dsc->dest_stride & 15)) &&
                    width < head_pixels(dsc->dest_buf) + 8))
    return LV_RESULT_INVALID;

  const uint16_t fg = lv_color_to_u16(dsc->color);
  const uint16_t raw = Swapped ? swap_rgb565(fg) : fg;
  const uint32_t prepared = LV_COLOR_MIX_16_PREPARE(fg);
  const uint8_t opa = dsc->opa;
  alignas(16) uint16_t params[11];
  make_blend_params(fg, opa, params);
  params[3] = MixOpa ? opa : 256;  // 256 keeps mask bytes unchanged
  params[9] = 4;
  params[10] = raw;
  constexpr auto kernel = Swapped ? lemonade_lvgl_s3_a8_rgb565_swapped : lemonade_lvgl_s3_a8_rgb565;
  alignas(16) uint8_t scratch[64];

  for (int32_t y = 0; y < dsc->dest_h; ++y) {
    auto *dest = reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(dsc->dest_buf) +
                                              static_cast<std::size_t>(y) * dsc->dest_stride);
    const auto *mask = dsc->mask_buf + static_cast<std::size_t>(y) * dsc->mask_stride;
    const auto blend_one = [&](int32_t px) {
      const uint8_t alpha = MixOpa ? LV_OPA_MIX2(mask[px], opa) : mask[px];
      if (alpha >= LV_OPA_MAX)
        dest[px] = raw;
      else if (alpha != 0) {
        uint16_t bg = Swapped ? swap_rgb565(dest[px]) : dest[px];
        LV_COLOR_MIX_16_TO_16_PREPARED(bg, prepared, bg, alpha);
        dest[px] = Swapped ? swap_rgb565(bg) : bg;
      }
    };

    // Clipping changes both offsets. Never round down into an adjacent glyph.
    const int32_t head = std::min(width, head_pixels(dest));
    int32_t x = 0;
    for (; x < head; ++x)
      blend_one(x);
    int32_t count = (width - x) & ~7;
    if (count && !(reinterpret_cast<uintptr_t>(mask + x) & 7)) {
      kernel(dest + x, count / 8, params, mask + x);
      x += count;
    } else {
      // Only stage unaligned A8 bytes. Never read beyond a clipped mask row.
      while (count) {
        const int32_t n = std::min<int32_t>(count, sizeof(scratch));
        if (n == 8)
          std::memcpy(scratch, mask + x, 8);
        else
          std::memcpy(scratch, mask + x, n);
        kernel(dest + x, n / 8, params, scratch);
        count -= n;
        x += n;
      }
    }
    for (; x < width; ++x)
      blend_one(x);
  }
  return LV_RESULT_OK;
}

// Unaligned PIE loads combine two adjacent 16-byte words. Keep both words
// inside the visible row, even for cropped images at the end of an allocation.
struct ImageSpan {
  int32_t begin;
  int32_t end;
};

ImageSpan image_span(const uint16_t *dest, const uint8_t *src, int32_t width, int32_t bpp) {
  int32_t begin = ((16 - (reinterpret_cast<uintptr_t>(dest) & 15)) & 15) / 2;
  if (width - begin < 8)
    return {0, 0};
  int32_t end = begin + ((width - begin) & ~7);
  const uintptr_t first = reinterpret_cast<uintptr_t>(src) + begin * bpp;
  // BGR reads 3 x 8 bytes when aligned, otherwise two overlapping windows.
  if (first & (bpp == 3 ? 7 : 15)) {
    const uintptr_t limit = reinterpret_cast<uintptr_t>(src) + end * bpp;
    if (static_cast<int32_t>(first & 15) > begin * bpp)
      begin += 8;
    if (static_cast<int32_t>((16 - (limit & 15)) & 15) > (width - end) * bpp)
      end -= 8;
  }
  return begin < end ? ImageSpan{begin, end} : ImageSpan{0, 0};
}

void blend_image_span(ImageKernel *kernel, uint16_t *dest, const uint8_t *src, const uint8_t *mask,
                      int32_t count, int32_t bpp, const uint16_t *params, bool has_alpha) {
  if (!mask || !(reinterpret_cast<uintptr_t>(mask) & 7)) {
    kernel(dest, src, mask, count / 8, params, has_alpha);
    return;
  }
  // Only misaligned A8 needs staging. Source pixels stay in their original
  // byte order and the framebuffer is always read and written directly.
  alignas(16) uint8_t aligned_mask[64];
  while (count > 0) {
    const int32_t n = std::min<int32_t>(count, sizeof(aligned_mask));
    std::memcpy(aligned_mask, mask, n);
    kernel(dest, src, aligned_mask, n / 8, params, has_alpha);
    dest += n;
    src += n * bpp;
    mask += n;
    count -= n;
  }
}

// One row loop per source/destination pair. The four LVGL opacity hooks
// differ only in the mask pointer and the scale passed to the same kernel.
template <lv_color_format_t Format, bool DestSwapped>
int image_rows(const _lv_draw_sw_blend_image_dsc_t &dsc) {
  constexpr bool src_swapped = Format == LV_COLOR_FORMAT_RGB565_SWAPPED;
  constexpr bool has_alpha = Format == LV_COLOR_FORMAT_ARGB8888;
  constexpr int32_t bpp = (Format == LV_COLOR_FORMAT_RGB565 || src_swapped) ? 2 :
                          (Format == LV_COLOR_FORMAT_RGB888 ? 3 : 4);
  constexpr auto kernel = []() -> ImageKernel * {
    if constexpr (Format == LV_COLOR_FORMAT_RGB565)
      return DestSwapped ? lemonade_lvgl_s3_565_to_swapped : lemonade_lvgl_s3_565_to_native;
    if constexpr (Format == LV_COLOR_FORMAT_RGB565_SWAPPED)
      return DestSwapped ? lemonade_lvgl_s3_swap_to_swapped : lemonade_lvgl_s3_swap_to_native;
    if constexpr (Format == LV_COLOR_FORMAT_RGB888)
      return DestSwapped ? lemonade_lvgl_s3_bgr_to_swapped : lemonade_lvgl_s3_bgr_to_native;
    return DestSwapped ? lemonade_lvgl_s3_bgra_to_swapped : lemonade_lvgl_s3_bgra_to_native;
  }();
  constexpr auto copy = src_swapped == DestSwapped ? lemonade_lvgl_s3_copy_rgb565_blocks :
                                                   lemonade_lvgl_s3_swap_rgb565_blocks;
  if (!dsc.dest_buf || !dsc.src_buf || dsc.dest_w <= 0 || dsc.dest_h <= 0 ||
      dsc.blend_mode != LV_BLEND_MODE_NORMAL || dsc.src_color_format != Format ||
      dsc.dest_w > dsc.dest_stride / 2 || dsc.dest_w > dsc.src_stride / bpp ||
      (dsc.mask_buf && dsc.mask_stride < dsc.dest_w) ||
      (reinterpret_cast<uintptr_t>(dsc.dest_buf) & 1) || (dsc.dest_stride & 1))
    return LV_RESULT_INVALID;

  int32_t width = dsc.dest_w;
  int32_t height = dsc.dest_h;
  if (dsc.dest_stride == width * 2 && dsc.src_stride == width * bpp &&
      (!dsc.mask_buf || dsc.mask_stride == width) && height <= INT32_MAX / bpp / width) {
    width *= height;
    height = 1;
  }
  const bool opaque = dsc.opa >= LV_OPA_MAX;
  const bool copy_only = bpp == 2 && opaque && !dsc.mask_buf;
  // Offsets 0..8: channel constants. 10: fixed mix5. 12: alpha scale.
  // 14: rounding bias. 16..20: BGR packing masks and red multiplier.
  alignas(16) const uint16_t params[] = {1, 31, 63, 2048, 32, static_cast<uint16_t>((dsc.opa + 4) >> 3),
                                        static_cast<uint16_t>(opaque ? 256 : dsc.opa), 4, 0xf8, 0xfc00, 256};
  for (int32_t y = 0; y < height; ++y) {
    const auto offset = static_cast<std::size_t>(y);
    auto *dest = reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(dsc.dest_buf) + offset * dsc.dest_stride);
    const auto *src = static_cast<const uint8_t *>(dsc.src_buf) + offset * dsc.src_stride;
    const auto *mask = dsc.mask_buf ? dsc.mask_buf + offset * dsc.mask_stride : nullptr;
    const auto span = image_span(dest, src, width, bpp);
    // Fall back only before writing any pixel, never partway through a draw.
    if (!y && !span.end && (width < 8 || height == 1 || !((dsc.dest_stride | dsc.src_stride) & 15)))
      return LV_RESULT_INVALID;

    const auto blend_edge = [&](int32_t x) {
      const auto *p = src + x * bpp;
      uint8_t alpha;
      if constexpr (has_alpha) {
        alpha = p[3];
        if (mask)
          alpha = opaque ? LV_OPA_MIX2(alpha, mask[x]) : LV_OPA_MIX3(alpha, mask[x], dsc.opa);
        else if (!opaque)
          alpha = LV_OPA_MIX2(alpha, dsc.opa);
      } else {
        alpha = mask ? (opaque ? mask[x] : LV_OPA_MIX2(mask[x], dsc.opa)) : dsc.opa;
      }
      if (!alpha)
        return;
      uint16_t fg;
      if constexpr (bpp == 2) {
        std::memcpy(&fg, p, sizeof(fg));
        if constexpr (src_swapped)
          fg = swap_rgb565(fg);
      } else {
        fg = LV_COLOR_24_TO_16(p);
      }
      if (alpha >= LV_OPA_MAX)
        dest[x] = DestSwapped ? swap_rgb565(fg) : fg;
      else
        dest[x] = mix_rgb565_pixel(fg, dest[x], alpha, DestSwapped);
    };
    for (int32_t x = 0; x < span.begin; ++x)
      blend_edge(x);
    if (span.end) {
      const int32_t x = span.begin;
      const int32_t n = span.end - x;
      if (copy_only)
        copy(dest + x, src + x * bpp, n / 8);
      else
        blend_image_span(kernel, dest + x, src + x * bpp, mask ? mask + x : nullptr, n, bpp, params, has_alpha);
    }
    for (int32_t x = span.end; x < width; ++x)
      blend_edge(x);
  }
  return LV_RESULT_OK;
}

template <lv_color_format_t Format, bool DestSwapped = false>
int blend_image(const void *ptr) {
  const auto *dsc = static_cast<const _lv_draw_sw_blend_image_dsc_t *>(ptr);
  return dsc ? image_rows<Format, DestSwapped>(*dsc) : LV_RESULT_INVALID;
}

template <bool DestSwapped>
int blend_bgr_image(const void *ptr, uint8_t src_px_size) {
  if (src_px_size == 3)
    return blend_image<LV_COLOR_FORMAT_RGB888, DestSwapped>(ptr);
  if (src_px_size == 4)
    return blend_image<LV_COLOR_FORMAT_XRGB8888, DestSwapped>(ptr);
  return LV_RESULT_INVALID;
}

int fill_color_opaque_impl(const void *dsc_ptr, bool swapped) {
  const auto *dsc = static_cast<const _lv_draw_sw_blend_fill_dsc_t *>(dsc_ptr);
  if (!valid_fill_dsc(dsc) || dsc->mask_buf != nullptr || dsc->opa < LV_OPA_MAX)
    return LV_RESULT_INVALID;

  const uint16_t fg = lv_color_to_u16(dsc->color);
  const uint16_t raw = swapped ? swap_rgb565(fg) : fg;
  alignas(16) const uint16_t pattern[8] = {raw, raw, raw, raw, raw, raw, raw, raw};

  int32_t width = dsc->dest_w;
  int32_t height = dsc->dest_h;
  if (dsc->dest_stride == width * 2) {
    width *= height;
    height = 1;
  }

  auto *row_bytes = static_cast<uint8_t *>(dsc->dest_buf);
  for (int32_t y = 0; y < height; ++y) {
    auto *row = reinterpret_cast<uint16_t *>(row_bytes);
    int32_t x = 0;
    const uintptr_t row_addr = reinterpret_cast<uintptr_t>(row);
    const int32_t head = std::min<int32_t>(width, ((16 - (row_addr & 15)) & 15) / 2);
    for (; x < head; ++x)
      row[x] = raw;

    const int32_t blocks = (width - x) / 8;
    if (blocks > 0) {
      lemonade_lvgl_s3_fill_rgb565_blocks(row + x, blocks, pattern);
      x += blocks * 8;
    }
    for (; x < width; ++x)
      row[x] = raw;
    row_bytes += dsc->dest_stride;
  }
  return LV_RESULT_OK;
}

}  // namespace

extern "C" int lemonade_lvgl_s3_color_to_rgb565_with_opa(const void *dsc_ptr) {
  return blend_color_with_opa_impl(dsc_ptr, false);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_with_mask(const void *dsc_ptr) {
  return blend_color_with_mask_impl<false, false>(dsc_ptr);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_mix_mask_opa(const void *dsc_ptr) {
  return blend_color_with_mask_impl<false, true>(dsc_ptr);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_swapped_with_opa(const void *dsc_ptr) {
  return blend_color_with_opa_impl(dsc_ptr, true);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565(const void *dsc_ptr) {
  return fill_color_opaque_impl(dsc_ptr, false);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_swapped(const void *dsc_ptr) {
  return fill_color_opaque_impl(dsc_ptr, true);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_swapped_with_mask(const void *dsc_ptr) {
  return blend_color_with_mask_impl<true, false>(dsc_ptr);
}

extern "C" int lemonade_lvgl_s3_color_to_rgb565_swapped_mix_mask_opa(const void *dsc_ptr) {
  return blend_color_with_mask_impl<true, true>(dsc_ptr);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_copy(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_fixed_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_native(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565_SWAPPED>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_RGB565, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_mask(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_mix_mask_opa(const void *dsc) {
  return blend_image<LV_COLOR_FORMAT_ARGB8888, true>(dsc);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<false>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_with_opa(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<false>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_with_mask(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<false>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_mix_mask_opa(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<false>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_swapped(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<true>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_swapped_with_opa(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<true>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_swapped_with_mask(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<true>(dsc, src_px_size);
}

extern "C" int lemonade_lvgl_s3_rgb888_image_blend_swapped_mix_mask_opa(const void *dsc, uint8_t src_px_size) {
  return blend_bgr_image<true>(dsc, src_px_size);
}

#endif
