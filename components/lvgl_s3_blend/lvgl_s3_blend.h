#pragma once

#include <stdint.h>

/* LVGL includes this from its custom software-renderer ASM hook. */
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_WITH_OPA(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_with_opa(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565(dsc) lemonade_lvgl_s3_color_to_rgb565(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_WITH_MASK(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_with_mask(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_mix_mask_opa(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_SWAPPED_WITH_OPA(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_swapped_with_opa(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_SWAPPED(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_swapped(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_SWAPPED_WITH_MASK(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_swapped_with_mask(dsc)
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565_SWAPPED_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_color_to_rgb565_swapped_mix_mask_opa(dsc)

/* Per-pixel source image blending into native RGB565. */
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565(dsc) \
  lemonade_lvgl_s3_rgb565_image_copy(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_WITH_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_fixed_opa(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_WITH_MASK(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_with_mask(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_mix_mask_opa(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_native(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_WITH_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_opa(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_WITH_MASK(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_mask(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_native_mix_mask_opa(dsc)

#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_WITH_OPA(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_with_opa(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_WITH_MASK(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_with_mask(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_mix_mask_opa(dsc)

/* RGB565-family sources to byte-swapped RGB565 framebuffer. */
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_SWAPPED(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_swapped_dest(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_opa(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_MASK(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_mask(dsc)
#define LV_DRAW_SW_RGB565_BLEND_NORMAL_TO_RGB565_SWAPPED_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_mix_mask_opa(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_SWAPPED(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_with_opa(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_MASK(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_with_mask(dsc)
#define LV_DRAW_SW_RGB565_SWAPPED_BLEND_NORMAL_TO_RGB565_SWAPPED_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_rgb565_swapped_image_blend_mix_mask_opa(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_SWAPPED(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_swapped_dest(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_OPA(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_opa(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_MASK(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_mask(dsc)
#define LV_DRAW_SW_ARGB8888_BLEND_NORMAL_TO_RGB565_SWAPPED_MIX_MASK_OPA(dsc) \
  lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_mix_mask_opa(dsc)

#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_WITH_OPA(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_with_opa(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_WITH_MASK(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_with_mask(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_MIX_MASK_OPA(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_mix_mask_opa(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_SWAPPED(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_swapped(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_OPA(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_swapped_with_opa(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_SWAPPED_WITH_MASK(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_swapped_with_mask(dsc, px_size)
#define LV_DRAW_SW_RGB888_BLEND_NORMAL_TO_RGB565_SWAPPED_MIX_MASK_OPA(dsc, px_size) \
  lemonade_lvgl_s3_rgb888_image_blend_swapped_mix_mask_opa(dsc, px_size)

/* lv_conf.h 在 LVGL 类型定义之前被包含，这里只能使用 C 基础类型。
 * 返回值沿用 lv_result_t 的 ABI：0 = LV_RESULT_INVALID（回退），1 = LV_RESULT_OK。 */
#ifdef __cplusplus
extern "C" {
#endif

int lemonade_lvgl_s3_color_to_rgb565_with_opa(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_with_mask(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_swapped_with_opa(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_swapped(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_swapped_with_mask(const void *dsc);
int lemonade_lvgl_s3_color_to_rgb565_swapped_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_copy(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_with_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_with_mask(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_fixed_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_native(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_with_mask(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_native_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_with_opa(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_with_mask(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_with_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_with_mask(const void *dsc);
int lemonade_lvgl_s3_rgb565_swapped_image_blend_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_opa(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_with_mask(const void *dsc);
int lemonade_lvgl_s3_rgb565_image_blend_swapped_dest_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_opa(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_with_mask(const void *dsc);
int lemonade_lvgl_s3_argb8888_image_blend_swapped_dest_mix_mask_opa(const void *dsc);
int lemonade_lvgl_s3_rgb888_image_blend(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_with_opa(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_with_mask(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_mix_mask_opa(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_swapped(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_swapped_with_opa(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_swapped_with_mask(const void *dsc, uint8_t src_px_size);
int lemonade_lvgl_s3_rgb888_image_blend_swapped_mix_mask_opa(const void *dsc, uint8_t src_px_size);

#ifdef __cplusplus
}
#endif
