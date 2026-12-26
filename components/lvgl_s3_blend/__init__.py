"""ESP32-S3 的 LVGL 软件混合 SIMD 内核。

只加速语义完全等价、且能安全处理边界的热路径；未覆盖的入口仍由 LVGL
自己的标量实现处理。该组件由 ``lemonade`` 自动加载，不需要 YAML 配置块。
"""

import esphome.config_validation as cv
from esphome.components.esp32 import add_src_cmake

CODEOWNERS = ["@Cookie987"]
DEPENDENCIES = ["esp32", "lvgl"]

CONFIG_SCHEMA = cv.Schema({})


async def to_code(config):
    # 只给自定义包装和汇编启用 SIMD 宏，避免全局 build_flag 让所有组件重编。
    # 这两个源必须和 LVGL 编进同一个静态库：LVGL 反向引用 src 时，归档顺序
    # 不保证第二次扫描能提取 libsrc.a 里的包装符号。先从 src 的源列表移除，
    # 再挂到 lvgl__lvgl 目标上；重编范围仍限制在 LVGL 自身。
    add_src_cmake(
        r"""
set(lvgl_s3_blend_include "${CMAKE_CURRENT_SOURCE_DIR}/esphome/components/lvgl_s3_blend/lvgl_s3_blend.h")
get_target_property(esphome_srcs ${COMPONENT_LIB} SOURCES)
list(FILTER esphome_srcs EXCLUDE REGEX "/lvgl_s3_blend/lvgl_s3_blend(_esp32s3)?[.](cpp|S)$")
set_property(TARGET ${COMPONENT_LIB} PROPERTY SOURCES ${esphome_srcs})
idf_component_get_property(esphome_lvgl_lib lvgl__lvgl COMPONENT_LIB)
# LVGL 9.6 has no custom ASM hook for radius rows. Redirect the declarations
# and calls only in these two translation units. Keep LVGL's mask.c intact.
idf_component_get_property(lemonade_lvgl_dir lvgl__lvgl COMPONENT_DIR)
set_property(SOURCE
    "${lemonade_lvgl_dir}/src/draw/sw/lv_draw_sw_fill.c"
    "${lemonade_lvgl_dir}/src/draw/sw/lv_draw_sw_border.c"
    TARGET_DIRECTORY ${esphome_lvgl_lib}
    APPEND PROPERTY COMPILE_DEFINITIONS
    lv_memset=lemonade_lvgl_s3_mask_set
    lv_draw_sw_mask_apply=lemonade_lvgl_s3_radius_apply
)
target_compile_definitions(${esphome_lvgl_lib} PRIVATE LEMONADE_LVGL_S3_BLEND=1)
target_compile_definitions(${esphome_lvgl_lib} PRIVATE
    LV_USE_DRAW_SW_ASM=LV_DRAW_SW_ASM_CUSTOM
    LV_DRAW_SW_ASM_CUSTOM_INCLUDE=\"${lvgl_s3_blend_include}\"
)
target_sources(${esphome_lvgl_lib} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/esphome/components/lvgl_s3_blend/lvgl_s3_blend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/esphome/components/lvgl_s3_blend/lvgl_s3_blend_esp32s3.S"
)
"""
    )
