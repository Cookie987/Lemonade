#pragma once

// 运行时图片：从文件/内存解码 JPEG、PNG，得到可直接交给 LVGL 的 esphome::image::Image。
//
// 原先这是两个散落在 packages/s3_touch/ 下的 .cpp（background_runtime_image /
// runtime_icon_image）：各自一份 PSRAM 分配器、各自一套缩放 + RGB565 转换、各自一份
// 缓存策略。现在合并到这里，缓存改成一个字节预算（可配置），并保留旧命名空间转发，
// 已有 YAML 调用点不用改。

#include "esphome/components/image/image.h"

#include <cstddef>
#include <cstdint>

namespace lemonade::media {

// 图标缓存总预算（字节）。超预算时新图标不再解码，回落成 LVGL 文件源。
void configure(size_t icon_cache_bytes);
size_t icon_cache_bytes();
size_t icon_cache_used();

// —— 全屏背景图（JPEG，缩放到 320x240 的 RGB565）——
bool background_load_file(const char *path);
bool background_load_memory(const uint8_t *data, size_t size);
void background_clear();
bool background_loaded();
esphome::image::Image *background();

// —— 图标（PNG，带 alpha）——
esphome::image::Image *icon(const char *path, int width = 96, int height = 96);
void icon_cache_purge();

}  // namespace lemonade::media

// —— 兼容层：迁移前的两个命名空间，保留给现有 YAML 调用点 ——
namespace lemonade::background {

bool load_custom_background_jpg_from_memory(const uint8_t *data, size_t size);
bool load_custom_background_jpg_from_file(const char *path);
void clear_custom_background_image();
bool has_custom_background_image();
esphome::image::Image *get_custom_background_image();

}  // namespace lemonade::background

namespace lemonade::runtime_icon {

esphome::image::Image *load_png_icon(const char *path, int width = 96, int height = 96);

}  // namespace lemonade::runtime_icon
