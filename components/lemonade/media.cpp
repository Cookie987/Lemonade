#include "media.h"

#include "esphome/components/display/display_buffer.h"
#include "esphome/core/application.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#ifdef USE_ESP_IDF
#include <esp_task_wdt.h>
#endif

#include <JPEGDEC.h>
#include <pngle.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace lemonade::media {
namespace {

static const char *const TAG = "lemonade.media";

// 全屏背景：屏幕物理分辨率
static constexpr int kBackgroundWidth = 320;
static constexpr int kBackgroundHeight = 240;
// 默认图标缓存预算；由组件配置覆盖
static constexpr size_t kDefaultIconCacheBytes = 1536 * 1024;

size_t g_icon_budget = kDefaultIconCacheBytes;
size_t g_icon_used = 0;

void feed_wdt() {
#ifdef USE_ESP_IDF
  if (esp_task_wdt_status(nullptr) == ESP_OK) {
    esphome::App.feed_wdt();
  }
#else
  esphome::App.feed_wdt();
#endif
}

bool read_file(const char *path, std::vector<uint8_t> *out) {
  out->clear();
  FILE *f = fopen(path, "rb");
  if (f == nullptr) return false;
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return false;
  }
  const long size = ftell(f);
  if (size <= 0) {
    fclose(f);
    return false;
  }
  fseek(f, 0, SEEK_SET);
  out->resize(static_cast<size_t>(size));
  const size_t read = fread(out->data(), 1, out->size(), f);
  fclose(f);
  return read == out->size();
}

bool ends_with_png(const std::string &path) {
  if (path.size() < 4) return false;
  const size_t off = path.size() - 4;
  return std::tolower(static_cast<unsigned char>(path[off + 0])) == '.' &&
         std::tolower(static_cast<unsigned char>(path[off + 1])) == 'p' &&
         std::tolower(static_cast<unsigned char>(path[off + 2])) == 'n' &&
         std::tolower(static_cast<unsigned char>(path[off + 3])) == 'g';
}

uint16_t rgb565(const esphome::Color &color) {
  return esphome::display::ColorUtil::color_to_565(color);
}

// ---------------------------------------------------------------------------
// 全屏背景（JPEG）
// ---------------------------------------------------------------------------
class JpegBackgroundImage : public esphome::image::Image {
 public:
  JpegBackgroundImage()
      : Image(nullptr, 0, 0, esphome::image::IMAGE_TYPE_RGB565, esphome::image::TRANSPARENCY_OPAQUE) {}

  ~JpegBackgroundImage() { this->release(); }

  bool load_from_memory(const uint8_t *data, size_t size) {
    this->release();
    if (data == nullptr || size == 0) {
      ESP_LOGW(TAG, "没有 JPEG 数据");
      return false;
    }

    if (!this->jpeg_.openRAM(const_cast<uint8_t *>(data), size, &JpegBackgroundImage::draw_callback_)) {
      ESP_LOGE(TAG, "打开 JPEG 失败：%d", this->jpeg_.getLastError());
      return false;
    }

    const auto jpeg_type = this->jpeg_.getJPEGType();
    if (jpeg_type == JPEG_MODE_INVALID) {
      ESP_LOGE(TAG, "不支持的 JPEG");
      this->jpeg_.close();
      return false;
    }
    if (jpeg_type == JPEG_MODE_PROGRESSIVE) {
      ESP_LOGE(TAG, "不支持渐进式 JPEG");
      this->jpeg_.close();
      return false;
    }

    this->source_width_ = this->jpeg_.getWidth();
    this->source_height_ = this->jpeg_.getHeight();
    if (this->source_width_ <= 0 || this->source_height_ <= 0) {
      ESP_LOGE(TAG, "JPEG 尺寸非法：%dx%d", this->source_width_, this->source_height_);
      this->jpeg_.close();
      return false;
    }

    if (!this->allocate_buffer_(kBackgroundWidth, kBackgroundHeight)) {
      ESP_LOGE(TAG, "背景缓冲区分配失败");
      this->jpeg_.close();
      return false;
    }

    this->jpeg_.setUserPointer(this);
    this->jpeg_.setPixelType(RGB8888);
    if (!this->jpeg_.decode(0, 0, 0)) {
      ESP_LOGE(TAG, "JPEG 解码失败：%d", this->jpeg_.getLastError());
      this->jpeg_.close();
      this->release();
      return false;
    }

    this->jpeg_.close();
    ESP_LOGI(TAG, "背景图已载入 RAM：%dx%d -> %dx%d", this->source_width_, this->source_height_, this->width_,
             this->height_);
    return true;
  }

  void release() {
    if (this->buffer_ != nullptr) {
      this->allocator_.deallocate(this->buffer_, this->buffer_size_);
      this->buffer_ = nullptr;
      this->buffer_size_ = 0;
    }
    this->data_start_ = nullptr;
    this->width_ = 0;
    this->height_ = 0;
    this->source_width_ = 0;
    this->source_height_ = 0;
#ifdef USE_LVGL
    std::memset(&this->dsc_, 0, sizeof(this->dsc_));
#endif
  }

  bool is_loaded() const { return this->buffer_ != nullptr; }

 private:
  static int draw_callback_(JPEGDRAW *jpeg) {
    auto *self = static_cast<JpegBackgroundImage *>(jpeg->pUser);
    if (self == nullptr) return 0;

    feed_wdt();

    size_t position = 0;
    const size_t height = static_cast<size_t>(jpeg->iHeight);
    const size_t width = static_cast<size_t>(jpeg->iWidth);

    for (size_t y = 0; y < height; y++) {
      for (size_t x = 0; x < width; x++) {
        auto rg = esphome::decode_value(jpeg->pPixels[position++]);
        auto ba = esphome::decode_value(jpeg->pPixels[position++]);
        esphome::Color color(rg[1], rg[0], ba[1], ba[0]);
        self->draw_scaled_pixel_(jpeg->x + static_cast<int>(x), jpeg->y + static_cast<int>(y), color);
      }
    }
    return 1;
  }

  bool allocate_buffer_(int width, int height) {
    const size_t required_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 2;
    auto *buffer = this->allocator_.allocate(required_size);
    if (buffer == nullptr) return false;

    std::memset(buffer, 0, required_size);
    this->buffer_ = buffer;
    this->buffer_size_ = required_size;
    this->data_start_ = this->buffer_;
    this->width_ = width;
    this->height_ = height;
    return true;
  }

  void draw_scaled_pixel_(int source_x, int source_y, const esphome::Color &color) {
    if (this->buffer_ == nullptr || this->source_width_ <= 0 || this->source_height_ <= 0) return;

    const int x0 = source_x * this->width_ / this->source_width_;
    const int x1 =
        std::min(this->width_, ((source_x + 1) * this->width_ + this->source_width_ - 1) / this->source_width_);
    const int y0 = source_y * this->height_ / this->source_height_;
    const int y1 =
        std::min(this->height_, ((source_y + 1) * this->height_ + this->source_height_ - 1) / this->source_height_);
    if (x0 >= this->width_ || y0 >= this->height_) return;

    const uint16_t color565 = rgb565(color);
    const uint8_t lo = static_cast<uint8_t>(color565 & 0xFF);
    const uint8_t hi = static_cast<uint8_t>((color565 >> 8) & 0xFF);

    for (int y = y0; y < y1; y++) {
      for (int x = x0; x < x1; x++) {
        const size_t pos = static_cast<size_t>(x + y * this->width_) * 2;
        this->buffer_[pos + 0] = lo;
        this->buffer_[pos + 1] = hi;
      }
    }
  }

  JPEGDEC jpeg_{};
  esphome::RAMAllocator<uint8_t> allocator_{esphome::RAMAllocator<uint8_t>::ALLOC_EXTERNAL};
  uint8_t *buffer_{nullptr};
  size_t buffer_size_{0};
  int source_width_{0};
  int source_height_{0};
};

JpegBackgroundImage &background_instance() {
  EXT_RAM_BSS_ATTR static JpegBackgroundImage instance;
  return instance;
}

// ---------------------------------------------------------------------------
// 图标（PNG，带 alpha）
// ---------------------------------------------------------------------------
class PngIconImage : public esphome::image::Image {
 public:
  PngIconImage(int target_width, int target_height)
      : Image(nullptr, 0, 0, esphome::image::IMAGE_TYPE_RGB565, esphome::image::TRANSPARENCY_ALPHA_CHANNEL),
        target_width_(target_width),
        target_height_(target_height) {}

  ~PngIconImage() { this->release(); }

  size_t allocated_bytes() const { return this->buffer_size_ + PNGLE_T_SIZE; }

  bool load_from_file(const char *path) {
    if (path == nullptr || path[0] == '\0') {
      ESP_LOGW(TAG, "没有图标路径");
      return false;
    }
    std::vector<uint8_t> data;
    if (!read_file(path, &data)) {
      ESP_LOGW(TAG, "读取图标失败：%s", path);
      return false;
    }
    return this->load_from_memory(data.data(), data.size());
  }

  bool load_from_memory(const uint8_t *data, size_t size) {
    this->release();
    this->pixels_decoded_ = 0;

    auto *pngle = this->allocator_.allocate(1, PNGLE_T_SIZE);
    if (pngle == nullptr) {
      ESP_LOGE(TAG, "PNG 解码器分配失败");
      return false;
    }

    std::memset(pngle, 0, PNGLE_T_SIZE);
    pngle_reset(pngle);
    pngle_set_user_data(pngle, this);
    pngle_set_init_callback(pngle, &PngIconImage::init_callback_);
    pngle_set_draw_callback(pngle, &PngIconImage::draw_callback_);

    const int fed = pngle_feed(pngle, data, size);
    if (fed < 0) {
      ESP_LOGE(TAG, "PNG 解码失败：%s", pngle_error(pngle));
      pngle_reset(pngle);
      this->allocator_.deallocate(pngle, PNGLE_T_SIZE);
      this->release();
      return false;
    }

    pngle_reset(pngle);
    this->allocator_.deallocate(pngle, PNGLE_T_SIZE);

    if (this->buffer_ == nullptr) {
      ESP_LOGE(TAG, "PNG 解码没有产生缓冲区");
      return false;
    }
    ESP_LOGD(TAG, "图标已载入 RAM：%dx%d -> %dx%d", this->source_width_, this->source_height_, this->width_,
             this->height_);
    return true;
  }

  void release() {
    if (this->buffer_ != nullptr) {
      this->buffer_allocator_.deallocate(this->buffer_, this->buffer_size_);
      this->buffer_ = nullptr;
      this->buffer_size_ = 0;
    }
    this->data_start_ = nullptr;
    this->width_ = 0;
    this->height_ = 0;
    this->source_width_ = 0;
    this->source_height_ = 0;
    this->pixels_decoded_ = 0;
#ifdef USE_LVGL
    std::memset(&this->dsc_, 0, sizeof(this->dsc_));
#endif
  }

 private:
  static void init_callback_(pngle_t *pngle, uint32_t w, uint32_t h) {
    auto *self = static_cast<PngIconImage *>(pngle_get_user_data(pngle));
    if (self == nullptr) return;
    self->initialize_size_(static_cast<int>(w), static_cast<int>(h));
  }

  static void draw_callback_(pngle_t *pngle, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             const uint8_t rgba[4]) {
    auto *self = static_cast<PngIconImage *>(pngle_get_user_data(pngle));
    if (self == nullptr) return;

    self->draw_scaled_rect_(static_cast<int>(x), static_cast<int>(y), static_cast<int>(w), static_cast<int>(h),
                            esphome::Color(rgba[0], rgba[1], rgba[2], rgba[3]));

    self->pixels_decoded_ += w * h;
    if ((self->pixels_decoded_ % 1024U) < (w * h)) feed_wdt();
  }

  void initialize_size_(int source_width, int source_height) {
    this->source_width_ = source_width;
    this->source_height_ = source_height;
    const int out_width = this->target_width_ > 0 ? this->target_width_ : source_width;
    const int out_height = this->target_height_ > 0 ? this->target_height_ : source_height;
    this->allocate_buffer_(out_width, out_height);
  }

  bool allocate_buffer_(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const size_t required_size = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    auto *buffer = this->buffer_allocator_.allocate(required_size);
    if (buffer == nullptr) {
      ESP_LOGE(TAG, "图标缓冲区分配失败：%dx%d", width, height);
      return false;
    }
    std::memset(buffer, 0, required_size);
    this->buffer_ = buffer;
    this->buffer_size_ = required_size;
    this->width_ = width;
    this->height_ = height;
    this->data_start_ = this->buffer_;
    return true;
  }

  void draw_scaled_rect_(int x, int y, int w, int h, const esphome::Color &color) {
    if (this->buffer_ == nullptr || this->source_width_ <= 0 || this->source_height_ <= 0) return;

    const int x0 = x * this->width_ / this->source_width_;
    const int x1 =
        std::min(this->width_, ((x + w) * this->width_ + this->source_width_ - 1) / this->source_width_);
    const int y0 = y * this->height_ / this->source_height_;
    const int y1 =
        std::min(this->height_, ((y + h) * this->height_ + this->source_height_ - 1) / this->source_height_);
    if (x0 >= this->width_ || y0 >= this->height_) return;

    const uint16_t color565 = rgb565(color);
    const uint8_t lo = static_cast<uint8_t>(color565 & 0xFF);
    const uint8_t hi = static_cast<uint8_t>((color565 >> 8) & 0xFF);
    const size_t alpha_base = static_cast<size_t>(this->width_) * static_cast<size_t>(this->height_) * 2;

    for (int yy = y0; yy < y1; yy++) {
      for (int xx = x0; xx < x1; xx++) {
        const size_t pixel_index = static_cast<size_t>(xx + yy * this->width_);
        this->buffer_[pixel_index * 2 + 0] = lo;
        this->buffer_[pixel_index * 2 + 1] = hi;
        this->buffer_[alpha_base + pixel_index] = color.w;
      }
    }
  }

  const int target_width_{0};
  const int target_height_{0};
  int source_width_{0};
  int source_height_{0};
  uint32_t pixels_decoded_{0};
  uint8_t *buffer_{nullptr};
  size_t buffer_size_{0};
  esphome::RAMAllocator<uint8_t> buffer_allocator_{esphome::RAMAllocator<uint8_t>::ALLOC_EXTERNAL};
  esphome::RAMAllocator<pngle_t> allocator_;
};

struct CacheEntry {
  std::string path;
  int width;
  int height;
  std::unique_ptr<PngIconImage> image;
};

std::vector<CacheEntry> &icon_cache() {
  static std::vector<CacheEntry> cache;
  return cache;
}

}  // namespace

// ---------------------------------------------------------------------------
// 公共接口
// ---------------------------------------------------------------------------
void configure(size_t icon_cache_bytes) {
  if (icon_cache_bytes > 0) g_icon_budget = icon_cache_bytes;
}

size_t icon_cache_bytes() { return g_icon_budget; }
size_t icon_cache_used() { return g_icon_used; }

bool background_load_file(const char *path) {
  if (path == nullptr || path[0] == '\0') {
    ESP_LOGW(TAG, "没有背景图路径");
    return false;
  }
  std::vector<uint8_t> data;
  if (!read_file(path, &data)) {
    ESP_LOGW(TAG, "读取背景图失败：%s", path);
    return false;
  }
  return background_load_memory(data.data(), data.size());
}

bool background_load_memory(const uint8_t *data, size_t size) {
  return background_instance().load_from_memory(data, size);
}

void background_clear() { background_instance().release(); }

bool background_loaded() { return background_instance().is_loaded(); }

esphome::image::Image *background() {
  return background_instance().is_loaded() ? &background_instance() : nullptr;
}

esphome::image::Image *icon(const char *path, int width, int height) {
  if (path == nullptr || path[0] == '\0') return nullptr;
  const std::string key = path;
  if (!ends_with_png(key)) return nullptr;

  for (auto &entry : icon_cache()) {
    if (entry.path == key && entry.width == width && entry.height == height) return entry.image.get();
  }

  auto image = std::make_unique<PngIconImage>(width, height);
  // 先按最坏情况估算占用，超预算就不再解码（避免把 PSRAM 吃光）
  const size_t estimate = static_cast<size_t>(width > 0 ? width : 96) * (height > 0 ? height : 96) * 3 +
                          PNGLE_T_SIZE;
  if (g_icon_used + estimate > g_icon_budget) {
    ESP_LOGW(TAG, "图标缓存已满（%u/%u 字节），%s 改用文件源", (unsigned) g_icon_used, (unsigned) g_icon_budget,
             path);
    return nullptr;
  }

  if (!image->load_from_file(path)) return nullptr;

  auto *raw = image.get();
  g_icon_used += image->allocated_bytes();
  icon_cache().push_back(CacheEntry{key, width, height, std::move(image)});
  return raw;
}

void icon_cache_purge() {
  icon_cache().clear();
  g_icon_used = 0;
}

}  // namespace lemonade::media

// ---------------------------------------------------------------------------
// 兼容层
// ---------------------------------------------------------------------------
namespace lemonade::background {

bool load_custom_background_jpg_from_memory(const uint8_t *data, size_t size) {
  return media::background_load_memory(data, size);
}
bool load_custom_background_jpg_from_file(const char *path) { return media::background_load_file(path); }
void clear_custom_background_image() { media::background_clear(); }
bool has_custom_background_image() { return media::background_loaded(); }
esphome::image::Image *get_custom_background_image() { return media::background(); }

}  // namespace lemonade::background

namespace lemonade::runtime_icon {

esphome::image::Image *load_png_icon(const char *path, int width, int height) {
  return media::icon(path, width, height);
}

}  // namespace lemonade::runtime_icon
