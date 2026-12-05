#pragma once

// LemonadeOS 服务层组件。
//
// 这个组件不做 UI，它是"固件里那些跟界面无关的东西"的落脚点：
//   * storage —— 写内部 flash 还是写 SD 卡，以及据此拼路径、原子写、追加写
//   * log_store / chat —— 聊天消息的 RAM ring + 追加式落盘、联系人模型
//   * media —— 运行时图片（全屏背景 JPEG、应用图标 PNG）解码与缓存
//   * home —— 主屏幕模型（应用扫描、图标表、网格坐标、布局持久化）
//
// 用法：YAML 里配一个 lemonade: 块，然后 lambda 里直接调 lemonade::chat() 之类的
// 自由函数。这些服务是静态单例，组件没配置也能用（默认走内部存储），因此不会因为
// setup 顺序问题崩掉。
//
// 边界规矩：组件里不放 LVGL 对象、不做页面布局、不执行动画。凡是需要 lv_* 的东西
// 都留在 YAML 里，组件只提供数据与行为。

#include "esphome/core/component.h"

#include "chat.h"
#include "home.h"
#include "log_store.h"
#include "media.h"
#include "storage.h"

#include <cstdint>
#include <string>

namespace lemonade {

class LemonadeOS : public esphome::Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return esphome::setup_priority::HARDWARE; }

  void set_prefer_sd(bool prefer_sd) { this->prefer_sd_ = prefer_sd; }
  void set_sd_root(const std::string &root) { this->sd_root_ = root; }
  void set_internal_root(const std::string &root) { this->internal_root_ = root; }
  void set_image_cache_bytes(size_t bytes) { this->image_cache_bytes_ = bytes; }
  void set_app_dir(const std::string &app_dir) { this->app_dir_ = app_dir; }
  void set_grid(int cols, size_t max_icons, int16_t first_x, int16_t dx, int16_t first_y, int16_t dy) {
    this->grid_cols_ = cols;
    this->max_icons_ = max_icons;
    this->grid_first_x_ = first_x;
    this->grid_dx_ = dx;
    this->grid_first_y_ = first_y;
    this->grid_dy_ = dy;
  }

 private:
  bool prefer_sd_{true};
  std::string sd_root_{"/sdcard/var"};
  std::string internal_root_{"/data"};
  size_t image_cache_bytes_{1536 * 1024};
  std::string app_dir_{"/sdcard/opt"};
  int grid_cols_{3};
  size_t max_icons_{32};
  int16_t grid_first_x_{-96};
  int16_t grid_dx_{96};
  int16_t grid_first_y_{-45};
  int16_t grid_dy_{90};
};

}  // namespace lemonade
