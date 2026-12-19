#include "messages.h"

#include "psram_json.h"
#include "storage.h"

#include "esphome/core/log.h"

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>

namespace lemonade {
namespace {

static const char *const TAG = "lemonade.messages";

// 定长字段的截断（时间/用户名）：按字节切，不切多字节字符
void copy_truncated(char *dst, size_t dst_size, const std::string &src) {
  if (dst_size == 0) return;
  size_t n = src.size();
  if (n >= dst_size) {
    n = dst_size - 1;
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

// 变长正文最多留多少个字节（按 UTF-8 边界往回退）
size_t utf8_cut(const std::string &src, size_t max_bytes) {
  if (max_bytes == 0 || src.size() <= max_bytes) return src.size();
  size_t n = max_bytes;
  while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) n--;
  return n;
}

void append_escaped(MessageText *out, const char *s) {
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

void ChatRecord::set(const std::string &t, const std::string &f, const std::string &c, size_t max_content) {
  copy_truncated(this->time, sizeof(this->time), t);
  copy_truncated(this->from, sizeof(this->from), f);
  this->content.assign(c.data(), utf8_cut(c, max_content));
}

size_t ChatRecord::cost() const { return sizeof(ChatRecord) + this->content.size(); }

std::string text_preview(const std::string &text, size_t max_bytes) {
  const size_t n = utf8_cut(text, max_bytes);
  if (n == text.size()) return text;
  return text.substr(0, n);
}

void MessageRing::configure(const std::string &rel, size_t max_records, size_t max_bytes, size_t max_content) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->rel_ = rel;
  if (max_records > 0) this->max_records_ = max_records;
  this->max_bytes_ = max_bytes > 0 ? max_bytes : CHAT_CHANNEL_BUDGET;
  this->max_content_ = max_content > 0 ? max_content : CHAT_CHANNEL_CONTENT_MAX;

  // 这里不再按 PSRAM 剩余量收上限、也不再预留：正文变长，内存跟着实际内容走，
  // 真正的硬上限是 max_bytes_。

  this->records_.clear();
  this->bytes_ = 0;
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = false;
}

bool MessageRing::bind(const std::string &rel) {
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    if (this->bound_ && this->rel_ == rel) return true;
    this->rel_ = rel;
  }
  return this->load();
}

void MessageRing::set_rel(const std::string &rel) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->rel_ = rel;
  this->bound_ = true;
}

void MessageRing::invalidate() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = true;
  this->last_write_ms_.store(0);
}

void MessageRing::mark_flushed() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  // 内存里的记录算"历史"，不再重写到新介质；新根的文件从 0 行开始记
  this->disk_count_ = this->records_.size();
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->last_write_ms_.store(esphome::millis());
}

void MessageRing::release() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  std::vector<ChatRecord, PsramAllocator<ChatRecord>>().swap(this->records_);
  this->bytes_ = 0;
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = false;
  this->fail_count_ = 0;
}

bool MessageRing::load() {
  const std::string abs = storage().path(this->rel_);
  FILE *f = fopen(abs.c_str(), "rb");
  const bool opened = f != nullptr;

  std::lock_guard<std::mutex> lock(this->mutex_);
  this->records_.clear();
  this->bytes_ = 0;
  this->disk_count_ = 0;
  this->file_lines_ = 0;
  this->needs_compact_ = false;
  this->bound_ = true;
  if (!opened) return false;

  if (this->records_.capacity() < this->max_records_) this->records_.reserve(this->max_records_);

  // 只读文件尾部：未整理过的文件可能很大，没必要整份读进内存。
  // 内存里最多也就存 max_bytes_ 的正文，文件一行 = 正文 + 几十字节 JSON 外壳，
  // 所以尾部 max_bytes_ + 32KB 一定盖得住"能进 RAM 的那部分"。
  const long kTailBytes = static_cast<long>(this->max_bytes_ + 32 * 1024);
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

  // 按行流式读。行缓冲放 PSRAM：正文 3KB，最坏转义（控制字符 ×6）也不到 20KB。
  MessageText line;
  line.reserve(this->max_content_ + 128);
  const size_t line_cap = this->max_content_ * 6 + 256;
  bool overflow = false;
  int ch = 0;
  auto flush_line = [&]() {
    if (!line.empty() && !overflow) {
      JsonDocument doc(&psram_json_allocator());
      const DeserializationError err = deserializeJson(doc, line.data(), line.size());
      if (!err) {
        ChatRecord rec{};
        rec.set(doc["t"] | "", doc["f"] | "", doc["c"] | "", this->max_content_);
        if (!rec.content.empty() || rec.from[0] != '\0') {
          this->file_lines_++;
          this->bytes_ += rec.cost();
          this->records_.push_back(std::move(rec));
        }
      }
    }
    line.clear();
    overflow = false;
  };
  while ((ch = fgetc(f)) != EOF) {
    if (ch == '\n') {
      flush_line();
    } else if (line.size() < line_cap) {
      line.push_back((char) ch);
    } else {
      overflow = true;
    }
  }
  flush_line();
  fclose(f);
  if (skipped_head) this->needs_compact_ = true;

  // 文件里可能超过上限（旧版本、异常退出、刚下调过预算），按条数和字节预算修剪
  const size_t before = this->records_.size();
  this->evict_locked_();
  if (this->records_.size() != before) this->needs_compact_ = true;

  this->disk_count_ = this->records_.size();
  ESP_LOGD(TAG, "%s 载入 %u 条消息（%u 字节）", this->rel_.c_str(), (unsigned) this->records_.size(),
           (unsigned) this->bytes_);
  return true;
}

void MessageRing::evict_locked_() {
  // 至少留一条：单条正文比整份预算还大时也得把它留住，否则消息直接消失
  while (this->records_.size() > 1 &&
         (this->records_.size() > this->max_records_ || this->bytes_ > this->max_bytes_)) {
    this->bytes_ -= this->records_.front().cost();
    this->records_.erase(this->records_.begin());
    if (this->disk_count_ > 0) {
      this->disk_count_--;
    } else {
      // 丢掉的那条还没落盘，只能整份重写
      this->needs_compact_ = true;
    }
  }
}

bool MessageRing::append(const ChatRecord &rec) {
  std::lock_guard<std::mutex> lock(this->mutex_);
  // 预留的是结构体数组（每条约 88 字节），不是正文，200 条也才 17KB
  if (this->records_.capacity() < this->max_records_) {
    this->records_.reserve(this->max_records_);
  }
  this->records_.push_back(rec);
  this->bytes_ += this->records_.back().cost();
  this->evict_locked_();
  return true;
}

void MessageRing::clear() {
  std::string abs;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->records_.clear();
    this->bytes_ = 0;
    this->disk_count_ = 0;
    this->file_lines_ = 0;
    this->needs_compact_ = false;
    abs = storage().path(this->rel_);
  }
  if (!abs.empty()) storage().remove_abs(abs);
}

size_t MessageRing::size() const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->records_.size();
}

size_t MessageRing::bytes() const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->bytes_;
}

bool MessageRing::bound() const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->bound_;
}

bool MessageRing::get(size_t index, ChatRecord *out) const {
  if (out == nullptr) return false;
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (index >= this->records_.size()) return false;
  *out = this->records_[index];
  return true;
}

bool MessageRing::format_line(const ChatRecord &rec, MessageText *out) {
  out->clear();
  out->reserve(rec.content.size() + 96);
  out->append("{\"t\":\"");
  append_escaped(out, rec.time);
  out->append("\",\"f\":\"");
  append_escaped(out, rec.from);
  out->append("\",\"c\":\"");
  append_escaped(out, rec.content.c_str());
  out->append("\"}\n");
  return true;
}

bool MessageRing::append_pending_locked_() {
  if (this->disk_count_ >= this->records_.size()) return true;

  const std::string abs = storage().path(this->rel_);
  FILE *f = fopen(abs.c_str(), "ab");
  if (f == nullptr) return false;

  // 一行一行写：避免突发消息时在主循环里临时分配几十 KB
  MessageText line;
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

bool MessageRing::rewrite_all_locked_() {
  const std::string abs = storage().path(this->rel_);
  const std::string tmp = abs + ".tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  if (f == nullptr) {
    ESP_LOGW(TAG, "压缩 %s 失败：无法创建临时文件", abs.c_str());
    return false;
  }
  MessageText line;
  for (size_t i = 0; i < this->records_.size(); i++) {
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

bool MessageRing::flush() {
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

bool MessageRing::flush_if_due(uint32_t delay_ms) {
  if (!this->dirty()) return false;
  if (esphome::millis() - this->last_write_ms_.load() < delay_ms) return false;
  return this->flush();
}

}  // namespace lemonade
