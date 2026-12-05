#pragma once

// 聊天数据层：联系人模型 + 消息日志。
//
// 改造前，收到一条私聊消息会：读 5 次 contacts.json（每次都整份解析）、写 1 次、
// 把整份私聊历史 JSON 重写一次，再把联系人列表整块删掉重建。
//
// 现在：
//   * contacts 常驻内存，改动只打脏标记，1.5 秒去抖后落盘一次；
//   * 消息走 JsonlLog（追加写 + PSRAM ring），收消息只有 O(1) 内存操作；
//   * 落盘在 tick() 里做，由主循环驱动，不阻塞收消息的路径。
//
// 线程约定：append_* / 联系人读写可在任意任务里调用（内部加锁）；setup/open/clear
// 只应由主线程调用。

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "log_store.h"
#include "storage.h"

namespace lemonade {

struct Contact {
  std::string name;
  bool favorite{false};
  uint8_t unread{0};
  std::string last_message;
  std::string last_time;
  std::string last_from;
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

  // 切换存储介质后重新绑定日志文件。
  // migrate=true：把 RAM 快照与另一介质的文件搬过来（切到 SD 时用）。
  // migrate=false：不迁移，历史留在原介质，只有后续新消息写到新根（关掉 SD 开关时用）。
  void rebind_storage(bool migrate);

  // —— 消息 ——
  void open_private(const std::string &contact);
  void close_private();
  const JsonlLog &public_log() const { return this->public_log_; }
  const JsonlLog &private_log() const { return this->private_log_; }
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
  Contact *find_contact(const std::string &name);
  const Contact *find_contact(const std::string &name) const;
  // 不存在则创建（用于收到陌生人的消息）
  Contact &touch_contact(const std::string &name);
  bool remove_contact(const std::string &name);
  bool any_unread(bool only_favorite) const;

  void mark_contacts_dirty();
  void load_contacts();
  void save_contacts();

  // 每个联系人对应的日志文件（相对存储根）
  static std::string private_rel(const std::string &contact);

 private:
  void migrate_legacy_();
  void import_legacy_history_(const std::string &abs_path, const std::string &rel_target);
  bool write_contacts_locked_();

  mutable std::mutex mutex_;
  bool ready_{false};
  std::string current_contact_;
  std::vector<Contact> contacts_;
  JsonlLog public_log_;
  JsonlLog private_log_;
  bool contacts_dirty_{false};
  uint32_t contacts_dirty_at_{0};
};

ChatStore &chat();

}  // namespace lemonade
