#include "chat.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include "psram_json.h"

#include <ArduinoJson.h>

#include <cstdio>
#include <cstring>

namespace lemonade {
namespace {

static const char *const TAG = "lemonade.chat";

constexpr const char *kContactsRel = "chat/contacts.json";
constexpr const char *kPublicRel = "chat/pub.jsonl";
constexpr const char *kPrivDirRel = "chat/priv";
// 旧版本把所有聊天数据都写在内部存储的根上
constexpr const char *kLegacyRoot = "/data";

uint32_t fnv1a(const std::string &text) {
  uint32_t hash = 2166136261u;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 16777619u;
  }
  return hash;
}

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

bool write_abs(const std::string &abs, const std::string &data) {
  FILE *f = fopen(abs.c_str(), "wb");
  if (f == nullptr) return false;
  const bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
  fclose(f);
  return ok;
}

}  // namespace

ChatStore &chat() {
  static ChatStore instance;
  return instance;
}

std::string ChatStore::private_rel(const std::string &contact) {
  char buf[48];
  snprintf(buf, sizeof(buf), "chat/priv/%08X.jsonl", (unsigned) fnv1a(contact));
  return std::string(buf);
}

void ChatStore::setup() {
  if (this->ready_) {
    this->tick();
    return;
  }

  storage().ensure_dir(kPrivDirRel);

  // 1) 换了介质但旧数据还在另一边：先搬过来（只在目标不存在时复制）
  const bool on_sd = storage().on_sd();
  const std::string other_root = on_sd ? storage().internal_root() : storage().sd_root();
  if (storage().exists(other_root + "/chat")) {
    storage().copy_from_other_root(kContactsRel);
    storage().copy_from_other_root(kPublicRel);
    for (const auto &name : storage().list_abs(other_root + "/chat/priv", "", ".jsonl")) {
      storage().copy_from_other_root(std::string(kPrivDirRel) + "/" + name);
    }
  }

  // 2) 旧版本数据迁移（内部存储根上的散装 JSON）
  this->migrate_legacy_();

  // 3) 联系人 + 频道/私聊两份消息 ring（各自一套正文上限与内存预算，见 messages.h）
  this->load_contacts();
  this->channel_messages_.configure(kPublicRel, kMaxMessages, CHAT_CHANNEL_BUDGET, CHAT_CHANNEL_CONTENT_MAX);
  this->channel_messages_.load();
  this->private_messages_.configure("chat/priv/.none", kMaxMessages, CHAT_PRIVATE_BUDGET, CHAT_PRIVATE_CONTENT_MAX);

  this->ready_ = true;
  ESP_LOGI(TAG, "聊天存储就绪，根目录 %s，联系人 %u 个，频道消息 %u 条",
           storage().root().c_str(), (unsigned) this->contacts_.size(),
           (unsigned) this->channel_messages_.size());
}

void ChatStore::rebind_storage(bool migrate) {
  storage().ensure_dir(kPrivDirRel);

  if (migrate) {
    // 另一个根上可能还有没搬过来的会话（没打开过的联系人只有磁盘上一份）
    const bool on_sd = storage().on_sd();
    const std::string other_root = on_sd ? storage().internal_root() : storage().sd_root();
    if (storage().exists(other_root + "/chat")) {
      storage().copy_from_other_root(kContactsRel);
      for (const auto &name : storage().list_abs(other_root + "/chat/priv", "", ".jsonl")) {
        storage().copy_from_other_root(std::string(kPrivDirRel) + "/" + name);
      }
    }
    // 内存里的数据以 RAM 为准：换路径后整份重写一次，不重新读盘（否则会丢刚收到的消息）
    this->channel_messages_.set_rel(kPublicRel);
    this->channel_messages_.invalidate();
    {
      std::lock_guard<std::mutex> lock(this->mutex_);
      if (!this->current_contact_.empty()) {
        if (this->private_messages_.dirty()) {
          // 到这里还没落盘的记录属于"旧介质"。YAML 侧应该在切换前先 flush_now()，
          // 这里只是兜底提示：真走到这里，这几条会跟着 RAM 快照一起被当成长度基准。
          ESP_LOGW(TAG, "切换介质时仍有未落盘的记录");
        }
        this->private_messages_.set_rel(private_rel(this->current_contact_));
        this->private_messages_.invalidate();
      }
    }
    this->save_contacts();
  } else {
    // 不迁移：历史留在原介质上，只有后续新消息写到新根。
    // 关掉 SD 开关时用，避免为了"搬家"在主循环里整份重写几十 KB。
    std::string current;
    {
      std::lock_guard<std::mutex> lock(this->mutex_);
      current = this->current_contact_;
    }
    this->channel_messages_.set_rel(kPublicRel);
    this->channel_messages_.mark_flushed();
    if (!current.empty()) {
      std::lock_guard<std::mutex> lock(this->mutex_);
      this->private_messages_.set_rel(private_rel(current));
      this->private_messages_.mark_flushed();
    }
    this->mark_contacts_dirty();
  }
  ESP_LOGI(TAG, "聊天数据写入根目录 -> %s（%s）", storage().root().c_str(),
           migrate ? "已迁移" : "未迁移，历史留在原介质");
}

void ChatStore::migrate_legacy_() {
  const std::string legacy_contacts = std::string(kLegacyRoot) + "/contacts.json";
  if (storage().exists(legacy_contacts) && !storage().exists(storage().path(kContactsRel))) {
    if (storage().copy_abs(legacy_contacts, storage().path(kContactsRel))) {
      storage().rename_abs(legacy_contacts, legacy_contacts + ".bak");
      ESP_LOGI(TAG, "已迁移旧联系人数据");
    }
  }

  const std::string legacy_public = std::string(kLegacyRoot) + "/chat_public.json";
  if (storage().exists(legacy_public) && !storage().exists(storage().path(kPublicRel))) {
    this->import_legacy_history_(legacy_public, kPublicRel);
    storage().rename_abs(legacy_public, legacy_public + ".bak");
    ESP_LOGI(TAG, "已迁移旧频道聊天记录");
  }

  // chat_private_<hash>.json —— 文件名里的 hash 和现在的算法一致，直接改名成 .jsonl
  for (const auto &name : storage().list_abs(kLegacyRoot, "chat_private_", ".json")) {
    const std::string hash = name.substr(strlen("chat_private_"), name.size() - strlen("chat_private_") -
                                                                           strlen(".json"));
    const std::string target_rel = std::string(kPrivDirRel) + "/" + hash + ".jsonl";
    if (storage().exists(storage().path(target_rel))) continue;
    const std::string abs = std::string(kLegacyRoot) + "/" + name;
    this->import_legacy_history_(abs, target_rel);
    storage().rename_abs(abs, abs + ".bak");
  }
}

void ChatStore::import_legacy_history_(const std::string &abs_path, const std::string &rel_target) {
  const std::string raw = read_abs(abs_path);
  if (raw.empty()) return;

  JsonDocument doc(&psram_json_allocator());
  if (deserializeJson(doc, raw)) {
    ESP_LOGW(TAG, "%s 解析失败，跳过迁移", abs_path.c_str());
    return;
  }
  JsonArray arr = doc["messages"].as<JsonArray>();
  if (arr.isNull()) return;

  MessageText out;
  out.reserve(arr.size() * 300);
  MessageText line;
  for (JsonObject item : arr) {
    ChatRecord rec{};
    // 旧数据正文本来就 ≤199 字节，按私聊上限导入，保证一条都不丢
    rec.set(item["time"] | "", item["from"] | "", item["content"] | "", CHAT_PRIVATE_CONTENT_MAX);
    MessageRing::format_line(rec, &line);
    out.append(line);
  }
  storage().write_atomic(rel_target, out.data(), out.size());
}

void ChatStore::load_contacts() {
  std::string raw;
  storage().read_all(kContactsRel, &raw);

  std::vector<Contact> loaded;
  if (!raw.empty()) {
    JsonDocument doc(&psram_json_allocator());
    const DeserializationError err = deserializeJson(doc, raw);
    if (err) {
      ESP_LOGW(TAG, "contacts.json 解析失败：%s", err.c_str());
    } else if (doc["contacts"].is<JsonObject>()) {
      for (JsonPair kv : doc["contacts"].as<JsonObject>()) {
        Contact contact;
        contact.name = kv.key().c_str();
        if (contact.name.empty()) continue;
        contact.favorite = kv.value()["favorite"] | false;
        contact.unread = kv.value()["unread"] | 0;
        contact.last_message = kv.value()["last_message"] | "";
        contact.last_time = kv.value()["last_time"] | "";
        contact.last_from = kv.value()["last_from"] | "";
        loaded.push_back(std::move(contact));
      }
    } else if (doc["contacts"].is<JsonArray>()) {
      // 更老的纯数组格式
      for (JsonVariant item : doc["contacts"].as<JsonArray>()) {
        const std::string name = item.as<std::string>();
        if (name.empty()) continue;
        Contact contact;
        contact.name = name;
        loaded.push_back(std::move(contact));
      }
    }
  }

  std::lock_guard<std::mutex> lock(this->mutex_);
  this->contacts_ = std::move(loaded);
  this->contacts_.shrink_to_fit();
  this->contacts_dirty_ = false;
}

bool ChatStore::write_contacts_locked_() {
  JsonDocument doc(&psram_json_allocator());
  JsonObject root = doc["contacts"].to<JsonObject>();
  for (const auto &contact : this->contacts_) {
    JsonObject item = root[contact.name.c_str()].to<JsonObject>();
    item["favorite"] = contact.favorite;
    item["unread"] = contact.unread;
    // 预览只要开头一小段：私聊正文现在能到 3KB，原样塞进 contacts.json 的话
    // 100 个联系人就是几百 KB 的文件，每 5 秒还可能整份重写一次
    const std::string preview = text_preview(contact.last_message);
    if (!preview.empty()) item["last_message"] = preview.c_str();
    if (!contact.last_time.empty()) item["last_time"] = contact.last_time.c_str();
    if (!contact.last_from.empty()) item["last_from"] = contact.last_from.c_str();
  }
  std::string out;
  serializeJson(doc, out);
  return storage().write_atomic(kContactsRel, out.data(), out.size());
}

void ChatStore::save_contacts() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->contacts_dirty_ = false;
  if (!this->write_contacts_locked_()) {
    ESP_LOGW(TAG, "写入联系人失败");
  }
}

void ChatStore::mark_contacts_dirty() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  this->contacts_dirty_ = true;
  this->contacts_dirty_at_ = esphome::millis();
}

void ChatStore::tick() {
  if (!this->ready_) return;

  this->channel_messages_.flush_if_due(kFlushDelayMs);
  this->private_messages_.flush_if_due(kFlushDelayMs);

  bool due = false;
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    due = this->contacts_dirty_ && (esphome::millis() - this->contacts_dirty_at_ >= kContactsFlushDelayMs);
    if (due) this->contacts_dirty_ = false;
  }
  if (due) {
    std::lock_guard<std::mutex> lock(this->mutex_);
    this->write_contacts_locked_();
  }
}

void ChatStore::open_private(const std::string &contact) {
  if (contact.empty()) return;
  const std::string want_rel = private_rel(contact);

  // 整个"落盘旧会话 → 切换 ring → 宣告新会话"必须在同一把锁里完成。
  // 否则会出现：flush() 之后、bind()/load() 之前到达的消息被 append 进马上要被
  // load() 清空的 ring —— 那条消息既不在磁盘也不在内存，退出再进就消失了。
  std::lock_guard<std::mutex> lock(this->mutex_);
  if (this->current_contact_ == contact && this->private_messages_.rel() == want_rel) return;

  // 旧会话先干净落盘；append 也在这把锁下，所以循环期间不会有新记录插进来
  for (int i = 0; i < 3 && this->private_messages_.dirty(); i++) {
    if (!this->private_messages_.flush()) break;
  }

  // 先宣告"没有当前会话"，再把 ring 绑到新文件（load() 会清空 ring）
  this->current_contact_.clear();
  this->private_messages_.bind(want_rel);
  this->current_contact_ = contact;
}

void ChatStore::close_private() {
  // 同样是"落盘 → 清会话 → 释放"一把锁做完：以前 flush() 和 release() 之间没有锁，
  // 恰好在这几十毫秒里到达的一条消息会被 release() 的 swap 直接抹掉（且从未写盘）。
  std::lock_guard<std::mutex> lock(this->mutex_);

  bool clean = !this->private_messages_.dirty();
  for (int i = 0; i < 3 && !clean; i++) {
    clean = this->private_messages_.flush();
  }
  clean = clean && !this->private_messages_.dirty();

  this->current_contact_.clear();
  if (clean) {
    this->private_messages_.release();
  } else {
    ESP_LOGW(TAG, "关闭会话时落盘不干净，先在 RAM 里留着");
  }
}

void ChatStore::flush_now() {
  std::lock_guard<std::mutex> lock(this->mutex_);
  for (int i = 0; i < 3 && this->private_messages_.dirty(); i++) {
    if (!this->private_messages_.flush()) break;
  }
  this->channel_messages_.flush();
  if (this->contacts_dirty_) {
    this->contacts_dirty_ = false;
    this->write_contacts_locked_();
  }
}

void ChatStore::append_private(const std::string &contact, const std::string &from,
                               const std::string &content, const std::string &time) {
  if (contact.empty()) return;
  ChatRecord rec{};
  rec.set(time, from, content, this->private_messages_.max_content());

  // 判定"是不是当前会话"和真正 append 必须在同一临界区：
  // 否则判定之后、append 之前若发生会话切换（open/close），这条记录会落进
  // 一个马上被 load() 清空或 release() 丢弃的 ring 里。
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    if (this->current_contact_ == contact) {
      this->private_messages_.append(rec);
      return;
    }
  }

  // 不是当前打开的会话：直接追加一行就行，不需要把它整份读进内存。
  const std::string rel = private_rel(contact);
  MessageText line;
  MessageRing::format_line(rec, &line);
  if (!storage().append_line(rel, line.data(), line.size())) {
    // 重试一次（SD 卡偶发忙），还失败就只能记日志了
    if (!storage().append_line(rel, line.data(), line.size())) {
      ESP_LOGW(TAG, "会话 %s 的消息落盘失败：%s", contact.c_str(), content.c_str());
    }
  }
}

void ChatStore::append_public(const std::string &from, const std::string &content,
                              const std::string &time) {
  ChatRecord rec{};
  rec.set(time, from, content, this->channel_messages_.max_content());
  this->channel_messages_.append(rec);
}

void ChatStore::clear_public() { this->channel_messages_.clear(); }

void ChatStore::clear_private() {
  this->private_messages_.clear();
  for (const auto &name : storage().list(kPrivDirRel, "", ".jsonl")) {
    storage().remove(std::string(kPrivDirRel) + "/" + name);
  }
}

void ChatStore::snapshot_contacts(std::vector<Contact> *out) const {
  if (out == nullptr) return;
  std::lock_guard<std::mutex> lock(this->mutex_);
  *out = this->contacts_;
}

long ChatStore::find_index_locked_(const std::string &name) const {
  for (size_t i = 0; i < this->contacts_.size(); i++) {
    if (this->contacts_[i].name == name) return static_cast<long>(i);
  }
  return -1;
}

void ChatStore::make_room_locked_() {
  if (this->contacts_.size() < kMaxContacts) return;
  size_t victim = 0;
  for (size_t i = 1; i < this->contacts_.size(); i++) {
    if (this->contacts_[i].last_active < this->contacts_[victim].last_active) victim = i;
  }
  ESP_LOGW(TAG, "联系人表已满（%u），淘汰最久未活跃的：%s", (unsigned) this->contacts_.size(),
           this->contacts_[victim].name.c_str());
  this->contacts_.erase(this->contacts_.begin() + static_cast<long>(victim));
  this->contacts_dirty_ = true;
  this->contacts_dirty_at_ = esphome::millis();
}

bool ChatStore::has_contact(const std::string &name) const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  return this->find_index_locked_(name) >= 0;
}

bool ChatStore::get_contact(const std::string &name, Contact *out) const {
  if (out == nullptr) return false;
  std::lock_guard<std::mutex> lock(this->mutex_);
  const long idx = this->find_index_locked_(name);
  if (idx < 0) return false;
  *out = this->contacts_[static_cast<size_t>(idx)];
  return true;
}

bool ChatStore::update_contact(const std::string &name, const std::function<void(Contact &)> &fn, bool create) {
  if (name.empty() || name.size() > kMaxContactNameLen) return false;
  std::lock_guard<std::mutex> lock(this->mutex_);
  long idx = this->find_index_locked_(name);
  if (idx < 0) {
    if (!create) return false;
    this->make_room_locked_();
    Contact contact;
    contact.name = name;
    this->contacts_.push_back(std::move(contact));
    idx = static_cast<long>(this->contacts_.size() - 1);
    this->contacts_dirty_ = true;
    this->contacts_dirty_at_ = esphome::millis();
  }
  Contact &entry = this->contacts_[static_cast<size_t>(idx)];
  entry.last_active = esphome::millis();
  if (fn) fn(entry);
  return true;
}

bool ChatStore::touch_contact(const std::string &name) { return this->update_contact(name, nullptr, true); }

bool ChatStore::remove_contact(const std::string &name) {
  {
    std::lock_guard<std::mutex> lock(this->mutex_);
    for (auto it = this->contacts_.begin(); it != this->contacts_.end(); ++it) {
      if (it->name == name) {
        this->contacts_.erase(it);
        this->contacts_dirty_ = true;
        this->contacts_dirty_at_ = esphome::millis();
        break;
      }
    }
  }
  storage().remove(private_rel(name));
  return true;
}

bool ChatStore::any_unread(bool only_favorite) const {
  std::lock_guard<std::mutex> lock(this->mutex_);
  for (const auto &contact : this->contacts_) {
    if (contact.unread > 0 && (!only_favorite || contact.favorite)) return true;
  }
  return false;
}

}  // namespace lemonade
