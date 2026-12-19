#pragma once

// 聊天数据层：联系人模型 + 消息日志。
//
// 改造前，收到一条私聊消息会：读 5 次 contacts.json（每次都整份解析）、写 1 次、
// 把整份私聊历史 JSON 重写一次，再把联系人列表整块删掉重建。
//
// 现在：
//   * contacts 常驻内存，改动只打脏标记，1.5 秒去抖后落盘一次；
//   * 消息走 MessageRing（追加写 + PSRAM ring），收消息只有 O(1) 内存操作；
//   * 落盘在 tick() 里做，由主循环驱动，不阻塞收消息的路径。
//
// 线程约定：append_* / 联系人读写可在任意任务里调用（内部加锁）；setup/open/clear
// 只应由主线程调用。

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "messages.h"
#include "storage.h"

namespace lemonade {

struct Contact {
  std::string name;
  bool favorite{false};
  uint8_t unread{0};
  std::string last_message;
  std::string last_time;
  std::string last_from;
  // 最近一次被触碰的 millis()，只用于联系人表满时淘汰最久没动静的那个（不落盘）。
  uint32_t last_active{0};
};

class ChatStore {
 public:
  static constexpr size_t kMaxMessages = 200;
  // 落盘去抖：连续收消息时合并写入
  static constexpr uint32_t kFlushDelayMs = 1500;
  // 联系人（含 last_message/unread）不是关键数据，写得更稀一些，少折腾 SD 卡
  static constexpr uint32_t kContactsFlushDelayMs = 5000;

  // 建目录、迁移旧数据、载入联系人与频道日志。可重复调用。
  void setup();
  bool ready() const { return this->ready_; }

  // 主循环调用：去抖落盘。
  void tick();

  // 立刻把待落盘的东西写干净（切换存储介质 / 拔卡 / 进读卡器之前调用）。
  void flush_now();

  // 切换存储介质后重新绑定日志文件。
  // migrate=true：把 RAM 快照与另一介质的文件搬过来（切到 SD 时用）。
  // migrate=false：不迁移，历史留在原介质，只有后续新消息写到新根（关掉 SD 开关时用）。
  void rebind_storage(bool migrate);

  // —— 消息 ——
  // 频道与私聊各一份 ring：频道正文上限 199 字节 / 预算 64KB，
  // 私聊正文上限 3KB / 预算 192KB（见 messages.h 顶部的内存口径）。
  void open_private(const std::string &contact);
  void close_private();
  const MessageRing &channel_messages() const { return this->channel_messages_; }
  const MessageRing &private_messages() const { return this->private_messages_; }
  const std::string &current_contact() const { return this->current_contact_; }

  void append_private(const std::string &contact, const std::string &from, const std::string &content,
                      const std::string &time);
  void append_public(const std::string &from, const std::string &content, const std::string &time);

  void clear_public();
  void clear_private();

  // —— 联系人 ——
  const std::vector<Contact> &contacts() const { return this->contacts_; }
  // 加锁拷贝一份：YAML 侧要遍历建 UI 时用这个，避免渲染途中被 MQTT 任务改动
  void snapshot_contacts(std::vector<Contact> *out) const;
  // 不要把内部元素的指针/引用交出去：MQTT 任务和 UI 任务并发，vector 一扩容，
  // 调用方手里的指针就悬空了（写进去就是堆破坏）。对外只给拷贝或在锁内修改的接口。
  bool has_contact(const std::string &name) const;
  bool get_contact(const std::string &name, Contact *out) const;
  // 在锁内修改联系人；create=true 时不存在就新建（超过上限会淘汰最久未活跃的）
  bool update_contact(const std::string &name, const std::function<void(Contact &)> &fn, bool create = false);
  // 不存在则创建（用于收到陌生人的消息）；不返回引用，避免调用方跨语句持有
  bool touch_contact(const std::string &name);
  bool remove_contact(const std::string &name);
  bool any_unread(bool only_favorite) const;

  // 联系人表上限：防止 MQTT 上出现大量不同 sender / 脏数据时无限增长。
  static constexpr size_t kMaxContacts = 100;
  // 名字上限（记录里 from 只有 33 字节，更长的名字没法落盘也不该建联系人）
  static constexpr size_t kMaxContactNameLen = 64;

  void mark_contacts_dirty();
  void load_contacts();
  void save_contacts();

  // 每个联系人对应的日志文件（相对存储根）
  static std::string private_rel(const std::string &contact);

 private:
  void migrate_legacy_();
  void import_legacy_history_(const std::string &abs_path, const std::string &rel_target);
  bool write_contacts_locked_();
  long find_index_locked_(const std::string &name) const;
  // 满员时淘汰 last_active 最小的那个（全为 0 时淘汰最老的）
  void make_room_locked_();

  mutable std::mutex mutex_;
  bool ready_{false};
  std::string current_contact_;
  std::vector<Contact> contacts_;
  MessageRing channel_messages_;  // 频道：正文 199 字节 / 预算 64KB
  MessageRing private_messages_;  // 私聊：正文 3KB / 预算 192KB
  bool contacts_dirty_{false};
  uint32_t contacts_dirty_at_{0};
};

ChatStore &chat();

}  // namespace lemonade
