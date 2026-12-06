#pragma once

// 主屏幕（桌面）模型：应用扫描、图标表、网格坐标、布局持久化。
//
// 原先这些逻辑（扫 /sdcard/opt、读 manifest.json、按网格算默认坐标、拖动吸附、
// 存 /data/app_layout.json）全部塞在 packages/s3_touch/script.yaml 的
// init_main_screen 里，而且初始化与"刷新外部应用"两处各抄了一遍。
//
// 这里只放"模型"，不碰 LVGL：LVGL 对象/动画仍在 YAML 里创建，通过 id 在这里登记。
// 好处是扫描与布局逻辑可以单独编译、单独验证，两处重复的代码也合成了一份。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lemonade {

// 包名 -> 页面 id（lv_page_xxx，'.' 换成 '_'）
std::string page_id_for(const std::string &pkg);

// 受限桌面（输入「备用密码」解锁后）的白名单：设置、时钟、天气、词典、日历、
// 计算器、百词斩。id 优先；商店应用的包名不受固件控制（比如百词斩），所以再按
// 显示名兜底。返回 true 表示这个应用在受限桌面上仍然显示。
bool app_allowed_when_restricted(const std::string &id, const std::string &title = "");

// 扫描结果：只是给 YAML 建图标用的临时数据，路径都按需拼，不再存 8 份 std::string。
struct ScannedApp {
  std::string id;
  std::string title;
  std::string dir;
  std::string icon_name;

  std::string icon_path() const { return this->dir + "/" + this->icon_name; }
  std::string icon_src() const { return std::string("A:") + this->icon_path(); }
  std::string init_path() const { return this->dir + "/init.lua"; }
  std::string main_path() const { return this->dir + "/main.lua"; }
  std::string page_name() const { return page_id_for(this->id); }
};

// 常驻模型：只留布局与查找需要的最小集（内存大头留给 YAML 侧已有的数组，
// 避免同一份数据在这里再复制一遍）。
struct HomeApp {
  std::string id;
  std::string title;
  int16_t x{0};
  int16_t y{0};
};

class Home {
 public:
  void configure(const std::string &app_dir, int grid_cols, size_t max_icons, int16_t first_x, int16_t dx,
                 int16_t first_y, int16_t dy);

  const std::string &app_dir() const { return this->app_dir_; }
  size_t max_icons() const { return this->max_icons_; }
  int grid_cols() const { return this->grid_cols_; }

  // 受限桌面（备用密码）开关：打开后桌面/应用列表只保留白名单应用。
  void set_restricted(bool restricted) { this->restricted_ = restricted; }
  bool restricted() const { return this->restricted_; }
  // 当前模式下该应用是否应该显示（组件只管模型，LVGL 的隐藏由 YAML 侧做）。
  bool visible(const std::string &id, const std::string &title = "") const;

  void reset();
  // 扫描 app_dir 下的每个应用目录，返回能上桌面的应用（已按目录顺序）。
  // platform 匹配 manifest 里的 platform 数组，type 必须是 app 且有 icon。
  std::vector<ScannedApp> scan(const std::string &platform) const;

  void add(const ScannedApp &app);
  const std::vector<HomeApp> &apps() const { return this->apps_; }
  const HomeApp *find(const std::string &id) const;
  int index_of(const std::string &id) const;

  // 第 index 个图标在网格里的默认偏移
  bool default_slot(size_t index, int16_t *x, int16_t *y) const;
  // 取布局里保存的坐标，没有则退化成默认坐标
  bool slot_for(size_t index, const std::string &id, int16_t *x, int16_t *y);
  int16_t snap_x(int16_t value) const;
  int16_t snap_y(int16_t value) const;

  void set_pos(const std::string &id, int16_t x, int16_t y);

  bool load_layout();
  bool save_layout();

 private:
  struct Slot {
    std::string id;
    int16_t x{0};
    int16_t y{0};
  };

  std::string app_dir_{"/sdcard/opt"};
  std::string layout_rel_{"home/layout.json"};
  int grid_cols_{3};
  size_t max_icons_{32};
  int16_t first_x_{-96};
  int16_t dx_{96};
  int16_t first_y_{-45};
  int16_t dy_{90};
  std::vector<HomeApp> apps_;
  std::vector<Slot> layout_;
  bool layout_loaded_{false};
  bool restricted_{false};
};

Home &home();

}  // namespace lemonade
