#include "lemonade.h"

#include "esphome/core/log.h"

namespace lemonade {
namespace {

static const char *const TAG = "lemonade";

}  // namespace

void LemonadeOS::setup() {
  storage().configure(this->prefer_sd_, this->sd_root_, this->internal_root_);
  media::configure(this->image_cache_bytes_);
  home().configure(this->app_dir_, this->grid_cols_, this->max_icons_, this->grid_first_x_, this->grid_dx_,
                   this->grid_first_y_, this->grid_dy_);
  ESP_LOGI(TAG, "服务层就绪：偏好 %s，写入根目录 %s", this->prefer_sd_ ? "SD 卡" : "内部存储",
           storage().root().c_str());
}

void LemonadeOS::loop() { chat().tick(); }

void LemonadeOS::dump_config() {
  ESP_LOGCONFIG(TAG, "LemonadeOS:");
  ESP_LOGCONFIG(TAG, "  存储偏好: %s", this->prefer_sd_ ? "优先 SD 卡" : "仅内部存储");
  ESP_LOGCONFIG(TAG, "  SD 根目录: %s", this->sd_root_.c_str());
  ESP_LOGCONFIG(TAG, "  内部根目录: %s", this->internal_root_.c_str());
  ESP_LOGCONFIG(TAG, "  图片缓存预算: %u 字节", (unsigned) this->image_cache_bytes_);
  ESP_LOGCONFIG(TAG, "  应用目录: %s", this->app_dir_.c_str());
  ESP_LOGCONFIG(TAG, "  网格: %d 列，最多 %u 个图标", this->grid_cols_, (unsigned) this->max_icons_);
}

}  // namespace lemonade
