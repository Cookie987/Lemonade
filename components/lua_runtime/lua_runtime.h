#pragma once

#include <functional>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "esphome/core/automation.h"
#include "esphome/core/component.h"

struct lua_State;

namespace esphome {
namespace rtttl {
class Rtttl;
}  // namespace rtttl
namespace media_player {
class MediaPlayer;
}  // namespace media_player
namespace usb_cdc_rx {
class USBCdcRx;
}  // namespace usb_cdc_rx
}  // namespace esphome

namespace esphome {
namespace lua_runtime {

bool is_active_app_page();
void lua_abort_if_ota(lua_State *L);
// Record this state's Lua heap / stack usage (must be called from the task that owns L).
void lua_sample_self_memory(lua_State *L);
// True when this state should stop (per-app stop or runtime abort_all).
bool lua_abort_requested(lua_State *L);
// Non-raising probe: true when OTA started, a per-app stop was requested, or abort_all()
// bumped the generation. Used by C code that must finish its own cleanup (close sockets,
// run destructors) before unwinding -- raising from inside esp_http_client leaks the
// socket and the TLS context.
bool lua_stop_pending(lua_State *L);
// Raises the "aborted" error when lua_stop_pending() is true. Call it only after cleanup.
void lua_abort_if_stopped(lua_State *L);

// --------------------------------------------------------------- SD 卡闸门
// Lua 侧每一次文件系统调用（fskv / fs / 下载落盘 / lib 目录扫描）都要过这道闸门：
// Lua 脚本跑在独立的 FreeRTOS 任务上，和主循环里的 usb_msc 并发。usb_msc 把 SD 卡交给
// 电脑之前先 storage_close()（关闸门 + 等在 FATFS 里的调用出来）再卸挂载，否则
// "abort_all() 之后应用还在收尾、顺手 fskv.get 一下" 会撞上已经卸掉的 FATFS —— 实测
// 崩在 ff_disk_read()：diskio impl 被 ff_diskio_unregister() 置空，EXCVADDR = 0x8
// 就是 NULL + 8 处的 read 函数指针。
//
// 进入返回 false 表示卡不在固件这边（读卡器模式），调用方必须放弃这次操作，绝不能
// 继续碰 FATFS。超时不会发生（闸门只在 usb_msc 卸挂载的那一瞬间被独占）。
bool lua_storage_enter();
void lua_storage_leave();
bool lua_storage_is_available();

/// 闸门关着时 Lua 文件系统调用抛的错误。lua_runtime 把它和 OTA/abort 一样当成
/// "预期内的停止"，不弹「Lua 脚本错误」页。
extern const char *const LUA_STORAGE_UNAVAILABLE_ERROR;

// 长时间占用 SD 的操作（应用商店安装/刷新、下载落盘）声明自己：usb_msc 见到就会
// 拒绝切进读卡器模式，而不是在解压/写文件的中途把 FATFS 拆掉。begin 返回 false 表示
// 卡已经交给电脑了，调用方应当放弃。
bool lua_storage_long_begin();
void lua_storage_long_end();

/// RAII 包装：构造时进闸门，析构时出来。
class StorageGuard {
 public:
  StorageGuard() : held_(lua_storage_enter()) {}
  ~StorageGuard() {
    if (this->held_) lua_storage_leave();
  }
  bool ok() const { return this->held_; }
  StorageGuard(const StorageGuard &) = delete;
  StorageGuard &operator=(const StorageGuard &) = delete;

 protected:
  bool held_;
};

// One running Lua app, for the settings "running apps" page.
struct LuaAppInfo {
  std::string dir;      // /sdcard/opt/com.lemonade.dictionary
  std::string name;     // manifest.json name, falls back to the directory name
  std::string script;   // .../main.lua
  uint32_t lua_bytes{0};    // Lua heap of this state, sampled by its own task
  uint32_t stack_bytes{0};  // peak stack usage of the Lua task
  uint32_t running_ms{0};   // wall clock since the script started
  bool parked{false};       // suspended in the background (state kept)
  bool aborting{false};     // stop requested, task is winding down
};

// Device-wide memory snapshot for the same page.
struct LuaMemoryInfo {
  uint32_t psram_total{0};
  uint32_t psram_free{0};
  uint32_t psram_largest{0};
  uint32_t internal_total{0};
  uint32_t internal_free{0};
  uint32_t internal_largest{0};
  uint32_t lua_bytes_total{0};
};

// Async HTTP plumbing shared between lua_runtime.cpp and lua_httplib.cpp.
std::string lua_runtime_script_path(lua_State *L);
void lua_http_dispatch(lua_State *L, const std::string &owner);
void lua_http_cancel_owner(lua_State *L, const std::string &owner);
void lua_http_notify(const std::string &owner);

class LuaRuntime : public Component {
 public:
  void setup() override;
  void dump_config() override;
  void loop() override;
  bool run_file(const std::string &path);
  bool run_file_async(const std::string &path);
  void mark_task_done(const std::string &path);
  void abort_all();
  /// 关掉 SD 卡闸门并等在途的 Lua 文件系统调用结束（usb_msc 卸 FATFS 之前调用）。
  /// 返回 false 表示还有长时间占用（应用商店/下载）或调用没退出来 —— 闸门保持打开，
  /// 调用方不能动卡。成功返回后闸门一直关着，直到 storage_open()。
  bool storage_close(uint32_t timeout_ms);
  /// SD 卡回到固件这边（重新挂上 FATFS）之后重新打开闸门。
  void storage_open();
  /// Snapshot of the running Lua apps (settings page). Safe to call from the main task.
  std::vector<LuaAppInfo> list_apps();
  /// Stops one app by directory (e.g. "/sdcard/opt/com.lemonade.dictionary").
  bool stop_app(const std::string &app_dir);
  /// PSRAM/internal RAM snapshot plus the total Lua heap of all running apps.
  LuaMemoryInfo memory_info();
  void set_async_core(int async_core) { this->async_core_ = async_core; }
  void set_ota_active(bool active);
  /// Gate for the idle-app lifecycle: when it returns false (locked / asleep) background
  /// apps are not stopped.
  void set_lifecycle_gate(std::function<bool()> gate) { this->lifecycle_gate_ = std::move(gate); }
  void register_rtttl_player(const std::string &name, rtttl::Rtttl *player);
  void register_media_player(const std::string &name, media_player::MediaPlayer *player);
  /// USB CDC bridge for the Lua `usb` API (see lua_usb.cpp). Optional.
  void set_usb_source(usb_cdc_rx::USBCdcRx *source) { this->usb_source_ = source; }
  bool is_ota_active() const;
  template<typename T> void set_uid_global(T *uid) {
    this->uid_reader_ = [uid]() -> std::string {
      if (uid == nullptr) return "";
      return uid->value();
    };
  }
  std::string get_uid() const {
    if (this->uid_reader_) return this->uid_reader_();
    return this->cached_uid_;
  }

 protected:
  void update_app_lifecycle();

  int async_core_{0};
  std::function<bool()> lifecycle_gate_{};
  std::string cached_uid_{"0000"};
  std::function<std::string()> uid_reader_{};
  usb_cdc_rx::USBCdcRx *usb_source_{nullptr};
};

template<typename... Ts> class LuaRunFileAction : public Action<Ts...> {
 public:
  explicit LuaRunFileAction(LuaRuntime *parent) : parent_(parent) {}

  TEMPLATABLE_VALUE(std::string, path)

  void play(Ts... x) override { this->parent_->run_file(this->path_.value(x...)); }

 protected:
  LuaRuntime *parent_;
};

template<typename... Ts> class LuaRunFileAsyncAction : public Action<Ts...> {
 public:
  explicit LuaRunFileAsyncAction(LuaRuntime *parent) : parent_(parent) {}

  TEMPLATABLE_VALUE(std::string, path)

  void play(Ts... x) override { this->parent_->run_file_async(this->path_.value(x...)); }

 protected:
  LuaRuntime *parent_;
};

}  // namespace lua_runtime
}  // namespace esphome



