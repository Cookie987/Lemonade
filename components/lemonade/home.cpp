#include "home.h"

#include "psram_json.h"
#include "storage.h"

#include "esphome/core/log.h"

#include <ArduinoJson.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>

namespace lemonade {
namespace {

static const char *const TAG = "lemonade.home";

constexpr const char *kLegacyLayoutAbs = "/data/app_layout.json";

std::string read_abs(const std::string &abs) {
  std::string out;
  FILE *f = fopen(abs.c_str(), "rb");
  if (f == nullptr) return out;
  char buf[512];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}

int16_t nearest_in(int16_t value, const std::vector<int16_t> &candidates) {
  if (candidates.empty()) return value;
  int16_t best = candidates[0];
  int32_t best_delta = (int32_t) value - (int32_t) best;
  if (best_delta < 0) best_delta = -best_delta;
  for (size_t i = 1; i < candidates.size(); i++) {
    int32_t delta = (int32_t) value - (int32_t) candidates[i];
    if (delta < 0) delta = -delta;
    if (delta < best_delta) {
      best = candidates[i];
      best_delta = delta;
    }
  }
  return best;
}

}  // namespace

Home &home() {
  static Home instance;
  return instance;
}

void Home::configure(const std::string &app_dir, int grid_cols, size_t max_icons, int16_t first_x, int16_t dx,
                     int16_t first_y, int16_t dy) {
  this->app_dir_ = app_dir.empty() ? std::string("/sdcard/opt") : app_dir;
  this->grid_cols_ = grid_cols > 0 ? grid_cols : 3;
  this->max_icons_ = max_icons > 0 ? max_icons : 32;
  this->first_x_ = first_x;
  this->dx_ = dx;
  this->first_y_ = first_y;
  this->dy_ = dy;
}

void Home::reset() {
  this->apps_.clear();
  this->layout_.clear();
  this->layout_loaded_ = false;
}

std::string page_id_for(const std::string &pkg) {
  std::string page_id = std::string("lv_page_") + pkg;
  for (auto &ch : page_id) {
    if (ch == '.') ch = '_';
  }
  return page_id;
}

bool app_allowed_when_restricted(const std::string &id, const std::string &title) {
  // 内置应用（设置/时钟/天气）用固定 id；词典、日历、计算器是仓库里的 Lua 应用。
  static const char *const kAllowedIds[] = {
      "settings",              // 设置
      "timer",                 // 时钟（计时器/秒表）
      "weather",               // 天气
      "com.lemonade.clock",    // 商店里的时钟（预留）
      "com.lemonade.dictionary",
      "com.lemonade.calendar",
      "com.lemonade.calculator",
      "com.jiongji.lemonade.card",  // 百词斩
  };
  for (const char *allowed : kAllowedIds) {
    if (id == allowed) return true;
  }

  // 商店应用无法在固件里枚举包名（百词斩只给了 id，时钟可能来自商店），
  // 所以再按显示名兜底。只认白名单里的名字，不改变“其余全部隐藏”的规则。
  static const char *const kAllowedTitles[] = {
      "设置", "时钟", "秒表", "计时器", "天气", "词典", "日历", "计算器", "百词斩",
  };
  for (const char *allowed : kAllowedTitles) {
    if (!title.empty() && title.find(allowed) != std::string::npos) return true;
  }
  return false;
}

bool Home::visible(const std::string &id, const std::string &title) const {
  return !this->restricted_ || app_allowed_when_restricted(id, title);
}

std::vector<ScannedApp> Home::scan(const std::string &platform) const {
  std::vector<ScannedApp> found;
  DIR *dirp = opendir(this->app_dir_.c_str());
  if (dirp == nullptr) {
    ESP_LOGD(TAG, "打不开应用目录 %s", this->app_dir_.c_str());
    return found;
  }

  struct dirent *ent = nullptr;
  while ((ent = readdir(dirp)) != nullptr) {
    const char *name = ent->d_name;
    if (name == nullptr) continue;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

    const std::string pkg = name;
    const std::string app_dir = this->app_dir_ + "/" + pkg;
    struct stat stbuf;
    if (stat(app_dir.c_str(), &stbuf) != 0 || !S_ISDIR(stbuf.st_mode)) continue;

    const std::string manifest_path = app_dir + "/manifest.json";
    const std::string raw = read_abs(manifest_path);
    if (raw.empty()) {
      ESP_LOGD(TAG, "跳过 %s：没有 manifest", pkg.c_str());
      continue;
    }

    JsonDocument doc(&psram_json_allocator());
    if (deserializeJson(doc, raw)) {
      ESP_LOGD(TAG, "跳过 %s：manifest 解析失败", pkg.c_str());
      continue;
    }

    bool platform_ok = false;
    if (doc["platform"].is<JsonArray>()) {
      for (JsonVariant value : doc["platform"].as<JsonArray>()) {
        const char *item = value.as<const char *>();
        if (item != nullptr && platform == item) {
          platform_ok = true;
          break;
        }
      }
    }
    if (!platform_ok) {
      ESP_LOGD(TAG, "跳过 %s：platform 不匹配", pkg.c_str());
      continue;
    }

    // type=lib 是纯库包（给 require 用），不进桌面
    const std::string type = doc["type"] | "app";
    if (type != "app") {
      ESP_LOGD(TAG, "跳过 %s：type=%s", pkg.c_str(), type.c_str());
      continue;
    }

    const std::string icon_rel = doc["icon"] | "";
    if (icon_rel.empty()) {
      ESP_LOGD(TAG, "跳过 %s：没有 icon", pkg.c_str());
      continue;
    }

    ScannedApp app;
    app.id = pkg;
    app.title = doc["name"] | pkg.c_str();
    app.dir = app_dir;
    app.icon_name = icon_rel;
    found.push_back(std::move(app));
  }
  closedir(dirp);

  std::sort(found.begin(), found.end(), [](const ScannedApp &a, const ScannedApp &b) { return a.id < b.id; });
  ESP_LOGD(TAG, "扫描到 %u 个应用", (unsigned) found.size());
  return found;
}

void Home::add(const ScannedApp &app) {
  if (this->apps_.size() >= this->max_icons_) {
    ESP_LOGW(TAG, "图标已满（%u），忽略 %s", (unsigned) this->max_icons_, app.id.c_str());
    return;
  }
  // 只留 id/title/坐标：图标路径等细节 YAML 侧自己已经有数组了，不重复存
  HomeApp entry;
  entry.id = app.id;
  entry.title = app.title;
  this->apps_.push_back(std::move(entry));
}

const HomeApp *Home::find(const std::string &id) const {
  for (const auto &app : this->apps_) {
    if (app.id == id) return &app;
  }
  return nullptr;
}

int Home::index_of(const std::string &id) const {
  for (size_t i = 0; i < this->apps_.size(); i++) {
    if (this->apps_[i].id == id) return (int) i;
  }
  return -1;
}


bool Home::default_slot(size_t index, int16_t *x, int16_t *y) const {
  if (x == nullptr || y == nullptr) return false;
  const size_t cols = (size_t) this->grid_cols_;
  const size_t col = index % cols;
  size_t row = index / cols;
  const size_t rows = (size_t) ((this->max_icons_ + cols - 1) / cols);
  if (row >= rows) row = rows > 0 ? rows - 1 : 0;
  *x = (int16_t) (this->first_x_ + this->dx_ * (int16_t) col);
  *y = (int16_t) (this->first_y_ + this->dy_ * (int16_t) row);
  return true;
}

bool Home::slot_for(size_t index, const std::string &id, int16_t *x, int16_t *y) {
  if (x == nullptr || y == nullptr) return false;
  if (!this->layout_loaded_) this->load_layout();
  for (const auto &slot : this->layout_) {
    if (slot.id == id) {
      *x = slot.x;
      *y = slot.y;
      return true;
    }
  }
  return this->default_slot(index, x, y);
}

int16_t Home::snap_x(int16_t value) const {
  std::vector<int16_t> candidates;
  for (int i = 0; i < this->grid_cols_; i++) candidates.push_back((int16_t) (this->first_x_ + this->dx_ * i));
  return nearest_in(value, candidates);
}

int16_t Home::snap_y(int16_t value) const {
  std::vector<int16_t> candidates;
  const size_t rows = (size_t) ((this->max_icons_ + (size_t) this->grid_cols_ - 1) / (size_t) this->grid_cols_);
  for (size_t i = 0; i < rows; i++) candidates.push_back((int16_t) (this->first_y_ + this->dy_ * (int16_t) i));
  if (candidates.empty()) return value;
  // 和改造前一致：整张网格（max_icons 铺满的行数）都能吸附，允许把图标拖到下面的空行
  return nearest_in(value, candidates);
}

void Home::set_pos(const std::string &id, int16_t x, int16_t y) {
  for (auto &slot : this->layout_) {
    if (slot.id == id) {
      slot.x = x;
      slot.y = y;
      return;
    }
  }
  this->layout_.push_back(Slot{id, x, y});
}

bool Home::load_layout() {
  this->layout_.clear();
  this->layout_loaded_ = true;

  std::string raw;
  if (!storage().read_all(this->layout_rel_, &raw) || raw.empty()) {
    // 旧版本把布局写在内部存储根上
    if (storage().exists(kLegacyLayoutAbs)) {
      raw = read_abs(kLegacyLayoutAbs);
      if (!raw.empty()) {
        storage().write_atomic(this->layout_rel_, raw.data(), raw.size());
        ESP_LOGI(TAG, "已迁移旧桌面布局");
      }
    }
  }
  if (raw.empty()) return false;

  JsonDocument doc(&psram_json_allocator());
  if (deserializeJson(doc, raw)) {
    ESP_LOGW(TAG, "桌面布局解析失败");
    return false;
  }
  for (JsonObject item : doc["icons"].as<JsonArray>()) {
    const std::string id = item["id"] | "";
    if (id.empty()) continue;
    this->layout_.push_back(Slot{id, (int16_t) (item["x"] | 0), (int16_t) (item["y"] | 0)});
  }

  // 同步到图标表
  for (auto &app : this->apps_) {
    for (const auto &slot : this->layout_) {
      if (slot.id == app.id) {
        app.x = slot.x;
        app.y = slot.y;
        break;
      }
    }
  }
  ESP_LOGD(TAG, "桌面布局载入 %u 项", (unsigned) this->layout_.size());
  return true;
}

bool Home::save_layout() {
  JsonDocument doc(&psram_json_allocator());
  JsonArray arr = doc["icons"].to<JsonArray>();
  for (const auto &slot : this->layout_) {
    if (slot.id.empty()) continue;
    JsonObject item = arr.add<JsonObject>();
    item["id"] = slot.id.c_str();
    item["x"] = slot.x;
    item["y"] = slot.y;
  }
  std::string out;
  serializeJson(doc, out);
  return storage().write_atomic(this->layout_rel_, out.data(), out.size());
}

}  // namespace lemonade
