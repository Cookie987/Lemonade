#pragma once

// 聊天消息 ring：每份会话/频道一圈"最近的消息" + 一份追加式 JSONL 文件。
//
// 名字：以前叫 log_store / JsonlLog，但它不是调试日志，就是一圈消息，所以改成
// messages / MessageRing。
//
// 内存口径（这份实现的核心约束）：
//   * 正文变长（PSRAM 上的 string）：正文多长就占多少，短消息不为长消息的上限买单；
//   * 每份 ring 有字节预算 max_bytes：所有记录（结构体本身 + 正文）之和超了就从最旧的丢，
//     条数上限 max_records（默认 200）也还在，两个上限谁先到算谁，但至少留 1 条；
//   * 因此不再"开机按上限一次性预留几十 KB"（以前 200 × 253 字节 = 50KB），
//     没人聊天时几乎不占 PSRAM。
//
// 落盘是追加写：只有新消息才写一行；文件行数超过上限 + 32（或内存里丢了还没落盘的
// 旧记录）才整份压缩重写一次。
//
// 线程约定：append/clear/size/at 内部加锁，可以在任意任务里调用（MQTT 回调就是这么用的）；
// load/flush/set_rel/configure 会碰文件系统，只应由主线程调用。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <esp_heap_caps.h>

#include "esphome/core/hal.h"

namespace lemonade {

// —— 单条记录 ——
static constexpr size_t CHAT_TIME_LEN = 20;  // "YYYY-MM-DD HH:MM:SS"
static constexpr size_t CHAT_FROM_LEN = 33;  // 32 字节用户名

// 正文上限（字节，UTF-8，截断时不会切开多字节字符）。
// 频道保持旧行为（199 字节）；私聊放宽到 3KB。
static constexpr size_t CHAT_CHANNEL_CONTENT_MAX = 199;
static constexpr size_t CHAT_PRIVATE_CONTENT_MAX = 3072;

// 每份 ring 的内存预算（记录结构体 + 正文，不含磁盘文件）。
// 频道：200 条满 199 字节也只要约 57KB，64KB 留了余量。
// 私聊：192KB 在全是 3KB 长消息时约 60 条，全是短消息时 200 条照样全留。
static constexpr size_t CHAT_CHANNEL_BUDGET = 64 * 1024;
static constexpr size_t CHAT_PRIVATE_BUDGET = 192 * 1024;

// PSRAM 上的 vector/string，聊天记录不占内部 heap。
template<typename T> struct PsramAllocator {
  using value_type = T;
  PsramAllocator() = default;
  template<typename U> PsramAllocator(const PsramAllocator<U> &) {}
  T *allocate(std::size_t n) {
    if (n == 0) n = 1;
    void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
    if (p == nullptr) {
      // PSRAM 拿不到时退回内部堆，宁可占一点内部 RAM 也别丢消息
      p = malloc(n * sizeof(T));
    }
    return static_cast<T *>(p);
  }
  void deallocate(T *p, std::size_t n) {
    (void) n;
    heap_caps_free(p);
  }
  template<typename U> bool operator==(const PsramAllocator<U> &) const { return true; }
  template<typename U> bool operator!=(const PsramAllocator<U> &) const { return false; }
};

// 内部临时文本（一行 JSON、一条正文的拷贝）也走 PSRAM：3KB 的行缓冲不该去挤内部堆
using MessageText = std::basic_string<char, std::char_traits<char>, PsramAllocator<char>>;

// std::basic_string 不能跨分配器隐式转换（libstdc++ 没有 std::string ← MessageText 的构造），
// YAML 侧要把正文拿成 std::string 就用这个。
inline std::string to_std_string(const MessageText &text) {
  return std::string(text.data(), text.size());
}

// 一条聊天消息。time/from 定长，正文变长（见文件头的内存口径）。
struct ChatRecord {
  char time[CHAT_TIME_LEN];
  char from[CHAT_FROM_LEN];
  MessageText content;

  // max_content = 0 表示不截断；超出上限时按 UTF-8 边界截断
  void set(const std::string &t, const std::string &f, const std::string &c, size_t max_content);
  // 这条记录在内存里占多少（含结构体本身），用于字节预算
  size_t cost() const;
};

// 联系人列表用的预览文本：只留前 max_bytes 字节（UTF-8 安全）。
// 3KB 的正文原样塞进 contacts.json 的话，100 个联系人就是几百 KB，没必要。
std::string text_preview(const std::string &text, size_t max_bytes = 160);

class MessageRing {
 public:
  // max_bytes：内存预算；max_content：单条正文上限。
  // rel 是相对存储根的路径，例如 "chat/priv/1A2B3C4D.jsonl"。
  void configure(const std::string &rel, size_t max_records, size_t max_bytes, size_t max_content);
  const std::string &rel() const { return this->rel_; }
  size_t max_records() const { return this->max_records_; }
  size_t max_content() const { return this->max_content_; }

  // 切换日志文件（私聊切联系人）。相同路径时不做任何事。
  bool bind(const std::string &rel);

  // 只换路径、保留内存内容（切换存储介质时用）。
  void set_rel(const std::string &rel);
  // 标记磁盘状态失效：下次 flush 会把整个 ring 重新写一遍（换介质后写快照）。
  void invalidate();
  // 反过来：把内存里已有的记录直接当成"已经落过盘"。切到不全量迁移的介质时用，
  // 这样历史留在原处，只有后续新消息会写到新根。
  void mark_flushed();
  // 释放 ring 占用的内存（关掉会话时用，数据已经落盘了）。
  void release();

  // 从磁盘载入，按条数和字节预算只保留最近的若干条。
  bool load();

  bool append(const ChatRecord &rec);
  void clear();  // 清空内存并删除文件

  size_t size() const;
  bool empty() const { return this->size() == 0; }
  // 当前占用的内存估算（调试日志用）
  size_t bytes() const;
  // 是否已经绑定到某个文件（绑定前 append 只进内存，任何 load 都会把它清掉）
  bool bound() const;
  // 把第 index 条（0 = 最旧）拷到 out。越界返回 false。
  // 不能返回内部指针：MQTT 任务随时可能 append/淘汰，vector 一挪指针就悬空。
  bool get(size_t index, ChatRecord *out) const;

  bool dirty() const { return this->needs_compact_ || this->disk_count_ < this->size(); }
  // 去抖落盘：距上次写入超过 delay_ms，或有压缩待办时执行。
  bool flush_if_due(uint32_t delay_ms);
  bool flush();

  // 把一条记录格式化成一行 JSON（供"不进 ring 直接追加"的路径复用）。
  static bool format_line(const ChatRecord &rec, MessageText *out);

 private:
  // 超条数/超预算时从最旧的丢（内部调用者持锁）
  void evict_locked_();
  bool rewrite_all_locked_();
  bool append_pending_locked_();

  mutable std::mutex mutex_;
  std::string rel_;
  size_t max_records_{200};
  size_t max_bytes_{CHAT_CHANNEL_BUDGET};
  size_t max_content_{CHAT_CHANNEL_CONTENT_MAX};
  std::vector<ChatRecord, PsramAllocator<ChatRecord>> records_;
  size_t bytes_{0};       // records_ 里所有记录的 cost() 之和
  size_t disk_count_{0};  // records_ 前多少条已经在文件里
  size_t file_lines_{0};  // 文件里大致有多少行
  bool needs_compact_{false};
  bool bound_{false};
  uint32_t fail_count_{0};
  std::atomic<uint32_t> last_write_ms_{0};
};

}  // namespace lemonade
