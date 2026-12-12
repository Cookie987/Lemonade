#include "log_store.h"

#include "psram_json.h"
#include "storage.h"

#include "esphome/core/log.h"

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>

namespace lemonade {
namespace {

static const char *const TAG = "lemonade.log";

void copy_truncated(char *dst, size_t dst_size, const std::string &src) {
  if (dst_size == 0) return;
  size_t n = src.size();
  if (n >= dst_size) {
    // 不要把一个 UTF-8 多字节字符切成两半
    n = dst_size - 1;
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

void append_escaped(std::string *out, const char *s) {
  for (const char *p = s; *p != '\0'; p++) {
    const unsigned char c = static_cast<unsigned char>(*p);
    switch (c) {
      case '"':
        out->append("\\\"");
        break;
      case '\\':
        out->append("\\\\");
        break;
      case '\n':
        out->append("\\n");
        break;
      case '\r':
        out->append("\\r");
        break;
      case '\t':
        out->append("\\t");
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out->append(buf);
        } else {
          out->push_back(static_cast<char>(c));
        }
        break;
    }
  }
}

}  // namespace


void ChatRecord::set(const std::string &t, const std::string &f, const std::string &c) {
  copy_truncated(this->time, sizeof(this->time), t);
  copy_truncated(this->from, sizeof(this->from), f);
  copy_truncated(this->content, sizeof(this->content), c);
}

void JsonlLog::configure(const std::string &rel, size_t max_records) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->rel_ = rel;
  if (max_records > 0) this->max_records_ = max_records;

  // 只按剩余 PSRAM 收一下上限，**不在这里 reserve**：聊天没人用时不该白占 50KB。
  // 真正的预留发生在第一次有消息进来（append）或第一次读盘（load）时。
  const size_t per_record = sizeof(ChatRecord);
  const size_t avail = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  while (this->max_records_ > 32 && this->max_records_ * per_record > avail / 3) {
    this->max_records_ = this->max_records_ * 3 / 4;
  }

  this->records_.clear();
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = false;
}

bool JsonlLog::bind(const std::string &rel) {
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    if (this->bound_ && this->rel_ == rel) return true;
    this->rel_ = rel;
  }
  return this->load();
}

void JsonlLog::set_rel(const std::string &rel) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->rel_ = rel;
  this->bound_ = true;
}

void JsonlLog::invalidate() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = true;
  this->last_write_ms_.store(0);
}

void JsonlLog::mark_flushed() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  // 内存里的记录算"历史"，不再重写到新介质；新根的文件从 0 行开始记
  this->disk_count_ = this->records_.size();
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->last_write_ms_.store(esphome::millis());
}

void JsonlLog::release() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  std::vector<ChatRecord, PsramAllocator<ChatRecord>>().swap(this->records_);
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = false;
  this->fail_count_ = 0;
}

bool JsonlLog::load() {
  const std::string abs = storage().path(this->rel_);
  FILE *f = fopen(abs.c_str(), "rb");
  const bool opened = f != nullptr;

  std::lock_guard<std::mutex> lock(this->mutex_);
  this->records_.clear();
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = true;
  if (!opened) return false;

  if (this->records_.capacity() < this->max_records_) this->records_.reserve(this->max_records_);

  // 只读文件尾部：未整理过的文件可能很大，没必要整份读进内存
  constexpr long kTailBytes = 96 * 1024;
  bool skipped_head = false;
  if (fseek(f, 0, SEEK_END) == 0) {
    const long size = ftell(f);
    if (size > kTailBytes) {
      fseek(f, size - kTailBytes, SEEK_SET);
      // 丢掉半行
      int ch = 0;
      while ((ch = fgetc(f)) != EOF && ch != '\n') {
      }
      skipped_head = true;
    } else {
      fseek(f, 0, SEEK_SET);
    }
  }

  // 按行流式读，行缓冲固定 512 字节（超出部分丢弃并跳过该行）
  char line[512];
  size_t len = 0;
  bool overflow = false;
  int ch = 0;
  auto flush_line = [&]() {
    if (len > 0 && !overflow) {
      JsonDocument doc(&psram_json_allocator());
      const DeserializationError err = deserializeJson(doc, line, len);
      if (!err) {
        ChatRecord rec{};
        rec.set(doc["t"] | "", doc["f"] | "", doc["c"] | "");
        if (rec.content[0] != '\0' || rec.from[0] != '\0') {
          this->file_lines_++;
          this->records_.push_back(rec);
        }
      }
    }
    len = 0;
    overflow = false;
  };
  while ((ch = fgetc(f)) != EOF) {
    if (ch == '\n') {
      flush_line();
    } else if (len < sizeof(line)) {
      line[len++] = (char) ch;
    } else {
      overflow = true;
    }
  }
  flush_line();
  fclose(f);
  if (skipped_head) this->needs_compact_ = true;

  // 文件里可能超过上限（旧版本、异常退出），只留最后 max_records 条
  if (this->records_.size() > this->max_records_) {
    const size_t drop = this->records_.size() - this->max_records_;
    this->records_.erase(this->records_.begin(), this->records_.begin() + drop);
    this->needs_compact_ = true;
  }
  this->disk_count_ = this->records_.size();
  ESP_LOGD(TAG, "%s 载入 %u 条消息", this->rel_.c_str(), (unsigned) this->records_.size());
  return true;
}

bool JsonlLog::append(const ChatRecord &rec) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  // 懒预留：第一次真有消息才按上限一次性申请，避免 vector 翻倍扩容多占一半，
  // 也避免聊天没人用时白占 50KB PSRAM
  if (this->records_.capacity() < this->max_records_) {
    this->records_.reserve(this->max_records_);
  }
  if (!this->bound_) {
    // 还没 bind（例如组件 setup 之前就收到消息），先记在内存里
    this->records_.push_back(rec);
    return true;
  }
  this->records_.push_back(rec);
  if (this->records_.size() > this->max_records_) {
    this->records_.erase(this->records_.begin());
    if (this->disk_count_ > 0) {
      this->disk_count_--;
    } else {
      // 丢掉的那条还没落盘，只能整份重写
      this->needs_compact_ = true;
    }
  }
  return true;
}

void JsonlLog::clear() {
  std::string abs;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->records_.clear();
    this->disk_count_ = 0;
    this->file_lines_ = 0;
    this->needs_compact_ = false;
    abs = storage().path(this->rel_);
  }
  if (!abs.empty()) storage().remove_abs(abs);
}

size_t JsonlLog::size() const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->records_.size();
}

bool JsonlLog::bound() const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->bound_;
}

const ChatRecord *JsonlLog::at(size_t index) const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (index >= this->records_.size()) return nullptr;
  return &this->records_[index];
}

bool JsonlLog::format_line(const ChatRecord &rec, std::string *out) {
  out->clear();
  out->reserve(320);
  out->append("{\"t\":\"");
  append_escaped(out, rec.time);
  out->append("\",\"f\":\"");
  append_escaped(out, rec.from);
  out->append("\",\"c\":\"");
  append_escaped(out, rec.content);
  out->append("\"}\n");
  return true;
}

bool JsonlLog::append_pending_locked_() {
  if (this->disk_count_ >= this->records_.size()) return true;

  const std::string abs = storage().path(this->rel_);
  FILE *f = fopen(abs.c_str(), "ab");
  if (f == nullptr) return false;

  // 一行一行写：避免突发消息时在主循环里临时分配几十 KB
  std::string line;
  line.reserve(320);
  size_t written_lines = 0;
  bool ok = true;
  for (size_t i = this->disk_count_; i < this->records_.size(); i++) {
    format_line(this->records_[i], &line);
    if (fwrite(line.data(), 1, line.size(), f) != line.size()) {
      ok = false;
      break;
    }
    written_lines++;
  }
  fflush(f);
  fclose(f);
  if (written_lines > 0) {
    this->file_lines_ += written_lines;
    this->disk_count_ += written_lines;
  }
  return ok;
}

bool JsonlLog::rewrite_all_locked_() {
  const std::string abs = storage().path(this->rel_);
  const std::string tmp = abs + ".tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  if (f == nullptr) {
    ESP_LOGW(TAG, "压缩 %s 失败：无法创建临时文件", abs.c_str());
    return false;
  }
  for (size_t i = 0; i < this->records_.size(); i++) {
    std::string line;
    format_line(this->records_[i], &line);
    if (fwrite(line.data(), 1, line.size(), f) != line.size()) {
      fclose(f);
      ::remove(tmp.c_str());
      return false;
    }
  }
  fflush(f);
  fclose(f);
  if (!storage().replace_abs(tmp, abs)) {
    ::remove(tmp.c_str());
    return false;
  }
  this->disk_count_ = this->records_.size();
  this->file_lines_ = this->records_.size();
  this->needs_compact_ = false;
  ESP_LOGD(TAG, "%s 压缩为 %u 条", this->rel_.c_str(), (unsigned) this->records_.size());
  return true;
}

bool JsonlLog::flush() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (this->records_.empty() && this->file_lines_ == 0) return true;

  // 文件行数明显超过上限时也顺手压缩一次
  const bool too_long = this->file_lines_ > this->max_records_ + 32;
  bool ok = true;
  if (this->needs_compact_ || too_long) {
    ok = this->rewrite_all_locked_();
  } else {
    ok = this->append_pending_locked_();
  }
  // 成功失败都推进时间戳：失败时按同样的间隔退避，绝不每轮主循环都重试一遍
  // （SD 卡一次写几十 KB 要几十毫秒，那样会把整个系统拖成"卡一卡"）
  this->last_write_ms_.store(esphome::millis());
  if (!ok) {
    this->fail_count_++;
    ESP_LOGW(TAG, "%s 落盘失败（连续 %u 次），数据仍在 RAM 里", this->rel_.c_str(),
             (unsigned) this->fail_count_);
  } else {
    this->fail_count_ = 0;
  }
  return ok;
}

bool JsonlLog::flush_if_due(uint32_t delay_ms) {
  if (!this->dirty()) return false;
  if (esphome::millis() - this->last_write_ms_.load() < delay_ms) return false;
  return this->flush();
}

}  // namespace lemonade
