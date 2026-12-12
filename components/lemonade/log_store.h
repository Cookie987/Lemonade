#pragma once

// 追加式消息日志（JSONL）。
//
// 旧实现：每次来一条消息，把整份 200 条的 JSON 读出来 → 全量解析 → 末尾加一条 →
// 整份序列化 → trunc 覆盖写。一条消息 = 一次十几 KB 的 flash 写 + 上千次分配。
//
// 现在：内存里一个 ring（PSRAM 上定长记录），追加是 O(1)；落盘只追加新行，
// 超过上限才压缩重写一次（约 40 条消息摊到一次）。读盘只在开机/打开会话时发生。
//
// 线程约定：append/clear 可以在任意任务里调用（内部加锁）；flush/load 只应由主线程
// 调用（会碰文件系统）。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <esp_heap_caps.h>

#include "esphome/core/hal.h"

namespace lemonade {

// 一条聊天消息。定长，避免 PSRAM 碎片。
static constexpr size_t CHAT_TIME_LEN = 20;     // "YYYY-MM-DD HH:MM:SS"
static constexpr size_t CHAT_FROM_LEN = 33;     // 32 字节用户名
static constexpr size_t CHAT_CONTENT_LEN = 200; // UTF-8，约 60 个汉字

struct ChatRecord {
  char time[CHAT_TIME_LEN];
  char from[CHAT_FROM_LEN];
  char content[CHAT_CONTENT_LEN];

  void set(const std::string &t, const std::string &f, const std::string &c);
};

// PSRAM 上的 vector，聊天记录不占内部 heap。
template<typename T> struct PsramAllocator {
  using value_type = T;
  PsramAllocator() = default;
  template<typename U> PsramAllocator(const PsramAllocator<U> &) {}
  T *allocate(std::size_t n) {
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

class JsonlLog {
 public:
  // rel 是相对存储根的路径，例如 "chat/pub.jsonl"。
  void configure(const std::string &rel, size_t max_records);
  const std::string &rel() const { return this->rel_; }
  size_t max_records() const { return this->max_records_; }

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

  // 从磁盘载入，只保留最后 max_records 条。
  bool load();

  bool append(const ChatRecord &rec);
  void clear();  // 清空内存并删除文件

  size_t size() const;
  bool empty() const { return this->size() == 0; }
  // 是否已经绑定到某个文件（绑定前 append 只进内存，任何 load 都会把它清掉）
  bool bound() const;
  // 返回第 index 条（0 = 最旧）。越界返回 nullptr。
  const ChatRecord *at(size_t index) const;

  bool dirty() const { return this->needs_compact_ || this->disk_count_ < this->size(); }
  // 去抖落盘：距上次写入超过 delay_ms，或有压缩待办时执行。
  bool flush_if_due(uint32_t delay_ms);
  bool flush();

  // 把一条记录格式化成一行 JSON（供"不进 ring 直接追加"的路径复用）。
  static bool format_line(const ChatRecord &rec, std::string *out);

 private:
  bool rewrite_all_locked_();
  bool append_pending_locked_();

  mutable std::mutex mutex_;
  std::string rel_;
  size_t max_records_{200};
  std::vector<ChatRecord, PsramAllocator<ChatRecord>> records_;
  size_t disk_count_{0};     // records_ 前多少条已经在文件里
  size_t file_lines_{0};     // 文件里大致有多少行
  bool needs_compact_{false};
  bool bound_{false};
  uint32_t fail_count_{0};
  std::atomic<uint32_t> last_write_ms_{0};
};

}  // namespace lemonade
