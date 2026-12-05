#include "storage.h"

#include "esphome/core/log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lemonade {
namespace {

static const char *const TAG = "lemonade.storage";

// 逐级创建目录（等价 mkdir -p）。abs 必须是绝对路径。
bool mkdir_p(const std::string &abs) {
  if (abs.empty()) return false;
  std::string cur;
  size_t i = 0;
  if (abs[0] == '/') {
    cur = "/";
    i = 1;
  }
  while (i <= abs.size()) {
    size_t slash = abs.find('/', i);
    if (slash == std::string::npos) slash = abs.size();
    if (slash == i) {  // 连续的 '/'
      i = slash + 1;
      continue;
    }
    if (cur.size() > 1 || cur.empty()) cur += '/';
    cur += abs.substr(i, slash - i);
    if (mkdir(cur.c_str(), 0777) != 0 && errno != EEXIST) {
      // 已挂载的根目录（如 /sdcard）可能不允许建，直接汇报
      if (errno != EEXIST) return false;
    }
    i = slash + 1;
  }
  return true;
}

// 截断相对路径的最后一个 '/'，得到父目录；没有 '/' 时返回空串。
std::string dir_of(const std::string &rel) {
  size_t pos = rel.find_last_of('/');
  return pos == std::string::npos ? std::string() : rel.substr(0, pos);
}

bool ends_with(const std::string &s, const std::string &suffix) {
  if (suffix.empty()) return true;
  if (s.size() < suffix.size()) return false;
  return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(const std::string &s, const std::string &prefix) {
  if (prefix.empty()) return true;
  if (s.size() < prefix.size()) return false;
  return s.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

void Storage::configure(bool prefer_sd, const std::string &sd_root, const std::string &internal_root) {
  this->prefer_sd_ = prefer_sd;
  this->sd_root_ = sd_root.empty() ? std::string("/sdcard/var") : sd_root;
  this->internal_root_ = internal_root.empty() ? std::string("/data") : internal_root;
}

void Storage::set_sd_available(bool available) {
  if (this->sd_available_ == available) return;
  this->sd_available_ = available;
  ESP_LOGI(TAG, "SD 卡%s，当前写入根目录 %s", available ? "可用" : "不可用", this->root().c_str());
}

void Storage::set_prefer_sd(bool prefer) {
  if (this->prefer_sd_ == prefer) return;
  this->prefer_sd_ = prefer;
  ESP_LOGI(TAG, "存储偏好切换为 %s，当前写入根目录 %s", prefer ? "SD 卡优先" : "内部存储",
           this->root().c_str());
}

bool Storage::on_sd() const { return this->prefer_sd_ && this->sd_available_; }

const std::string &Storage::root() const { return this->on_sd() ? this->sd_root_ : this->internal_root_; }

std::string Storage::path_on(bool sd, const std::string &rel) const {
  const std::string &base = sd ? this->sd_root_ : this->internal_root_;
  if (rel.empty()) return base;
  return base + "/" + rel;
}

std::string Storage::path(const std::string &rel) const { return this->path_on(this->on_sd(), rel); }

bool Storage::ensure_dir(const std::string &rel) {
  return ensure_dir_abs(rel.empty() ? this->root() : this->path(rel));
}

bool Storage::ensure_dir_abs(const std::string &abs) { return mkdir_p(abs); }

bool Storage::exists(const std::string &abs) {
  struct stat st;
  return stat(abs.c_str(), &st) == 0;
}

bool Storage::write_atomic(const std::string &rel, const char *data, size_t len) {
  const std::string dir_rel = dir_of(rel);
  if (!dir_rel.empty()) this->ensure_dir(dir_rel);

  const std::string abs = this->path(rel);
  const std::string tmp = abs + ".tmp";

  FILE *f = fopen(tmp.c_str(), "wb");
  if (f == nullptr) {
    ESP_LOGW(TAG, "打开 %s 失败（%s）", tmp.c_str(), strerror(errno));
    return false;
  }
  const size_t written = (len == 0) ? 0 : fwrite(data, 1, len, f);
  fflush(f);
  fclose(f);
  if (written != len) {
    ESP_LOGW(TAG, "写入 %s 只完成 %u/%u", tmp.c_str(), (unsigned) written, (unsigned) len);
    remove(tmp.c_str());
    return false;
  }
  return this->replace_abs(tmp, abs);
}

// 把 tmp 换到 dest。FATFS（SD 卡）的 rename **不会覆盖**已存在的目标，会返回
// EEXIST/FILE EXISTS —— 所以这里要比 POSIX 多做两步：先删目标再 rename，
// 再不行就直接把内容写进目标文件兜底。littlefs 上第一次 rename 就成功。
bool Storage::replace_abs(const std::string &tmp, const std::string &dest) {
  if (::rename(tmp.c_str(), dest.c_str()) == 0) return true;

  const int first_err = errno;
  // 目标已存在：删掉再换
  if (::remove(dest.c_str()) == 0) {
    if (::rename(tmp.c_str(), dest.c_str()) == 0) return true;
  }

  // 最后兜底：直接把 tmp 的内容覆盖进目标（非原子，但不会丢数据）
  FILE *in = fopen(tmp.c_str(), "rb");
  if (in == nullptr) {
    ESP_LOGW(TAG, "替换 %s 失败（%s）", dest.c_str(), strerror(first_err));
    return false;
  }
  FILE *out = fopen(dest.c_str(), "wb");
  if (out == nullptr) {
    fclose(in);
    ESP_LOGW(TAG, "替换 %s 失败：无法打开目标（%s）", dest.c_str(), strerror(errno));
    return false;
  }
  char buf[512];
  size_t n = 0;
  bool ok = true;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      ok = false;
      break;
    }
  }
  fclose(in);
  fflush(out);
  fclose(out);
  if (ok) {
    ::remove(tmp.c_str());
    return true;
  }
  ::remove(dest.c_str());
  ::remove(tmp.c_str());
  ESP_LOGW(TAG, "替换 %s 失败（%s）", dest.c_str(), strerror(errno));
  return false;
}

bool Storage::read_all(const std::string &rel, std::string *out) const {
  if (out == nullptr) return false;
  out->clear();
  const std::string abs = this->path(rel);
  FILE *f = fopen(abs.c_str(), "rb");
  if (f == nullptr) return false;
  char buf[512];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    out->append(buf, n);
  }
  fclose(f);
  return true;
}

bool Storage::append_line(const std::string &rel, const char *data, size_t len) {
  const std::string dir_rel = dir_of(rel);
  if (!dir_rel.empty()) this->ensure_dir(dir_rel);

  const std::string abs = this->path(rel);
  FILE *f = fopen(abs.c_str(), "ab");
  if (f == nullptr) {
    ESP_LOGW(TAG, "追加打开 %s 失败（%s）", abs.c_str(), strerror(errno));
    return false;
  }
  size_t written = 0;
  if (len > 0) written = fwrite(data, 1, len, f);
  fclose(f);
  return written == len;
}

bool Storage::remove(const std::string &rel) { return this->remove_abs(this->path(rel)); }

bool Storage::remove_abs(const std::string &abs) { return ::remove(abs.c_str()) == 0; }

bool Storage::rename_abs(const std::string &from, const std::string &to) {
  return ::rename(from.c_str(), to.c_str()) == 0;
}

std::vector<std::string> Storage::list_abs(const std::string &abs, const std::string &prefix,
                                           const std::string &suffix) const {
  std::vector<std::string> out;
  DIR *dir = opendir(abs.c_str());
  if (dir == nullptr) return out;
  struct dirent *ent = nullptr;
  while ((ent = readdir(dir)) != nullptr) {
    const char *name = ent->d_name;
    if (name == nullptr) continue;
    const std::string filename = name;
    if (filename == "." || filename == "..") continue;
    if (!starts_with(filename, prefix) || !ends_with(filename, suffix)) continue;
    out.push_back(filename);
  }
  closedir(dir);
  return out;
}

std::vector<std::string> Storage::list(const std::string &rel, const std::string &prefix,
                                       const std::string &suffix) const {
  return this->list_abs(rel.empty() ? this->root() : this->path(rel), prefix, suffix);
}

bool Storage::copy_abs(const std::string &from_abs, const std::string &to_abs) {
  if (exists(to_abs)) return true;
  FILE *in = fopen(from_abs.c_str(), "rb");
  if (in == nullptr) return false;
  const std::string dir = dir_of(to_abs);
  if (!dir.empty()) mkdir_p(dir);
  FILE *out = fopen(to_abs.c_str(), "wb");
  if (out == nullptr) {
    fclose(in);
    return false;
  }
  char buf[512];
  size_t n = 0;
  bool ok = true;
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      ok = false;
      break;
    }
  }
  fclose(in);
  fclose(out);
  if (!ok) remove(to_abs.c_str());
  return ok;
}

bool Storage::copy_from_other_root(const std::string &rel) {
  const bool sd = this->on_sd();
  const std::string from = this->path_on(!sd, rel);
  const std::string to = this->path_on(sd, rel);
  return this->copy_abs(from, to);
}

Storage &storage() {
  static Storage instance;
  return instance;
}

}  // namespace lemonade
