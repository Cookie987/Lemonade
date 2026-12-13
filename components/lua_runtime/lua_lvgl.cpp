#include "lua_lvgl.h"

#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "esphome/core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifdef LUA_RUNTIME_STUB
struct lua_State;
struct lv_obj_t;

namespace esphome {
namespace lua_runtime {

void register_app_page(const std::string &, lv_obj_t *) {}
void unregister_app_page(const std::string &) {}
bool is_active_app_page() { return false; }
bool is_app_page(lv_obj_t *) { return false; }
std::string app_dir_for_page(lv_obj_t *) { return {}; }
bool app_page_topbar_hidden(lv_obj_t *) { return false; }
bool active_app_topbar_hidden() { return false; }
void register_lvgl_api(lua_State *, const std::string &) {}
void cleanup_lvgl_api(lua_State *) {}
void show_lua_error_on_app_page(const std::string &, const std::string &) {}
void set_lvgl_owner_task(void *) {}
void process_lvgl_jobs() {}
bool is_app_page_ready(const std::string &) { return true; }
void request_app_page_launch(const std::string &, lv_obj_t *) {}
bool cancel_app_page_launch() { return false; }
void dismiss_launch_cover() {}
void notify_app_page_ready(const std::string &) {}
void tick_app_page_launch() {}
std::string active_app_dir() { return {}; }
void release_app_page(const std::string &) {}
bool is_app_launching(const std::string &) { return false; }
bool is_app_launch_pending() { return false; }
bool is_any_app_launching() { return false; }
void rearm_app_page_launch(const std::string &) {}

}  // namespace lua_runtime
}  // namespace esphome

#else
#include "lua.hpp"
#include "lua_runtime.h"
#include "lvgl.h"

namespace esphome {
namespace lua_runtime {

static const char *TAG = "lua_lvgl";
static SemaphoreHandle_t g_page_lock = nullptr;
static std::unordered_map<std::string, lv_obj_t *> g_app_pages;
// 每个应用自己的“是否隐藏系统状态栏”意愿（ui.hide_topbar()/show_topbar()）。
// 系统状态栏的显示模式（bar_saved_mode）是全局的，锁屏恢复时可能已经被别的页面改坏；
// 解锁回到应用页时不能只看那个全局量，否则会把应用本来在显示的状态栏恢复成隐藏。
// 这里按 app_dir 记录，切换应用/重建页面时各自独立。
static std::unordered_map<std::string, bool> g_app_topbar_hidden;
// Apps whose UI has finished building at least once. A ready app page is shown as soon as
// its icon is tapped; a not-ready one is shown when the script reports ready (see
// notify_app_page_ready) instead of showing a half-built page.
static std::unordered_set<std::string> g_app_ready;
// App pages that currently show the Lua error screen. release_app_page() must not wipe
// them: the page is still inside its lv_scr_load_anim() when the script's task exits, so
// lv_screen_active() still reports the *old* screen and the "never wipe a visible page"
// guard would otherwise clean the error text away, leaving a blank page.
static std::unordered_set<std::string> g_error_pages;
// Launch / foreground bookkeeping for the lifecycle: an app that has just been requested
// (and has not been foreground yet) is still building its page; stopping it there aborts
// the launch and can chain into stopping every app under memory pressure.
static std::unordered_map<std::string, uint32_t> g_app_launch_at;
static std::unordered_set<std::string> g_app_foreground;
static constexpr uint32_t APP_LAUNCH_GRACE_MS = 10000;
static std::string g_requested_app;
static lv_obj_t *g_requested_screen = nullptr;
static uint32_t g_requested_app_at = 0;
static volatile bool g_app_launch_pending = false;
static constexpr uint32_t APP_PAGE_READY_TIMEOUT_MS = 3000;
static const char *LVGL_CTX_KEY = "lua_lvgl.ctx";
static const char *LVGL_SCRIPT_DIR_KEY = "lua_lvgl.script_dir";
static constexpr int32_t NOTIFICATION_BAR_Y_HIDE = -45;
static constexpr int32_t NOTIFICATION_BAR_Y_SHOW = 10;
static constexpr uint32_t LUA_NOTIFICATION_MAGIC = 0x4C55494E;
// 通知条标记走 LV_OBJ_FLAG_USER_1。LVGL 9.6 弃用了通用 flag API，自定义 flag 的专用入口是
// lv_obj_set_user_flag()/lv_obj_get_user_flag()（bit 0~3 对应 USER_1~4）。
static constexpr uint32_t LUA_NOTIFICATION_USER_FLAG_BIT = 0;
static bool lua_obj_has_notification_flag(lv_obj_t *obj) {
  return obj != nullptr && lv_obj_get_user_flag(obj, LUA_NOTIFICATION_USER_FLAG_BIT);
}
static void lua_obj_mark_notification_bar(lv_obj_t *obj) {
  lv_obj_set_user_flag(obj, LUA_NOTIFICATION_USER_FLAG_BIT, true);
}

struct LuaEventCb;
struct LuaTimerCb;

struct LuaNotificationBar {
  uint32_t magic;
  lv_obj_t *bar;
  lv_timer_t *close_timer;
  bool closing;
};

enum class LuaFontKind : uint8_t {
  BIN = 0,
  TINY_TTF = 1,
};

struct LuaLvglContext {
  QueueHandle_t queue{nullptr};
  volatile bool alive{true};
  bool fatal_error_reported{false};
  bool app_page_notified{false};
  std::string script_path;
  std::unordered_set<LuaEventCb *> event_cbs;
  std::unordered_map<lv_timer_t *, LuaTimerCb *> timers;
  std::unordered_set<LuaTimerCb *> retired_timers;
  std::unordered_map<lv_font_t *, LuaFontKind> fonts;
  // lv.subject_int() 创建的 subject，脚本结束时统一删除
  std::unordered_set<lv_subject_t *> subjects;
  // lv.anim_new() 分配的 lv_anim_t 模板，脚本结束时统一删除
  std::unordered_set<lv_anim_t *> anims;
};
static void ensure_page_lock() {
  if (g_page_lock == nullptr) {
    g_page_lock = xSemaphoreCreateMutex();
  }
}

void register_app_page(const std::string &app_dir, lv_obj_t *page) {
  bool cancel_launch = false;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_app_pages[app_dir] = page;
  g_app_ready.erase(app_dir);
  // 新页面默认让系统状态栏显示（由 statusbar_compat 建立），应用想全屏会在启动时
  // 自己再调一次 ui.hide_topbar()，这里不要继承旧的隐藏状态。
  g_app_topbar_hidden.erase(app_dir);
  cancel_launch = g_requested_app == app_dir;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  if (cancel_launch) cancel_app_page_launch();
  ESP_LOGD(TAG, "register app page: %s -> %p", app_dir.c_str(), page);
}

void unregister_app_page(const std::string &app_dir) {
  bool cancel_launch = false;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_app_pages.erase(app_dir);
  g_app_ready.erase(app_dir);
  g_app_topbar_hidden.erase(app_dir);
  cancel_launch = g_requested_app == app_dir;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  if (cancel_launch) cancel_app_page_launch();
  ESP_LOGD(TAG, "unregister app page: %s", app_dir.c_str());
}

static lv_obj_t *get_app_page(const std::string &app_dir) {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  lv_obj_t *page = nullptr;
  auto it = g_app_pages.find(app_dir);
  if (it != g_app_pages.end()) page = it->second;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return page;
}

bool is_app_page_ready(const std::string &app_dir) {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool ready = g_app_ready.find(app_dir) != g_app_ready.end();
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return ready;
}

std::string active_app_dir() {
  lv_obj_t *active = lv_screen_active();
  if (active == nullptr) return {};
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  std::string dir;
  for (const auto &entry : g_app_pages) {
    if (entry.second == active) {
      dir = entry.first;
      break;
    }
  }
  // Once an app page has really been on screen, it is no longer "launching": from here on
  // it may be parked/stopped like any other background app.
  if (!dir.empty()) g_app_foreground.insert(dir);
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return dir;
}

bool is_app_launching(const std::string &app_dir) {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool launching = false;
  const uint32_t now = lv_tick_get();
  if (g_app_launch_pending && g_requested_app == app_dir) launching = true;
  auto it = g_app_launch_at.find(app_dir);
  if (it != g_app_launch_at.end() && (uint32_t) (now - it->second) < APP_LAUNCH_GRACE_MS) {
    launching = true;
  }
  // A foregrounded app is only protected while a new launch request is pending.
  if (g_app_foreground.find(app_dir) != g_app_foreground.end() &&
      !(g_app_launch_pending && g_requested_app == app_dir)) {
    launching = false;
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return launching;
}

bool is_app_launch_pending() {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool pending = g_app_launch_pending;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return pending;
}

bool is_any_app_launching() {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool launching = g_app_launch_pending;
  if (!launching) {
    const uint32_t now = lv_tick_get();
    for (const auto &entry : g_app_launch_at) {
      if (g_app_foreground.find(entry.first) != g_app_foreground.end()) continue;
      if ((uint32_t) (now - entry.second) < APP_LAUNCH_GRACE_MS) {
        launching = true;
        break;
      }
    }
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return launching;
}

void rearm_app_page_launch(const std::string &app_dir) {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_requested_app = app_dir;
  // The user already asked for this app; show it when the rebuilt page is ready. A null
  // screen means "take over whatever is active", since the old launch screen may be gone.
  g_requested_screen = nullptr;
  g_requested_app_at = lv_tick_get();
  g_app_launch_at[app_dir] = g_requested_app_at;
  g_app_launch_pending = true;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
}

// Defined further down; declared here because release_app_page (below) dispatches onto the
// LVGL task through it.
template<typename F> static void lvgl_call_void(F &&fn);

// LVGL's keyboard keeps a raw `ta` pointer, and lv_keyboard_set_textarea() only stores it --
// it does not register lv_keyboard_ime_on_target_deleted() on the textarea (only the
// candidate list gets that hook, see lv_keyboard_set_candidate_list). lv_obj_clean() destroys
// children in creation order, so a keyboard created *after* its textarea reaches
// lv_keyboard_destructor() with an already-freed `ta`, and lv_obj_is_valid() walks ->parent
// on that freed pointer: LoadProhibited at 0xAAAAAAAA + offsetof(lv_obj_t, parent).
// Dropping the reference while the tree is still intact makes the destructor skip that check.
static void detach_keyboards(lv_obj_t *obj) {
  if (obj == nullptr) return;
  uint32_t count = lv_obj_get_child_count(obj);
  for (uint32_t i = 0; i < count; i++) {
    lv_obj_t *child = lv_obj_get_child(obj, i);
    if (child == nullptr) continue;
    if (lv_obj_check_type(child, &lv_keyboard_class)) {
      lv_keyboard_set_textarea(child, nullptr);
    }
    detach_keyboards(child);
  }
}

// Called when an app script has stopped: drop its widgets and mark the page as needing a
// rebuild, so the next launch builds a fresh UI instead of showing a dead one.
void release_app_page(const std::string &app_dir) {
  bool cancel_launch = false;
  bool keep_content = false;
  lv_obj_t *page = nullptr;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_app_ready.erase(app_dir);
  g_app_launch_at.erase(app_dir);
  g_app_foreground.erase(app_dir);
  // 应用停了、页面也要重建：下次其实是“新开一个应用”，不要再继承它上一次会话的
  // 状态栏隐藏意愿，重建出来的应用会自己重新调 ui.hide_topbar()（如果它需要）。
  g_app_topbar_hidden.erase(app_dir);
  cancel_launch = g_requested_app == app_dir;
  keep_content = g_error_pages.erase(app_dir) > 0;
  auto it = g_app_pages.find(app_dir);
  if (it != g_app_pages.end()) page = it->second;
  if (g_page_lock) xSemaphoreGive(g_page_lock);

  if (cancel_launch) cancel_app_page_launch();
  if (page == nullptr) return;
  // 错误页要保持原样：此刻页面多半还在 lv_scr_load_anim 里，lv_screen_active() 还是旧屏，
  // 走下面的 lv_obj_clean() 会把刚画好的错误文字擦掉，只剩黑底。
  if (keep_content) return;
  // 判活放到 LVGL 任务上做，这里只拿 page 做一次指针比较（不解引用）：
  // refresh_external_apps 会 unregister_app_page() + lv_obj_del_async() 整个应用页，
  // 中间隔着主循环的一次 lv_timer_handler；在 Lua 任务上先判活再派发，job 执行时页面
  // 可能已经被删掉，lv_obj_is_valid(旧指针) 会去遍历已释放内存
  // （"EXCVADDR ... lv_obj_is_in_widget_tree"）。查表还是同一个页（说明没被注销/重建）
  // 才动手，顺带也不会误清重建出来的新页面。
  lvgl_call_void([app_dir, page]() {
    if (get_app_page(app_dir) != page) return;
    if (!lv_obj_is_valid(page)) return;
    if (lv_screen_active() == page) return;  // never wipe a visible page
    detach_keyboards(page);
    lv_obj_clean(page);
  });
}

static bool is_registered_app_page(lv_obj_t *page) {
  if (page == nullptr)
    return false;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool found = false;
  for (const auto &entry : g_app_pages) {
    if (entry.second == page) {
      found = true;
      break;
    }
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return found;
}

bool is_active_app_page() {
  return is_registered_app_page(lv_scr_act());
}

bool is_app_page(lv_obj_t *page) {
  return is_registered_app_page(page);
}

std::string app_dir_for_page(lv_obj_t *page) {
  if (page == nullptr) return {};
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  std::string dir;
  for (const auto &entry : g_app_pages) {
    if (entry.second == page) {
      dir = entry.first;
      break;
    }
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return dir;
}

bool app_page_topbar_hidden(lv_obj_t *page) {
  if (page == nullptr) return false;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool hidden = false;
  for (const auto &entry : g_app_pages) {
    if (entry.second == page) {
      auto it = g_app_topbar_hidden.find(entry.first);
      if (it != g_app_topbar_hidden.end()) hidden = it->second;
      break;
    }
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  return hidden;
}

bool active_app_topbar_hidden() {
  return app_page_topbar_hidden(lv_screen_active());
}

static std::string dir_from_path(const std::string &path) {
  size_t pos = path.find_last_of('/');
  if (pos == std::string::npos) return ".";
  if (pos == 0) return "/";
  return path.substr(0, pos);
}

static std::string shorten_error_message(const std::string &message, size_t limit) {
  if (message.size() <= limit) return message;
  if (limit <= 3) return message.substr(0, limit);
  return message.substr(0, limit - 3) + "...";
}

static void set_script_dir(lua_State *L, const std::string &dir) {
  lua_pushlightuserdata(L, (void *) &LVGL_SCRIPT_DIR_KEY);
  lua_pushstring(L, dir.c_str());
  lua_settable(L, LUA_REGISTRYINDEX);
}

static std::string get_script_dir(lua_State *L) {
  lua_pushlightuserdata(L, (void *) &LVGL_SCRIPT_DIR_KEY);
  lua_gettable(L, LUA_REGISTRYINDEX);
  const char *dir = lua_tostring(L, -1);
  std::string out = dir ? dir : ".";
  lua_pop(L, 1);
  return out;
}

// 不返回注册时缓存的页面指针：refresh_external_apps 会先 unregister_app_page() 再
// lv_obj_del_async() 整个应用页（sd_card_removed / 应用商店安装卸载都会走到），而正在
// 收尾的脚本还可能调 ui.show_topbar() 之类。缓存的指针那时已经是野指针，拿它去
// lv_obj_get_disp()/lv_obj_is_valid() 就是 "EXCVADDR ... lv_obj_is_in_widget_tree"。
// 按脚本目录现查表：注销之后自然得到 nullptr，野指针从源头断掉。
static lv_obj_t *get_app_page_from_lua(lua_State *L) {
  return get_app_page(get_script_dir(L));
}

static void set_lvgl_ctx(lua_State *L, LuaLvglContext *ctx) {
  lua_pushlightuserdata(L, (void *) &LVGL_CTX_KEY);
  lua_pushlightuserdata(L, ctx);
  lua_settable(L, LUA_REGISTRYINDEX);
}

static LuaLvglContext *get_lvgl_ctx(lua_State *L) {
  lua_pushlightuserdata(L, (void *) &LVGL_CTX_KEY);
  lua_gettable(L, LUA_REGISTRYINDEX);
  auto *ctx = static_cast<LuaLvglContext *>(lua_touserdata(L, -1));
  lua_pop(L, 1);
  return ctx;
}

static int l_app_page(lua_State *L) {
  lv_obj_t *page = get_app_page_from_lua(L);
  lua_pushlightuserdata(L, page);
  return 1;
}

static lv_obj_t *check_obj(lua_State *L, int idx) {
  if (!lua_islightuserdata(L, idx)) return nullptr;
  return static_cast<lv_obj_t *>(lua_touserdata(L, idx));
}

static QueueHandle_t g_lvgl_job_queue = nullptr;
static void *g_lvgl_owner_task = nullptr;
static SemaphoreHandle_t g_lvgl_batch_lock = nullptr;
static std::unordered_map<void *, int> g_lvgl_batch_depths;
// Whether the outermost batch of a task actually paused the renderer. Batches that build a
// page which is not the active screen do not need to pause anything (LVGL already drops
// invalidation for inactive screens), so the home screen can keep animating meanwhile.
static std::unordered_map<void *, bool> g_lvgl_batch_paused;

struct LvglJobBase {
  TaskHandle_t waiter{nullptr};
  volatile bool done{false};
  virtual ~LvglJobBase() = default;
  virtual void run() = 0;
};

template<typename F> struct LvglJobVoid : public LvglJobBase {
  explicit LvglJobVoid(F &&fn) : fn_(std::forward<F>(fn)) {}
  void run() override { this->fn_(); }
  F fn_;
};

template<typename R, typename F> struct LvglJobRet : public LvglJobBase {
  explicit LvglJobRet(F &&fn) : fn_(std::forward<F>(fn)) {}
  void run() override { this->result = this->fn_(); }
  F fn_;
  R result{};
};

static void ensure_lvgl_job_queue() {
  if (g_lvgl_job_queue == nullptr) {
    g_lvgl_job_queue = xQueueCreate(32, sizeof(LvglJobBase *));
  }
  if (g_lvgl_batch_lock == nullptr) {
    g_lvgl_batch_lock = xSemaphoreCreateMutex();
  }
}

// While a Lua batch that builds the *visible* page is active, LVGL's timer handler is
// stopped, so the batch runs as one uninterrupted burst of jobs on the LVGL task and is
// rendered in a single frame instead of the renderer painting a half-built screen every
// LV_DEF_REFR_PERIOD. Pausing only the display refresh timer is not enough: every
// invalidation sends LV_EVENT_REFR_REQUEST and LVGL resumes that timer on its own.
// Batches that build an inactive page skip this entirely (see l_batch_begin), so the home
// screen keeps animating while an app is being built off-screen.
static constexpr uint32_t LVGL_RENDER_PAUSE_TIMEOUT_MS = 200;
static int g_render_pause_refs = 0;
static bool g_render_pause_released = false;
static uint32_t g_render_pause_last_progress_at = 0;

static void pause_lvgl_rendering() {
  if (g_render_pause_refs == 0 || g_render_pause_released) {
    lv_timer_enable(false);
    g_render_pause_released = false;
    g_render_pause_last_progress_at = lv_tick_get();
  }
  g_render_pause_refs++;
}

static void resume_lvgl_rendering() {
  if (g_render_pause_refs <= 0) return;
  g_render_pause_refs--;
  if (g_render_pause_refs > 0) return;
  g_render_pause_released = false;
  lv_timer_enable(true);
}

// Safety net: only a batch that stops making progress (no LVGL job has run for
// LVGL_RENDER_PAUSE_TIMEOUT_MS) is released. A long build that keeps executing jobs is
// left alone, otherwise the timer would be re-enabled halfway through the build and every
// later call would wait for a frame again.
static void release_stale_lvgl_render_pause() {
  if (g_render_pause_refs <= 0 || g_render_pause_released) return;
  uint32_t idle_ms = (uint32_t) (lv_tick_get() - g_render_pause_last_progress_at);
  if (idle_ms < LVGL_RENDER_PAUSE_TIMEOUT_MS) return;
  g_render_pause_released = true;
  lv_timer_enable(true);
}

void set_lvgl_owner_task(void *task_handle) {
  g_lvgl_owner_task = task_handle;
  ensure_lvgl_job_queue();
}

void process_lvgl_jobs() {
  ensure_lvgl_job_queue();
  if (g_lvgl_job_queue == nullptr) {
    release_stale_lvgl_render_pause();
    return;
  }
  LvglJobBase *job = nullptr;
  int processed = 0;
  const uint32_t start = lv_tick_get();
  bool first = true;
  while (true) {
    // The first receive must not block (an idle UI loop pays nothing). After a job was
    // handled, wait a tiny bit for the producer's next call: a UI build is a chain of
    // create/query round trips, and chaining them inside one loop makes construction much
    // faster than one job per 16 ms frame.
    TickType_t wait = first ? 0 : pdMS_TO_TICKS(1);
    if (xQueueReceive(g_lvgl_job_queue, &job, wait) != pdTRUE) break;
    first = false;
    if (job != nullptr) {
      // Cache the waiter before running: notifying it can wake the Lua task, which may
      // destroy/reuse the stack-allocated job immediately. Never touch the job after that.
      TaskHandle_t waiter = job->waiter;
      job->run();
      job->done = true;
      if (waiter != nullptr) {
        xTaskNotifyGive(waiter);
      } else {
        delete job;
      }
    }
    if (++processed >= 128) break;
    // Time budget: leave the rest of the frame to LVGL / ESPHome so the cover, status bar
    // and touch keep running during a large UI build.
    if ((uint32_t) (lv_tick_get() - start) >= 4) break;
  }
  if (processed > 0) g_render_pause_last_progress_at = lv_tick_get();
  release_stale_lvgl_render_pause();
}

static void wait_job_done(LvglJobBase *job) {
  while (job != nullptr && !job->done) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  }
}

static int get_lvgl_batch_depth_for_task(void *task) {
  ensure_lvgl_job_queue();
  if (g_lvgl_batch_lock == nullptr || task == nullptr) return 0;
  xSemaphoreTake(g_lvgl_batch_lock, portMAX_DELAY);
  int depth = 0;
  auto it = g_lvgl_batch_depths.find(task);
  if (it != g_lvgl_batch_depths.end()) depth = it->second;
  xSemaphoreGive(g_lvgl_batch_lock);
  return depth;
}

static void set_lvgl_batch_depth_for_task(void *task, int depth) {
  ensure_lvgl_job_queue();
  if (g_lvgl_batch_lock == nullptr || task == nullptr) return;
  xSemaphoreTake(g_lvgl_batch_lock, portMAX_DELAY);
  if (depth > 0) {
    g_lvgl_batch_depths[task] = depth;
  } else {
    g_lvgl_batch_depths.erase(task);
  }
  xSemaphoreGive(g_lvgl_batch_lock);
}

static bool get_lvgl_batch_paused_for_task(void *task) {
  ensure_lvgl_job_queue();
  if (g_lvgl_batch_lock == nullptr || task == nullptr) return false;
  xSemaphoreTake(g_lvgl_batch_lock, portMAX_DELAY);
  bool paused = g_lvgl_batch_paused.find(task) != g_lvgl_batch_paused.end();
  xSemaphoreGive(g_lvgl_batch_lock);
  return paused;
}

static void set_lvgl_batch_paused_for_task(void *task, bool paused) {
  ensure_lvgl_job_queue();
  if (g_lvgl_batch_lock == nullptr || task == nullptr) return;
  xSemaphoreTake(g_lvgl_batch_lock, portMAX_DELAY);
  if (paused) {
    g_lvgl_batch_paused[task] = true;
  } else {
    g_lvgl_batch_paused.erase(task);
  }
  xSemaphoreGive(g_lvgl_batch_lock);
}

static void flush_lvgl_jobs_for_current_task() {
  ensure_lvgl_job_queue();
  void *self = (void *) xTaskGetCurrentTaskHandle();
  if (g_lvgl_owner_task == nullptr || self == g_lvgl_owner_task || g_lvgl_job_queue == nullptr) return;

  LvglJobVoid<std::function<void()>> job([]() {});
  job.waiter = xTaskGetCurrentTaskHandle();
  LvglJobBase *base = &job;
  if (xQueueSend(g_lvgl_job_queue, &base, portMAX_DELAY) != pdTRUE) {
    ESP_LOGW(TAG, "flush_lvgl_jobs_for_current_task: queue send failed");
    job.run();
    return;
  }
  wait_job_done(&job);
}

template<typename F> static void lvgl_call_void(F &&fn) {
  ensure_lvgl_job_queue();
  void *self = (void *) xTaskGetCurrentTaskHandle();
  if (g_lvgl_owner_task == nullptr || self == g_lvgl_owner_task || g_lvgl_job_queue == nullptr) {
    fn();
    return;
  }

  if (get_lvgl_batch_depth_for_task(self) > 0) {
    auto *job = new LvglJobVoid<std::decay_t<F>>(std::forward<F>(fn));
    LvglJobBase *base = job;
    if (xQueueSend(g_lvgl_job_queue, &base, portMAX_DELAY) != pdTRUE) {
      ESP_LOGW(TAG, "lvgl_call_void: batched queue send failed, execute directly");
      job->run();
      delete job;
    }
    return;
  }

  LvglJobVoid<F> job(std::forward<F>(fn));
  job.waiter = xTaskGetCurrentTaskHandle();
  LvglJobBase *base = &job;
  if (xQueueSend(g_lvgl_job_queue, &base, portMAX_DELAY) != pdTRUE) {
    ESP_LOGW(TAG, "lvgl_call_void: queue send failed, execute directly");
    job.run();
    return;
  }
  wait_job_done(&job);
}

template<typename F> static auto lvgl_call_ret(F &&fn) -> decltype(fn()) {
  using R = decltype(fn());
  ensure_lvgl_job_queue();
  void *self = (void *) xTaskGetCurrentTaskHandle();
  if (g_lvgl_owner_task == nullptr || self == g_lvgl_owner_task || g_lvgl_job_queue == nullptr) {
    return fn();
  }

  if (get_lvgl_batch_depth_for_task(self) > 0) {
    flush_lvgl_jobs_for_current_task();
  }

  LvglJobRet<R, F> job(std::forward<F>(fn));
  job.waiter = xTaskGetCurrentTaskHandle();
  LvglJobBase *base = &job;
  if (xQueueSend(g_lvgl_job_queue, &base, portMAX_DELAY) != pdTRUE) {
    ESP_LOGW(TAG, "lvgl_call_ret: queue send failed, execute directly");
    job.run();
    return job.result;
  }
  wait_job_done(&job);
  return job.result;
}

// ------------------------------------------------------------------ launch cover
// A cold app is built off-screen, so the tap is acknowledged with a short cover: the
// tapped icon moves to the centre while the rest of the screen fades to white. The cover
// is a full-screen clickable object on the top layer, so other icons cannot be tapped
// until the app is shown or the launch is cancelled (Home / power key).
static lv_obj_t *g_launch_overlay = nullptr;
static lv_obj_t *g_launch_icon = nullptr;
static bool g_launch_overlay_fading = false;
static int32_t g_launch_icon_home_x = 0;
static int32_t g_launch_icon_home_y = 0;

static void anim_bg_opa_cb(void *var, int32_t value) {
  lv_obj_set_style_bg_opa(static_cast<lv_obj_t *>(var), (lv_opa_t) value, 0);
}

static void anim_opa_cb(void *var, int32_t value) {
  lv_obj_set_style_opa(static_cast<lv_obj_t *>(var), (lv_opa_t) value, 0);
}

static void delete_launch_overlay() {
  if (g_launch_overlay == nullptr) return;
  if (g_launch_icon != nullptr) {
    lv_anim_del(g_launch_icon, nullptr);
    g_launch_icon = nullptr;
  }
  lv_anim_del(g_launch_overlay, nullptr);
  lv_obj_del(g_launch_overlay);
  g_launch_overlay = nullptr;
  g_launch_overlay_fading = false;
}

static void launch_overlay_faded_cb(lv_anim_t *a) {
  (void) a;
  g_launch_overlay_fading = false;
  if (g_launch_overlay == nullptr) return;
  lv_obj_t *overlay = g_launch_overlay;
  g_launch_overlay = nullptr;
  g_launch_icon = nullptr;
  lv_obj_del(overlay);
}

static void fade_out_launch_overlay(uint32_t delay_ms) {
  if (g_launch_overlay == nullptr || g_launch_overlay_fading) return;
  g_launch_overlay_fading = true;
  if (g_launch_icon != nullptr) {
    lv_anim_del(g_launch_icon, nullptr);
    g_launch_icon = nullptr;
  }
  lv_anim_del(g_launch_overlay, nullptr);
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, g_launch_overlay);
  lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
  lv_anim_set_time(&a, 180);
  lv_anim_set_delay(&a, delay_ms);
  lv_anim_set_exec_cb(&a, anim_opa_cb);
  lv_anim_set_completed_cb(&a, launch_overlay_faded_cb);
  lv_anim_start(&a);
}

// Cancel path: send the icon back to the spot it came from and let the white cover fade
// out. The cover stops accepting clicks while it returns, so a new tap can interrupt the
// animation and start another launch.
static void return_launch_overlay() {
  if (g_launch_overlay == nullptr || g_launch_overlay_fading) return;
  g_launch_overlay_fading = true;
  lv_obj_set_clickable(g_launch_overlay, false);
  if (g_launch_icon != nullptr) lv_anim_del(g_launch_icon, nullptr);
  lv_anim_del(g_launch_overlay, nullptr);

  lv_anim_t a;
  if (g_launch_icon != nullptr) {
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_launch_icon);
    lv_anim_set_values(&a, lv_obj_get_x(g_launch_icon), g_launch_icon_home_x);
    lv_anim_set_time(&a, 220);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t) lv_obj_set_x);
    lv_anim_start(&a);

    lv_anim_init(&a);
    lv_anim_set_var(&a, g_launch_icon);
    lv_anim_set_values(&a, lv_obj_get_y(g_launch_icon), g_launch_icon_home_y);
    lv_anim_set_time(&a, 220);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t) lv_obj_set_y);
    lv_anim_start(&a);
  }

  lv_anim_init(&a);
  lv_anim_set_var(&a, g_launch_overlay);
  lv_anim_set_values(&a, lv_obj_get_style_bg_opa(g_launch_overlay, LV_PART_MAIN), LV_OPA_TRANSP);
  lv_anim_set_time(&a, 220);
  lv_anim_set_exec_cb(&a, anim_bg_opa_cb);
  lv_anim_set_completed_cb(&a, launch_overlay_faded_cb);
  lv_anim_start(&a);
}

static void start_launch_overlay(lv_obj_t *icon) {
  delete_launch_overlay();

  // The cover exists even if the icon cannot be cloned: its main job is to block input
  // while the app is being built.
  lv_obj_t *overlay = lv_obj_create(lv_layer_top());
  if (overlay == nullptr) return;
  lv_obj_remove_style_all(overlay);
  lv_obj_set_size(overlay, lv_pct(100), lv_pct(100));
  lv_obj_set_pos(overlay, 0, 0);
  lv_obj_set_style_bg_color(overlay, lv_color_white(), 0);
  lv_obj_set_style_bg_opa(overlay, LV_OPA_TRANSP, 0);
  lv_obj_set_clickable(overlay, true);
  lv_obj_set_scrollable(overlay, false);
  lv_obj_move_foreground(overlay);
  g_launch_overlay = overlay;

  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, overlay);
  lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
  lv_anim_set_time(&a, 260);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
  lv_anim_set_exec_cb(&a, anim_bg_opa_cb);
  lv_anim_start(&a);

  if (icon == nullptr || !lv_obj_is_valid(icon)) return;
  if (lv_obj_get_screen(icon) != lv_screen_active()) return;
  const void *src = lv_image_get_src(icon);
  if (src == nullptr) return;

  lv_area_t coords;
  lv_obj_get_coords(icon, &coords);
  int32_t w = coords.x2 - coords.x1 + 1;
  int32_t h = coords.y2 - coords.y1 + 1;
  if (w <= 0 || h <= 0) return;

  lv_obj_t *clone = lv_img_create(overlay);
  if (clone == nullptr) return;
  lv_img_set_src(clone, src);
  lv_obj_set_pos(clone, coords.x1, coords.y1);
  lv_obj_set_size(clone, w, h);
  g_launch_icon = clone;
  g_launch_icon_home_x = coords.x1;
  g_launch_icon_home_y = coords.y1;

  int32_t target_x = (lv_obj_get_width(lv_screen_active()) - w) / 2;
  int32_t target_y = (lv_obj_get_height(lv_screen_active()) - h) / 2;

  lv_anim_init(&a);
  lv_anim_set_var(&a, clone);
  lv_anim_set_values(&a, coords.x1, target_x);
  lv_anim_set_time(&a, 260);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
  lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t) lv_obj_set_x);
  lv_anim_start(&a);

  lv_anim_init(&a);
  lv_anim_set_var(&a, clone);
  lv_anim_set_values(&a, coords.y1, target_y);
  lv_anim_set_time(&a, 260);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
  lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t) lv_obj_set_y);
  lv_anim_start(&a);
}

void request_app_page_launch(const std::string &app_dir, lv_obj_t *icon) {
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_requested_app = app_dir;
  g_app_launch_at[app_dir] = lv_tick_get();
  // 新的一次启动：上一个会话留下的"错误页"标记作废，页面内容该由脚本重新建。
  g_error_pages.erase(app_dir);
  // Remember which screen was active when the icon was tapped: if the user navigates
  // somewhere else (settings, lock screen, another app) while the UI is still building,
  // the finished page must not steal the screen.
  g_requested_screen = lv_screen_active();
  g_requested_app_at = lv_tick_get();
  g_app_launch_pending = true;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  lvgl_call_void([icon]() { start_launch_overlay(icon); });
}

bool cancel_app_page_launch() {
  bool pending = false;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  pending = !g_requested_app.empty();
  g_requested_app.clear();
  g_requested_screen = nullptr;
  g_app_launch_pending = false;
  if (g_page_lock) xSemaphoreGive(g_page_lock);

  lvgl_call_void([pending]() {
    if (pending) {
      // Animate the icon back to where it came from; the caller restores the page chrome.
      return_launch_overlay();
    } else {
      // Nothing to cancel (e.g. an already-showing page was tapped while the return
      // animation was still running): drop the cover instead of animating over it.
      delete_launch_overlay();
    }
  });
  return pending;
}

// Drops the cover without touching the pending request (used when an already-ready page
// is opened while a cancelled launch is still animating back).
void dismiss_launch_cover() {
  lvgl_call_void([]() { delete_launch_overlay(); });
}

// Marks an app's UI as built. If that app is the one the user tapped, its page is swapped
// in now, in a single frame, instead of being shown while it was still under construction.
// Safe to call from any task: the actual page switch is dispatched onto the LVGL task.
void notify_app_page_ready(const std::string &app_dir) {
  bool show = false;
  lv_obj_t *request_screen = nullptr;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_app_ready.insert(app_dir);
  if (g_requested_app == app_dir) {
    request_screen = g_requested_screen;
    g_requested_screen = nullptr;
    g_requested_app.clear();
    g_app_launch_pending = false;
    show = true;
  }
  if (g_page_lock) xSemaphoreGive(g_page_lock);

  if (!show) return;
  lv_obj_t *page = get_app_page(app_dir);

  lvgl_call_void([page, request_screen]() {
    bool take_over = page != nullptr && lv_obj_is_valid(page) &&
                     // Do not take over a screen the user navigated to in the meantime.
                     (request_screen == nullptr || lv_screen_active() == request_screen) &&
                     lv_screen_active() != page;
    if (take_over) {
      lv_scr_load_anim(page, LV_SCR_LOAD_ANIM_FADE_IN, 200, 0, false);
    }
    // The cover is always released, also when the page could not be shown.
    fade_out_launch_overlay(take_over ? 200 : 0);
  });
}

// Fallback for scripts that never report ready (old apps, hangs): show the page anyway
// after a timeout so the user is not left on the home screen.
void tick_app_page_launch() {
  if (!g_app_launch_pending) return;
  std::string app_dir;
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  bool timed_out = !g_requested_app.empty() &&
                   g_app_ready.find(g_requested_app) == g_app_ready.end() &&
                   (uint32_t) (lv_tick_get() - g_requested_app_at) >= APP_PAGE_READY_TIMEOUT_MS;
  if (timed_out) app_dir = g_requested_app;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  if (!timed_out) return;
  ESP_LOGW(TAG, "Lua UI not ready after %u ms, showing app page anyway: %s",
           (unsigned) APP_PAGE_READY_TIMEOUT_MS, app_dir.c_str());
  notify_app_page_ready(app_dir);
}

static int l_batch_begin(lua_State *L) {
  void *self = (void *) xTaskGetCurrentTaskHandle();
  int depth = get_lvgl_batch_depth_for_task(self);
  if (depth == 0) {
    lv_obj_t *page = nullptr;
    LuaLvglContext *ctx = get_lvgl_ctx(L);
    if (ctx != nullptr && !ctx->script_path.empty()) {
      page = get_app_page(dir_from_path(ctx->script_path));
    }
    // Only a batch that builds the page which is currently on screen can expose half-built
    // frames. A page that is not the active screen is never rendered (LVGL drops
    // invalidations for inactive screens), so the home screen can keep running meanwhile.
    bool visible = page != nullptr && lvgl_call_ret([page]() -> bool {
      return lv_screen_active() == page;
    });
    if (visible) {
      lvgl_call_void([]() { pause_lvgl_rendering(); });
    }
    set_lvgl_batch_paused_for_task(self, visible);
  }
  set_lvgl_batch_depth_for_task(self, depth + 1);
  return 0;
}

static int l_batch_end(lua_State *L) {
  (void) L;
  void *self = (void *) xTaskGetCurrentTaskHandle();
  int depth = get_lvgl_batch_depth_for_task(self);
  if (depth <= 0) return 0;
  depth--;
  set_lvgl_batch_depth_for_task(self, depth);
  if (depth == 0) {
    flush_lvgl_jobs_for_current_task();
    if (get_lvgl_batch_paused_for_task(self)) {
      lvgl_call_void([]() { resume_lvgl_rendering(); });
    }
    set_lvgl_batch_paused_for_task(self, false);
  }
  return 0;
}

static void set_int_field(lua_State *L, const char *name, int value);

// 生成的绑定按 C API 名直呼。obj_*_flag / lv_list_* 这类通用接口在 LVGL 9.6 被整体弃用，
// 但 Lua 侧 API 必须保持通用（任意 flag、完整 list 功能），没有逐 flag 的非弃用等价物；
// ESPHome fork 的 lvgl 组件同样还在生成 lv_list。这里对生成的头文件局部关掉弃用告警。
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#define LUA_LVGL_IMPL
#include "lua_lvgl_gen.h"
#undef LUA_LVGL_IMPL
#pragma GCC diagnostic pop

struct LuaEventCb {
  LuaLvglContext *ctx;
  int ref;
  int user_data_ref;
  int code_filter;
  lv_obj_t *obj;
  struct _lv_event_dsc_t *dsc;
};

struct LuaTimerCb {
  LuaLvglContext *ctx;
  int ref;
  int user_data_ref;
  lv_timer_t *timer;
  bool active;
  bool retired;
};

static void unref_lua_event_cb(lua_State *L, LuaEventCb *cb) {
  if (L == nullptr || cb == nullptr) return;
  if (cb->ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, cb->ref);
    cb->ref = LUA_NOREF;
  }
  if (cb->user_data_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, cb->user_data_ref);
    cb->user_data_ref = LUA_NOREF;
  }
}

static void delete_lua_event_cb(lua_State *L, LuaEventCb *cb) {
  if (cb == nullptr) return;
  LuaLvglContext *ctx = cb->ctx;
  unref_lua_event_cb(L, cb);
  if (ctx != nullptr) {
    ctx->event_cbs.erase(cb);
  }
  cb->ctx = nullptr;
  cb->obj = nullptr;
  cb->dsc = nullptr;
  delete cb;
}

static void unref_lua_timer_cb(lua_State *L, LuaTimerCb *cb) {
  if (L == nullptr || cb == nullptr) return;
  if (cb->ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, cb->ref);
    cb->ref = LUA_NOREF;
  }
  if (cb->user_data_ref != LUA_NOREF) {
    luaL_unref(L, LUA_REGISTRYINDEX, cb->user_data_ref);
    cb->user_data_ref = LUA_NOREF;
  }
}

static void retire_lua_timer_cb(lua_State *L, LuaLvglContext *ctx, LuaTimerCb *cb) {
  if (cb == nullptr || cb->retired) return;
  cb->active = false;
  cb->retired = true;
  cb->timer = nullptr;
  unref_lua_timer_cb(L, cb);
  if (ctx != nullptr) {
    ctx->retired_timers.insert(cb);
  } else {
    cb->ctx = nullptr;
    delete cb;
  }
}

static void sweep_retired_lua_timer_cbs(LuaLvglContext *ctx) {
  if (ctx == nullptr || ctx->retired_timers.empty()) return;
  for (LuaTimerCb *cb : ctx->retired_timers) {
    if (cb == nullptr) continue;
    cb->ctx = nullptr;
    delete cb;
  }
  ctx->retired_timers.clear();
}

enum class LuaLvglMsgKind : int {
  EVENT = 0,
  TIMER = 1,
};

struct LuaLvglMsg {
  LuaLvglMsgKind kind;
  void *cb;
  void *target;
  int code;
  bool has_point;
  lv_point_t point;
  bool has_gesture_dir;
  lv_dir_t gesture_dir;
  bool has_key;
  uint32_t key;
};

static void push_lua_event(lua_State *L, lv_obj_t *target, int code, LuaEventCb *cb, const LuaLvglMsg *msg) {
  lua_createtable(L, 0, 5);

  lua_pushlightuserdata(L, target);
  lua_setfield(L, -2, "target");

  lua_pushinteger(L, code);
  lua_setfield(L, -2, "code");

  if (cb != nullptr && cb->user_data_ref != LUA_NOREF) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, cb->user_data_ref);
  } else {
    lua_pushnil(L);
  }
  lua_setfield(L, -2, "user_data");

  if (msg != nullptr && msg->has_point) {
    lua_createtable(L, 0, 2);
    lua_pushinteger(L, (lua_Integer) msg->point.x);
    lua_setfield(L, -2, "x");
    lua_pushinteger(L, (lua_Integer) msg->point.y);
    lua_setfield(L, -2, "y");
    lua_setfield(L, -2, "point");
  } else {
    lua_pushnil(L);
    lua_setfield(L, -2, "point");
  }

  if (msg != nullptr && msg->has_gesture_dir) {
    lua_pushinteger(L, (lua_Integer) msg->gesture_dir);
    lua_setfield(L, -2, "gesture_dir");
  } else {
    lua_pushnil(L);
    lua_setfield(L, -2, "gesture_dir");
  }

  if (msg != nullptr && msg->has_key) {
    lua_pushinteger(L, (lua_Integer) msg->key);
    lua_setfield(L, -2, "key");
  } else {
    lua_pushnil(L);
    lua_setfield(L, -2, "key");
  }
}

static int l_event_get_code(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  lua_getfield(L, 1, "code");
  return 1;
}

static int l_event_get_target(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  lua_getfield(L, 1, "target");
  return 1;
}

static int l_event_get_user_data(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  lua_getfield(L, 1, "user_data");
  return 1;
}

static int l_indev_get_act(lua_State *L) {
  lv_indev_t *indev = lvgl_call_ret([=]() -> lv_indev_t * { return lv_indev_get_act(); });
  lua_pushlightuserdata(L, (void *) indev);
  return 1;
}

static int l_indev_get_gesture_dir(lua_State *L) {
  const lv_indev_t *indev = (const lv_indev_t *) lua_touserdata(L, 1);
  if (indev == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  lv_dir_t res = lvgl_call_ret([=]() -> lv_dir_t { return lv_indev_get_gesture_dir(indev); });
  lua_pushinteger(L, (lua_Integer) res);
  return 1;
}

static int l_indev_get_point(lua_State *L) {
  const lv_indev_t *indev = (const lv_indev_t *) lua_touserdata(L, 1);
  if (indev == nullptr) {
    lua_pushnil(L);
    return 1;
  }

  lv_point_t point = lvgl_call_ret([=]() -> lv_point_t {
    lv_point_t p{};
    lv_indev_get_point(indev, &p);
    return p;
  });

  lua_createtable(L, 0, 2);
  lua_pushinteger(L, (lua_Integer) point.x);
  lua_setfield(L, -2, "x");
  lua_pushinteger(L, (lua_Integer) point.y);
  lua_setfield(L, -2, "y");
  return 1;
}

static void lua_event_trampoline(lv_event_t *e) {
  auto *cb = static_cast<LuaEventCb *>(lv_event_get_user_data(e));
  if (cb == nullptr) return;

  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_DELETE) {
    // The widget is going away right now, so forget its pointers here - *before* any of the
    // early returns below. The DELETE message that frees the callback may never be consumed
    // (app killed mid-flight, queue full, handler already unref'd), and the teardown in
    // cleanup_lvgl_api() then calls lv_obj_is_valid() on whatever cb->obj still points at:
    // a freed widget -> "EXCVADDR ... lv_obj_is_in_widget_tree".
    cb->obj = nullptr;
    cb->dsc = nullptr;
  }

  if (cb->ctx == nullptr || !cb->ctx->alive || cb->ctx->queue == nullptr) return;
  if (cb->ref == LUA_NOREF) return;

  if (code != LV_EVENT_DELETE && cb->code_filter != LV_EVENT_ALL && code != cb->code_filter) return;

  LuaLvglMsg msg{};
  msg.kind = LuaLvglMsgKind::EVENT;
  msg.cb = cb;
  msg.target = lv_event_get_target(e);
  msg.code = (int) code;
  msg.has_point = false;
  msg.point.x = 0;
  msg.point.y = 0;
  msg.has_gesture_dir = false;
  msg.gesture_dir = LV_DIR_NONE;
  msg.has_key = false;
  msg.key = 0;

  if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED ||
      code == LV_EVENT_CLICKED || code == LV_EVENT_SHORT_CLICKED || code == LV_EVENT_LONG_PRESSED ||
      code == LV_EVENT_LONG_PRESSED_REPEAT || code == LV_EVENT_GESTURE || code == LV_EVENT_KEY) {
    lv_indev_t *indev = lv_indev_get_act();
    if (indev != nullptr) {
      lv_indev_get_point(indev, &msg.point);
      msg.has_point = true;
      if (code == LV_EVENT_GESTURE) {
        msg.gesture_dir = lv_indev_get_gesture_dir(indev);
        msg.has_gesture_dir = true;
      }
      if (code == LV_EVENT_KEY) {
        msg.key = lv_indev_get_key(indev);
        msg.has_key = true;
      }
    }
  }

  xQueueSend(cb->ctx->queue, &msg, 0);
}

static void lua_timer_trampoline(lv_timer_t *timer) {
  auto *cb = static_cast<LuaTimerCb *>(timer != nullptr ? lv_timer_get_user_data(timer) : nullptr);
  if (cb == nullptr || cb->ctx == nullptr || !cb->ctx->alive || cb->ctx->queue == nullptr) return;
  if (!cb->active || cb->ref == LUA_NOREF) return;

  LuaLvglMsg msg{LuaLvglMsgKind::TIMER, cb, timer, 0};
  xQueueSend(cb->ctx->queue, &msg, 0);
}

static int raise_callback_error(lua_State *L, LuaLvglContext *ctx, const char *prefix, const char *err) {
  std::string error_message = std::string(prefix) + ": " + (err ? err : "(unknown)");
  ESP_LOGE(TAG, "%s", error_message.c_str());

  if (ctx != nullptr && !ctx->fatal_error_reported) {
    ctx->fatal_error_reported = true;
    ctx->alive = false;
    show_lua_error_on_app_page(ctx->script_path, error_message);
  }

  return luaL_error(L, "%s", error_message.c_str());
}

static int l_poll_events(lua_State *L) {
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || !ctx->alive || ctx->queue == nullptr) {
    lua_pushinteger(L, 0);
    return 1;
  }

  // Apps that never call sys.run()/rtos.receive (e.g. a bare `while true do
  // lv.poll_events(100) end` loop) still have to be stoppable and measurable, so this
  // boundary does the same abort check and memory sampling as rtos.receive.
  if (esphome::lua_runtime::lua_abort_requested(L)) {
    luaL_error(L, "Lua script aborted because runtime abort was requested");
  }
  esphome::lua_runtime::lua_sample_self_memory(L);

  // The first poll means the app's top-level Lua code (i.e. its UI build) has finished and
  // it is about to enter the event loop: that is the point where the page can be shown.
  if (!ctx->app_page_notified) {
    ctx->app_page_notified = true;
    notify_app_page_ready(dir_from_path(ctx->script_path));
  }

  int timeout = (int) luaL_optinteger(L, 1, 0);
  TickType_t ticks = (timeout < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout);

  int processed = 0;
  LuaLvglMsg msg{};
  if (xQueueReceive(ctx->queue, &msg, ticks) == pdTRUE) {
    do {
      if (msg.kind == LuaLvglMsgKind::EVENT) {
        auto *cb = static_cast<LuaEventCb *>(msg.cb);
        auto *obj = static_cast<lv_obj_t *>(msg.target);
        if (cb != nullptr) {
          if (msg.code == LV_EVENT_DELETE) {
            delete_lua_event_cb(L, cb);
          } else if (cb->ref != LUA_NOREF) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, cb->ref);
            push_lua_event(L, obj, msg.code, cb, &msg);
            if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
              const char *err = lua_tostring(L, -1);
              return raise_callback_error(L, ctx, "event cb error", err);
            }
          }
          processed++;
        }
      } else if (msg.kind == LuaLvglMsgKind::TIMER) {
        auto *cb = static_cast<LuaTimerCb *>(msg.cb);
        if (cb != nullptr && cb->active && cb->ref != LUA_NOREF) {
          lua_rawgeti(L, LUA_REGISTRYINDEX, cb->ref);
          lua_pushlightuserdata(L, msg.target);
          if (cb->user_data_ref != LUA_NOREF) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, cb->user_data_ref);
          } else {
            lua_pushnil(L);
          }
          if (lua_pcall(L, 2, 0, 0) != LUA_OK) {
            const char *err = lua_tostring(L, -1);
            return raise_callback_error(L, ctx, "timer cb error", err);
          }
          processed++;
        }
      }
    } while (xQueueReceive(ctx->queue, &msg, 0) == pdTRUE);
  }

  sweep_retired_lua_timer_cbs(ctx);
  lua_pushinteger(L, processed);
  return 1;
}
static int l_obj_add_event_cb(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;

  // Strict LVGL order: obj, cb, code[, user_data]
  luaL_checktype(L, 2, LUA_TFUNCTION);
  int code = LV_EVENT_ALL;
  if (lua_isnumber(L, 3)) code = (int) lua_tointeger(L, 3);

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || !ctx->alive) return 0;

  lua_pushvalue(L, 2);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);

  int user_data_ref = LUA_NOREF;
  if (lua_gettop(L) >= 4 && !lua_isnoneornil(L, 4)) {
    lua_pushvalue(L, 4);
    user_data_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  }

  auto *cb = new LuaEventCb{ctx, ref, user_data_ref, code, obj, nullptr};
  struct _lv_event_dsc_t *dsc = lvgl_call_ret([=]() -> struct _lv_event_dsc_t * {
    return lv_obj_add_event_cb(obj, lua_event_trampoline, LV_EVENT_ALL, cb);
  });
  if (dsc == nullptr) {
    delete_lua_event_cb(L, cb);
    return 0;
  }
  cb->dsc = dsc;
  ctx->event_cbs.insert(cb);
  return 0;
}

static int l_btn_set_text(lua_State *L) {
  lv_obj_t *btn = check_obj(L, 1);
  const char *text = luaL_checkstring(L, 2);
  if (btn == nullptr) return 0;
  std::string text_copy = text != nullptr ? text : "";
  lvgl_call_void([=]() {
    lv_obj_t *label = lv_obj_get_child(btn, 0);
    if (label == nullptr) {
      label = lv_label_create(btn);
    }
    lv_label_set_text(label, text_copy.c_str());
    lv_obj_center(label);
  });
  return 0;
}

static int l_label_set_text_fmt(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;

  int top = lua_gettop(L);
  if (top < 2) return 0;

  lua_getglobal(L, "string");
  lua_getfield(L, -1, "format");
  if (!lua_isfunction(L, -1)) {
    lua_pop(L, 2);
    const char *fallback = luaL_checkstring(L, 2);
    std::string fallback_text = fallback != nullptr ? fallback : "";
    lvgl_call_void([=]() { lv_label_set_text(obj, fallback_text.c_str()); });
    return 0;
  }

  lua_pushvalue(L, 2);
  for (int i = 3; i <= top; i++) lua_pushvalue(L, i);

  if (lua_pcall(L, top - 1, 1, 0) != LUA_OK) {
    const char *err = lua_tostring(L, -1);
    ESP_LOGE(TAG, "label_set_text_fmt error: %s", err ? err : "(unknown)");
    lua_pop(L, 2);
    const char *fallback = luaL_checkstring(L, 2);
    std::string fallback_text = fallback != nullptr ? fallback : "";
    lvgl_call_void([=]() { lv_label_set_text(obj, fallback_text.c_str()); });
    return 0;
  }

  const char *text = lua_tostring(L, -1);
  if (text != nullptr) {
    std::string text_copy = text;
    lvgl_call_void([=]() { lv_label_set_text(obj, text_copy.c_str()); });
  }
  lua_pop(L, 2);
  return 0;
}

static int l_dropdown_get_selected_str(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) {
    lua_pushnil(L);
    return 1;
  }

  int size = (int) luaL_optinteger(L, 2, 64);
  if (size < 2) size = 2;
  if (size > 1024) size = 1024;

#if defined(LV_USE_DROPDOWN) && LV_USE_DROPDOWN
  std::string selected = lvgl_call_ret([=]() -> std::string {
    std::vector<char> buf((size_t) size, '\0');
    lv_dropdown_get_selected_str(obj, buf.data(), (uint32_t) buf.size());
    return std::string(buf.data());
  });
  lua_pushstring(L, selected.c_str());
#else
  lua_pushnil(L);
#endif
  return 1;
}

static int l_obj_center(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;
  lvgl_call_void([=]() { lv_obj_center(obj); });
  return 0;
}

static bool has_case_insensitive_suffix(const std::string &value, const char *suffix) {
  size_t suffix_len = 0;
  while (suffix[suffix_len] != '\0') suffix_len++;
  if (value.size() < suffix_len) return false;

  size_t offset = value.size() - suffix_len;
  for (size_t i = 0; i < suffix_len; i++) {
    unsigned char lhs = static_cast<unsigned char>(value[offset + i]);
    unsigned char rhs = static_cast<unsigned char>(suffix[i]);
    if (std::tolower(lhs) != std::tolower(rhs)) return false;
  }
  return true;
}

static bool ends_with(const std::string &value, const std::string &suffix) {
  if (suffix.empty()) return true;
  if (value.size() < suffix.size()) return false;
  return value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool has_drive_prefix(const std::string &path) {
  if (path.size() < 2 || path[1] != ':') return false;
  unsigned char drive = static_cast<unsigned char>(path[0]);
  return std::isalpha(drive) != 0;
}

static lv_disp_t *get_ui_disp_for_page(lv_obj_t *page) {
  if (page != nullptr) return lv_obj_get_disp(page);
  return lv_disp_get_default();
}

static lv_obj_t *get_ui_top_layer_for_page(lv_obj_t *page) {
  lv_disp_t *disp = get_ui_disp_for_page(page);
  if (disp == nullptr) return nullptr;
  return lv_disp_get_layer_top(disp);
}

// 状态栏根节点是 top_layer 里 320×22 的容器（见 statusbar.yaml），
// Lua 的 ui.hide_topbar()/show_topbar() 直接整条显隐。
static lv_obj_t *find_statusbar_root(lv_obj_t *top_layer) {
  if (top_layer == nullptr) return nullptr;
  uint32_t child_count = lv_obj_get_child_cnt(top_layer);
  for (uint32_t i = 0; i < child_count; i++) {
    lv_obj_t *child = lv_obj_get_child(top_layer, i);
    if (child == nullptr) continue;
    // 跳过 Lua 通知条（240×25，带 USER_1 标记）
    if (lua_obj_has_notification_flag(child)) continue;
    if (lv_obj_get_width(child) == 320 && lv_obj_get_height(child) == 22) {
      return child;
    }
  }
  return nullptr;
}

static LuaNotificationBar *get_notification_bar_data(lv_obj_t *obj) {
  if (obj == nullptr) return nullptr;
  if (!lua_obj_has_notification_flag(obj)) return nullptr;
  auto *data = static_cast<LuaNotificationBar *>(lv_obj_get_user_data(obj));
  if (data == nullptr || data->magic != LUA_NOTIFICATION_MAGIC) return nullptr;
  return data;
}

static lv_obj_t *get_notification_label(lv_obj_t *bar) {
  if (bar == nullptr) return nullptr;
  lv_obj_t *label = lv_obj_get_child(bar, 0);
  if (label == nullptr || !lv_obj_check_type(label, &lv_label_class)) return nullptr;
  return label;
}

static lv_obj_t *find_notification_bar(lv_obj_t *top_layer, const std::string &suffix) {
  if (top_layer == nullptr) return nullptr;
  uint32_t child_count = lv_obj_get_child_cnt(top_layer);
  for (uint32_t i = 0; i < child_count; i++) {
    lv_obj_t *child = lv_obj_get_child(top_layer, i);
    auto *data = get_notification_bar_data(child);
    if (data == nullptr || data->closing) continue;

    lv_obj_t *label = get_notification_label(child);
    if (label == nullptr) continue;
    const char *text = lv_label_get_text(label);
    if (text != nullptr && ends_with(text, suffix)) return child;
  }
  return nullptr;
}

static int count_notification_bars(lv_obj_t *top_layer) {
  if (top_layer == nullptr) return 0;
  int count = 0;
  uint32_t child_count = lv_obj_get_child_cnt(top_layer);
  for (uint32_t i = 0; i < child_count; i++) {
    if (get_notification_bar_data(lv_obj_get_child(top_layer, i)) != nullptr) count++;
  }
  return count;
}

static void notification_bar_delete_cb(lv_event_t *e) {
  lv_obj_t *bar = static_cast<lv_obj_t *>(lv_event_get_target(e));
  auto *data = get_notification_bar_data(bar);
  if (data == nullptr) return;

  if (data->close_timer != nullptr) {
    lv_timer_del(data->close_timer);
    data->close_timer = nullptr;
  }
  data->bar = nullptr;
  data->closing = true;
  lv_obj_set_user_data(bar, nullptr);
  delete data;
}

static void notification_bar_hide_ready_cb(lv_anim_t *a) {
  lv_obj_t *bar = static_cast<lv_obj_t *>(a != nullptr ? a->var : nullptr);
  if (bar == nullptr || !lv_obj_is_valid(bar)) return;
  lv_obj_del(bar);
}

static void close_notification_bar(lv_obj_t *bar) {
  auto *data = get_notification_bar_data(bar);
  if (data == nullptr || data->closing) return;

  data->closing = true;
  if (data->close_timer != nullptr) {
    lv_timer_del(data->close_timer);
    data->close_timer = nullptr;
  }

  lv_anim_del(bar, (lv_anim_exec_xcb_t) lv_obj_set_y);

  lv_anim_t anim;
  lv_anim_init(&anim);
  lv_anim_set_var(&anim, bar);
  lv_anim_set_values(&anim, lv_obj_get_y(bar), NOTIFICATION_BAR_Y_HIDE);
  lv_anim_set_exec_cb(&anim, (lv_anim_exec_xcb_t) lv_obj_set_y);
  lv_anim_set_time(&anim, 300);
  lv_anim_set_path_cb(&anim, lv_anim_path_ease_in);
  lv_anim_set_ready_cb(&anim, notification_bar_hide_ready_cb);
  lv_anim_start(&anim);
}

static void notification_bar_timer_cb(lv_timer_t *timer) {
  auto *data = static_cast<LuaNotificationBar *>(timer != nullptr ? lv_timer_get_user_data(timer) : nullptr);
  if (data == nullptr || data->magic != LUA_NOTIFICATION_MAGIC) return;
  data->close_timer = nullptr;
  if (data->bar == nullptr || !lv_obj_is_valid(data->bar)) return;
  close_notification_bar(data->bar);
}

static void notification_bar_click_cb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  close_notification_bar(static_cast<lv_obj_t *>(lv_event_get_target(e)));
}

static void set_notification_bar_timer(LuaNotificationBar *data, int delay_ms) {
  if (data == nullptr) return;
  if (data->close_timer != nullptr) {
    lv_timer_del(data->close_timer);
    data->close_timer = nullptr;
  }
  if (delay_ms <= 0) return;

  data->close_timer = lv_timer_create(notification_bar_timer_cb, (uint32_t) delay_ms, data);
  if (data->close_timer != nullptr) {
    lv_timer_set_repeat_count(data->close_timer, 1);
  }
}

// 记录应用对系统状态栏的意愿：锁屏恢复（statusbar_restore_app）和每秒一次的
// statusbar_reassert_app 都按它决定要不要把整条栏藏起来。必须在派发 LVGL 调用之前
// 就记下来，否则恢复时可能读到旧状态。
static void set_app_topbar_hidden_for_lua(lua_State *L, bool hidden) {
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || ctx->script_path.empty()) return;
  const std::string app_dir = dir_from_path(ctx->script_path);
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_app_topbar_hidden[app_dir] = hidden;
  if (g_page_lock) xSemaphoreGive(g_page_lock);
}

static int l_ui_hide_topbar(lua_State *L) {
  set_app_topbar_hidden_for_lua(L, true);
  lv_obj_t *app_page = get_app_page_from_lua(L);
  lvgl_call_void([app_page]() {
    lv_obj_t *bar = find_statusbar_root(get_ui_top_layer_for_page(app_page));
    if (bar != nullptr) lv_obj_set_hidden(bar, true);
  });
  return 0;
}

static int l_ui_show_topbar(lua_State *L) {
  set_app_topbar_hidden_for_lua(L, false);
  lv_obj_t *app_page = get_app_page_from_lua(L);
  lvgl_call_void([app_page]() {
    lv_obj_t *bar = find_statusbar_root(get_ui_top_layer_for_page(app_page));
    if (bar != nullptr) lv_obj_set_hidden(bar, false);
  });
  return 0;
}

static int l_ui_show_notification(lua_State *L) {
  std::string message = luaL_checkstring(L, 1);
  std::string suffix = luaL_optstring(L, 2, "");
  int delay_ms = (int) luaL_optinteger(L, 3, 0);
  lv_obj_t *app_page = get_app_page_from_lua(L);

  lvgl_call_void([app_page, message, suffix, delay_ms]() {
    lv_obj_t *top_layer = get_ui_top_layer_for_page(app_page);
    if (top_layer == nullptr) return;

    lv_obj_t *bar = suffix.empty() ? nullptr : find_notification_bar(top_layer, suffix);
    if (bar != nullptr) {
      auto *data = get_notification_bar_data(bar);
      lv_obj_t *label = get_notification_label(bar);
      if (data != nullptr && label != nullptr) {
        data->closing = false;
        lv_anim_del(bar, (lv_anim_exec_xcb_t) lv_obj_set_y);
        lv_obj_move_foreground(bar);
        lv_label_set_text(label, message.c_str());
        lv_obj_set_y(bar, NOTIFICATION_BAR_Y_SHOW);

        lv_anim_t shake_anim;
        lv_anim_init(&shake_anim);
        lv_anim_set_var(&shake_anim, bar);
        lv_anim_set_values(&shake_anim, NOTIFICATION_BAR_Y_SHOW, NOTIFICATION_BAR_Y_SHOW + 8);
        lv_anim_set_exec_cb(&shake_anim, (lv_anim_exec_xcb_t) lv_obj_set_y);
        lv_anim_set_time(&shake_anim, 100);
        lv_anim_set_playback_time(&shake_anim, 100);
        lv_anim_start(&shake_anim);

        set_notification_bar_timer(data, delay_ms);
      }
      return;
    }

    if (count_notification_bars(top_layer) >= 15) {
      ESP_LOGW(TAG, "Reached notification limit, skip showing new notification");
      return;
    }

    bar = lv_obj_create(top_layer);
    lv_obj_set_size(bar, 240, 25);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, NOTIFICATION_BAR_Y_HIDE);
    lv_obj_set_scrollbar_mode(bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(bar, 175, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lua_obj_mark_notification_bar(bar);

    auto *data = new LuaNotificationBar{LUA_NOTIFICATION_MAGIC, bar, nullptr, false};
    lv_obj_set_user_data(bar, data);
    lv_obj_add_event_cb(bar, notification_bar_delete_cb, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(bar, notification_bar_click_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *label = lv_label_create(bar);
    lv_label_set_text(label, message.c_str());
    lv_obj_set_width(label, 220);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);

    lv_anim_t in_anim;
    lv_anim_init(&in_anim);
    lv_anim_set_var(&in_anim, bar);
    lv_anim_set_values(&in_anim, NOTIFICATION_BAR_Y_HIDE, NOTIFICATION_BAR_Y_SHOW);
    lv_anim_set_exec_cb(&in_anim, (lv_anim_exec_xcb_t) lv_obj_set_y);
    lv_anim_set_time(&in_anim, 500);
    lv_anim_set_path_cb(&in_anim, lv_anim_path_overshoot);
    lv_anim_start(&in_anim);

    set_notification_bar_timer(data, delay_ms);
  });

  return 0;
}

static int l_ui_close_notification(lua_State *L) {
  const char *suffix = luaL_optstring(L, 1, "");
  std::string suffix_str = suffix ? suffix : "";
  lv_obj_t *app_page = get_app_page_from_lua(L);

  lvgl_call_void([app_page, suffix_str]() {
    lv_obj_t *top_layer = get_ui_top_layer_for_page(app_page);
    if (top_layer == nullptr) return;

    if (suffix_str.empty()) {
      std::vector<lv_obj_t *> bars;
      uint32_t child_count = lv_obj_get_child_cnt(top_layer);
      for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t *child = lv_obj_get_child(top_layer, i);
        if (get_notification_bar_data(child) != nullptr) bars.push_back(child);
      }
      for (lv_obj_t *bar : bars) close_notification_bar(bar);
      return;
    }

    lv_obj_t *bar = find_notification_bar(top_layer, suffix_str);
    if (bar != nullptr) {
      close_notification_bar(bar);
    } else {
      ESP_LOGW(TAG, "No matching notification found for suffix: %s", suffix_str.c_str());
    }
  });

  return 0;
}

static int l_ui_ready(lua_State *L) {
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx != nullptr && !ctx->script_path.empty()) {
    notify_app_page_ready(dir_from_path(ctx->script_path));
  }
  return 0;
}

static int l_ui_font14(lua_State *L) {
  const lv_font_t *font = LV_FONT_DEFAULT;
  if (font == nullptr) {
    lua_pushnil(L);
  } else {
    lua_pushlightuserdata(L, (void *) font);
  }
  return 1;
}

void show_lua_error_on_app_page(const std::string &script_path, const std::string &message) {
  std::string app_dir = dir_from_path(script_path);
  lv_obj_t *page = get_app_page(app_dir);
  if (page == nullptr) return;

  std::string short_msg = shorten_error_message(message, 220);
  lvgl_call_void([page, short_msg]() {
    if (!lv_obj_is_valid(page)) return;

    lv_obj_clean(page);
    lv_obj_set_scrollable(page, false);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_grad_color(page, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_grad_dir(page, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_main_stop(page, 255, 0);
    lv_obj_set_style_bg_grad_stop(page, 255, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "Lua 脚本错误");
    lv_obj_set_style_text_color(title, lv_color_hex(0xCC3333), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    lv_obj_t *detail = lv_label_create(page);
    lv_obj_set_width(detail, 280);
    lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_LEFT, 0);
    std::string detail_text = short_msg + "\n\n脚本已停止运行。请按 Home 键返回桌面。";
    lv_label_set_text(detail, detail_text.c_str());
    lv_obj_set_style_text_color(detail, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(detail, LV_ALIGN_TOP_LEFT, 20, 68);
  });

  // A failed app must become visible even though its script never reported ready.
  ensure_page_lock();
  if (g_page_lock) xSemaphoreTake(g_page_lock, portMAX_DELAY);
  g_error_pages.insert(app_dir);
  if (g_page_lock) xSemaphoreGive(g_page_lock);
  notify_app_page_ready(app_dir);
}

static std::string join_path(const std::string &base, const std::string &relative) {
  if (base.empty() || base == ".") return relative;
  if (base == "/") return "/" + relative;
  if (!base.empty() && base.back() == '/') return base + relative;
  return base + "/" + relative;
}

static std::string normalize_lvgl_fs_path(lua_State *L, const std::string &path) {
  if (path.empty()) return path;
  if (has_drive_prefix(path)) return path;
  if (path[0] == '/') return std::string(1, LV_FS_POSIX_LETTER) + ":" + path;

  std::string script_dir = get_script_dir(L);
  std::string resolved = join_path(script_dir, path);
  if (has_drive_prefix(resolved)) return resolved;
  if (!resolved.empty() && resolved[0] == '/') return std::string(1, LV_FS_POSIX_LETTER) + ":" + resolved;
  return std::string(1, LV_FS_POSIX_LETTER) + ":/" + resolved;
}

static int l_img_set_src(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;

  const void *src = nullptr;
  std::string normalized_path;
  if (lua_isstring(L, 2)) {
    normalized_path = normalize_lvgl_fs_path(L, lua_tostring(L, 2));
    src = normalized_path.c_str();
  } else if (lua_islightuserdata(L, 2)) {
    src = lua_touserdata(L, 2);
  }

  if (src == nullptr) return 0;
  lvgl_call_void([=]() {
    const void *resolved_src = normalized_path.empty() ? src : normalized_path.c_str();
    lv_img_set_src(obj, resolved_src);
  });
  return 0;
}

static int l_font_load(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  std::string path_str = normalize_lvgl_fs_path(L, path);
  bool is_bin_font = has_case_insensitive_suffix(path_str, ".bin");

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || !ctx->alive) {
    lua_pushnil(L);
    return 1;
  }

  lv_font_t *font = nullptr;
  LuaFontKind kind = LuaFontKind::BIN;
  if (is_bin_font) {
    font = lvgl_call_ret([=]() -> lv_font_t * { return lv_binfont_create(path_str.c_str()); });
  } else {
    lv_coord_t font_size = (lv_coord_t) luaL_checkinteger(L, 2);
    size_t cache_size = (size_t) luaL_optinteger(L, 3, 4096);
#if LV_USE_TINY_TTF && LV_TINY_TTF_FILE_SUPPORT
    font = lvgl_call_ret([=]() -> lv_font_t * {
      return lv_tiny_ttf_create_file_ex(path_str.c_str(), font_size, LV_FONT_KERNING_NORMAL, cache_size);
    });
    kind = LuaFontKind::TINY_TTF;
#else
    (void) font_size;
    (void) cache_size;
#endif
  }

  if (font == nullptr) {
    lua_pushnil(L);
    return 1;
  }

  ctx->fonts[font] = kind;
  lua_pushlightuserdata(L, (void *) font);
  return 1;
}

static int l_font_set_fallback(lua_State *L) {
  lv_font_t *font = (lv_font_t *) lua_touserdata(L, 1);
  const lv_font_t *fallback = nullptr;
  if (!lua_isnoneornil(L, 2)) {
    fallback = (const lv_font_t *) lua_touserdata(L, 2);
  }
  if (font == nullptr) return 0;
  if (fallback == font) fallback = nullptr;

  lvgl_call_void([=]() { font->fallback = fallback; });
  return 0;
}

static int l_font_get_fallback(lua_State *L) {
  const lv_font_t *font = (const lv_font_t *) lua_touserdata(L, 1);
  if (font == nullptr) {
    lua_pushnil(L);
    return 1;
  }

  const lv_font_t *fallback = lvgl_call_ret([=]() -> const lv_font_t * { return font->fallback; });
  if (fallback == nullptr) {
    lua_pushnil(L);
  } else {
    lua_pushlightuserdata(L, (void *) fallback);
  }
  return 1;
}

static void clear_font_fallback_refs(LuaLvglContext *ctx, lv_font_t *target) {
  if (ctx == nullptr || target == nullptr) return;
  lvgl_call_void([ctx, target]() {
    for (auto &entry : ctx->fonts) {
      lv_font_t *font = entry.first;
      if (font == nullptr) continue;
      if (font == target || font->fallback == target) {
        font->fallback = nullptr;
      }
    }
  });
}

static void clear_all_font_fallback_refs(LuaLvglContext *ctx) {
  if (ctx == nullptr) return;
  lvgl_call_void([ctx]() {
    for (auto &entry : ctx->fonts) {
      lv_font_t *font = entry.first;
      if (font != nullptr) font->fallback = nullptr;
    }
  });
}

static int l_obj_set_style_pad_all(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  lv_coord_t value = (lv_coord_t) luaL_checkinteger(L, 2);
  lv_style_selector_t selector = (lv_style_selector_t) luaL_checkinteger(L, 3);
  if (obj == nullptr) return 0;

  lvgl_call_void([=]() { lv_obj_set_style_pad_all(obj, value, selector); });
  return 0;
}

static int l_obj_set_style_pad_hor(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  lv_coord_t value = (lv_coord_t) luaL_checkinteger(L, 2);
  lv_style_selector_t selector = (lv_style_selector_t) luaL_checkinteger(L, 3);
  if (obj == nullptr) return 0;

  lvgl_call_void([=]() { lv_obj_set_style_pad_hor(obj, value, selector); });
  return 0;
}

static int l_obj_set_style_pad_ver(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  lv_coord_t value = (lv_coord_t) luaL_checkinteger(L, 2);
  lv_style_selector_t selector = (lv_style_selector_t) luaL_checkinteger(L, 3);
  if (obj == nullptr) return 0;

  lvgl_call_void([=]() { lv_obj_set_style_pad_ver(obj, value, selector); });
  return 0;
}

static int l_obj_set_style_pad_gap(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  lv_coord_t value = (lv_coord_t) luaL_checkinteger(L, 2);
  lv_style_selector_t selector = (lv_style_selector_t) luaL_checkinteger(L, 3);
  if (obj == nullptr) return 0;

  lvgl_call_void([=]() { lv_obj_set_style_pad_gap(obj, value, selector); });
  return 0;
}

static int l_obj_set_style_size(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  lv_coord_t value = (lv_coord_t) luaL_checkinteger(L, 2);
  lv_style_selector_t selector = (lv_style_selector_t) luaL_checkinteger(L, 3);
  if (obj == nullptr) return 0;

  lvgl_call_void([=]() { lv_obj_set_style_size(obj, value, value, selector); });
  return 0;
}

static int l_font_free(lua_State *L) {
  lv_font_t *font = (lv_font_t *) lua_touserdata(L, 1);
  if (font == nullptr) return 0;

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  LuaFontKind kind = LuaFontKind::BIN;
  bool owned = false;
  if (ctx != nullptr) {
    auto it = ctx->fonts.find(font);
    if (it != ctx->fonts.end()) {
      kind = it->second;
      ctx->fonts.erase(it);
      owned = true;
    }
  }
  if (!owned) return 0;

  clear_font_fallback_refs(ctx, font);
  lvgl_call_void([=]() {
    switch (kind) {
      case LuaFontKind::BIN:
        lv_binfont_destroy(font);
        break;
      case LuaFontKind::TINY_TTF:
#if LV_USE_TINY_TTF
        lv_tiny_ttf_destroy(font);
#endif
        break;
    }
  });
  return 0;
}

static int l_timer_create(lua_State *L) {
  luaL_checktype(L, 1, LUA_TFUNCTION);
  uint32_t period = (uint32_t) luaL_checkinteger(L, 2);

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || !ctx->alive) {
    lua_pushnil(L);
    return 1;
  }

  auto *cb = new LuaTimerCb{ctx, LUA_NOREF, LUA_NOREF, nullptr, true, false};
  lua_pushvalue(L, 1);
  cb->ref = luaL_ref(L, LUA_REGISTRYINDEX);
  if (!lua_isnoneornil(L, 3)) {
    lua_pushvalue(L, 3);
    cb->user_data_ref = luaL_ref(L, LUA_REGISTRYINDEX);
  }

  lv_timer_t *timer = lvgl_call_ret([=]() -> lv_timer_t * {
    return lv_timer_create(lua_timer_trampoline, period, cb);
  });
  if (timer == nullptr) {
    if (cb->ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, cb->ref);
    if (cb->user_data_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, cb->user_data_ref);
    delete cb;
    lua_pushnil(L);
    return 1;
  }

  cb->timer = timer;
  ctx->timers[timer] = cb;
  lua_pushlightuserdata(L, (void *) timer);
  return 1;
}

static int l_timer_del(lua_State *L) {
  lv_timer_t *timer = (lv_timer_t *) lua_touserdata(L, 1);
  if (timer == nullptr) return 0;

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx != nullptr) {
    auto it = ctx->timers.find(timer);
    if (it != ctx->timers.end()) {
      LuaTimerCb *cb = it->second;
      ctx->timers.erase(it);
      if (cb != nullptr) {
        retire_lua_timer_cb(L, ctx, cb);
      }
    }
  }

  lvgl_call_void([=]() {
    lv_timer_set_user_data(timer, nullptr);
    lv_timer_del(timer);
  });
  return 0;
}

// ---- 动画 ----
//
// lv_anim_t 没有工厂函数：lv_anim_init() 要求调用方给内存，lv_anim_start() 返回的是
// 动画链表里的**活对象**（和传进去的模板不是同一个指针）。所以 Lua 侧的模板只能由
// C 侧分配——这里手写生产者 anim_new()，由 ctx->anims 托管，脚本结束时连同正在跑的
// 动画一起清掉。
//
// 手写的一共三个，都是绕函数指针（exec_cb / path_cb）或用户级 ergonomics 的：
//   anim_new(obj, prop)                     属性名 → 内置 setter
//   anim_set_path(a, name[, x1..y2])        曲线名 → lv_anim_path_*，bezier 顺便换算定点
//   anim_del(obj[, prop])                   lv_anim_delete 的 exec_cb 参数另外两个入口都绕不开
// 其余 setter/getter（anim_set_values / anim_start / anim_pause ...）全部走
// lvgl_bindings.txt 生成。
//
// 用法：local a = lv.anim_new(obj, "x") → 设值/时长/曲线 → local run = lv.anim_start(a)
// 之后要 pause/resume 的是 `run`，模板 `a` 只在 start 之前有意义。

static void anim_text_opa_cb(void *var, int32_t value) {
  lv_obj_set_style_text_opa(static_cast<lv_obj_t *>(var), (lv_opa_t) value, 0);
}

static void anim_translate_x_cb(void *var, int32_t value) {
  lv_obj_set_style_translate_x(static_cast<lv_obj_t *>(var), (lv_coord_t) value, 0);
}

static void anim_translate_y_cb(void *var, int32_t value) {
  lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(var), (lv_coord_t) value, 0);
}

static void anim_scale_x_cb(void *var, int32_t value) {
  lv_obj_set_style_transform_scale_x(static_cast<lv_obj_t *>(var), value, 0);
}

static void anim_scale_y_cb(void *var, int32_t value) {
  lv_obj_set_style_transform_scale_y(static_cast<lv_obj_t *>(var), value, 0);
}

// 单位是 0.1 度，和 lv_obj_set_style_transform_rotation() 一致
static void anim_rotation_cb(void *var, int32_t value) {
  lv_obj_set_style_transform_rotation(static_cast<lv_obj_t *>(var), value, 0);
}

struct LuaAnimProp {
  const char *name;
  lv_anim_exec_xcb_t cb;
};

// 表放在函数内做局部静态：函数指针之间的交叉转换在动态初始化里完成，避免静态初始化期
// 对常量表达式的限制。末尾用 {nullptr, nullptr} 收尾，省一个容易写错的计数。
static const LuaAnimProp *anim_props() {
  static const LuaAnimProp props[] = {
      {"x", (lv_anim_exec_xcb_t) lv_obj_set_x},
      {"y", (lv_anim_exec_xcb_t) lv_obj_set_y},
      {"w", (lv_anim_exec_xcb_t) lv_obj_set_width},
      {"width", (lv_anim_exec_xcb_t) lv_obj_set_width},
      {"h", (lv_anim_exec_xcb_t) lv_obj_set_height},
      {"height", (lv_anim_exec_xcb_t) lv_obj_set_height},
      {"opa", anim_opa_cb},
      {"bg_opa", anim_bg_opa_cb},
      {"text_opa", anim_text_opa_cb},
      {"tx", anim_translate_x_cb},
      {"translate_x", anim_translate_x_cb},
      {"ty", anim_translate_y_cb},
      {"translate_y", anim_translate_y_cb},
      {"zoom_x", anim_scale_x_cb},
      {"scale_x", anim_scale_x_cb},
      {"zoom_y", anim_scale_y_cb},
      {"scale_y", anim_scale_y_cb},
      {"angle", anim_rotation_cb},
      {"rotation", anim_rotation_cb},
      {nullptr, nullptr},
  };
  return props;
}

static const LuaAnimProp *find_anim_prop(const char *name) {
  if (name == nullptr) return nullptr;
  for (const LuaAnimProp *prop = anim_props(); prop->name != nullptr; prop++) {
    if (strcmp(prop->name, name) == 0) return prop;
  }
  return nullptr;
}

// lv.anim_new(obj, prop) -> anim，未知 prop 直接报错，免得静默成 no-op
static int l_anim_new(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) {
    lua_pushnil(L);
    return 1;
  }

  const char *prop_name = luaL_checkstring(L, 2);
  const LuaAnimProp *prop = find_anim_prop(prop_name);
  if (prop == nullptr) {
    return luaL_error(L, "unknown anim prop: %s", prop_name);
  }

  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr || !ctx->alive) {
    lua_pushnil(L);
    return 1;
  }

  // lv_anim_init 只清零并初始化这个结构体本身，不碰 LVGL 的动画链表，可以在 Lua 任务上做
  auto *anim = new lv_anim_t;
  lv_anim_init(anim);
  lv_anim_set_var(anim, obj);
  lv_anim_set_exec_cb(anim, prop->cb);
  ctx->anims.insert(anim);

  lua_pushlightuserdata(L, anim);
  return 1;
}

struct LuaAnimPath {
  const char *name;
  lv_anim_path_cb_t cb;
};

// 同样是局部静态：函数指针交叉转换放在动态初始化里做
static const LuaAnimPath *anim_paths() {
  static const LuaAnimPath paths[] = {
      {"linear", lv_anim_path_linear},
      {"ease_in", lv_anim_path_ease_in},
      {"ease_out", lv_anim_path_ease_out},
      {"ease_in_out", lv_anim_path_ease_in_out},
      {"overshoot", lv_anim_path_overshoot},
      {"bounce", lv_anim_path_bounce},
      {"step", lv_anim_path_step},
      {"bezier", lv_anim_path_custom_bezier3},
      {nullptr, nullptr},
  };
  return paths;
}

static const LuaAnimPath *find_anim_path(const char *name) {
  if (name == nullptr) return nullptr;
  for (const LuaAnimPath *path = anim_paths(); path->name != nullptr; path++) {
    if (strcmp(path->name, name) == 0) return path;
  }
  return nullptr;
}

// lv.anim_set_path(anim, name[, x1, y1, x2, y2])
//
// name 取上表；"bezier" 时后四个参数是 0..1 的浮点控制点（允许 >1 做超调），这里替调用方
// 换算成 LVGL 的 1/1024 定点——直接暴露 lv_anim_set_bezier3_param 的话，Lua 侧得写
// 338 才能表达 0.33，写成 0 会静默退化成直线。lv_anim_init 的默认曲线是 linear。
static int l_anim_set_path(lua_State *L) {
  auto *anim = static_cast<lv_anim_t *>(lua_touserdata(L, 1));
  if (anim == nullptr) return 0;

  const char *name = luaL_checkstring(L, 2);
  const LuaAnimPath *path = find_anim_path(name);
  if (path == nullptr) {
    return luaL_error(L, "unknown anim path: %s", name);
  }

  bool custom = path->cb == lv_anim_path_custom_bezier3;
  int16_t points[4] = {0, 0, 0, 0};
  if (custom) {
    if (lua_isnoneornil(L, 3)) {
      return luaL_error(L, "anim path 'bezier' needs x1, y1, x2, y2");
    }
    for (int i = 0; i < 4; i++) {
      double value = luaL_checknumber(L, 3 + i);
      if (value < -4.0 || value > 4.0) {
        return luaL_error(L, "anim bezier control point out of range: %.3f", value);
      }
      points[i] = (int16_t) lround(value * (double) LV_BEZIER_VAL_MAX);
    }
  }

  // 只改模板结构体自身，不动 LVGL 的动画链表，可以在 Lua 任务上直接做
  lv_anim_set_path_cb(anim, path->cb);
  if (custom) {
    lv_anim_set_bezier3_param(anim, points[0], points[1], points[2], points[3]);
  }
  return 0;
}

// lv.anim_del(obj[, prop]) -> bool，省略 prop 时删掉该对象上的全部动画
static int l_anim_del(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) {
    lua_pushboolean(L, false);
    return 1;
  }

  lv_anim_exec_xcb_t exec_cb = nullptr;
  if (!lua_isnoneornil(L, 2)) {
    const char *prop_name = luaL_checkstring(L, 2);
    const LuaAnimProp *prop = find_anim_prop(prop_name);
    if (prop == nullptr) {
      return luaL_error(L, "unknown anim prop: %s", prop_name);
    }
    exec_cb = prop->cb;
  }

  bool deleted = lvgl_call_ret([=]() -> bool { return lv_anim_delete(obj, exec_cb); });
  lua_pushboolean(L, deleted);
  return 1;
}

static int l_btnmatrix_get_selected_btn(lua_State *L) {
  const lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  uint16_t res = lvgl_call_ret([=]() -> uint16_t {
    return lv_btnmatrix_get_selected_btn(obj);
  });
  lua_pushinteger(L, (lua_Integer) res);
  return 1;
}

static int l_btnmatrix_get_btn_text(lua_State *L) {
  const lv_obj_t *obj = check_obj(L, 1);
  uint16_t btn_id = (uint16_t) luaL_checkinteger(L, 2);
  if (obj == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  const char *res = lvgl_call_ret([=]() -> const char * {
    return lv_btnmatrix_get_btn_text(obj, btn_id);
  });
  if (res) {
    lua_pushstring(L, res);
  } else {
    lua_pushnil(L);
  }
  return 1;
}

static int l_btnmatrix_get_map(lua_State *L) {
  const lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  const char * const *map = lvgl_call_ret([=]() -> const char * const * {
    return lv_btnmatrix_get_map(obj);
  });
  if (map == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  lua_newtable(L);
  int idx = 1;
  for (int i = 0; map[i] != nullptr; i++) {
    lua_pushstring(L, map[i]);
    lua_seti(L, -2, idx++);
  }
  return 1;
}

#if LV_USE_OBSERVER
// Lua 侧的 subject：lv.subject_int(初值) 返回 lightuserdata，正好能直接当
// lv_slider_bind_value / lv_spinbox_bind_value / lv_roller_bind_value 的
// lv_subject_t* 参数（生成的绑定用 lua_touserdata 取指针）。生命周期挂在
// LuaLvglContext 上，脚本结束时统一删除，顺带解绑挂在控件上的 observer。
static lv_subject_t *check_subject(lua_State *L, int idx) {
  if (!lua_islightuserdata(L, idx)) return nullptr;
  auto *subject = static_cast<lv_subject_t *>(lua_touserdata(L, idx));
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (subject == nullptr || ctx == nullptr || ctx->subjects.count(subject) == 0) return nullptr;
  return subject;
}

static int l_subject_int(lua_State *L) {
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  int32_t init = (int32_t) luaL_optinteger(L, 1, 0);
  lv_subject_t *subject = lvgl_call_ret([=]() -> lv_subject_t * {
    lv_subject_t *created = lv_subject_create(LV_SUBJECT_TYPE_INT);
    if (created != nullptr) lv_subject_set_int(created, init);
    return created;
  });
  if (subject == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  ctx->subjects.insert(subject);
  lua_pushlightuserdata(L, subject);
  return 1;
}

static int l_subject_set(lua_State *L) {
  lv_subject_t *subject = check_subject(L, 1);
  if (subject == nullptr) return 0;
  int32_t value = (int32_t) luaL_checkinteger(L, 2);
  lvgl_call_void([=]() { lv_subject_set_int(subject, value); });
  return 0;
}

static int l_subject_get(lua_State *L) {
  lv_subject_t *subject = check_subject(L, 1);
  if (subject == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  int32_t value = lvgl_call_ret([=]() -> int32_t { return lv_subject_get_int(subject); });
  lua_pushinteger(L, value);
  return 1;
}
#endif  // LV_USE_OBSERVER

#if LV_USE_CANVAS
// 画布的缓冲由 C 侧申请、画布删除时释放，Lua 不用自己传指针。
static void canvas_draw_buf_delete_cb(lv_event_t *event) {
  auto *draw_buf = static_cast<lv_draw_buf_t *>(lv_event_get_user_data(event));
  if (draw_buf != nullptr) lv_draw_buf_destroy(draw_buf);
}

// lv.canvas_create_mem(parent, w, h [, color_format]) -> canvas
static int l_canvas_create_mem(lua_State *L) {
  lv_obj_t *parent = check_obj(L, 1);
  int32_t w = (int32_t) luaL_checkinteger(L, 2);
  int32_t h = (int32_t) luaL_checkinteger(L, 3);
  lv_color_format_t cf = LV_COLOR_FORMAT_RGB565;
  if (!lua_isnoneornil(L, 4)) cf = (lv_color_format_t) luaL_checkinteger(L, 4);
  if (w <= 0 || h <= 0) {
    lua_pushnil(L);
    return 1;
  }
  lv_obj_t *canvas = lvgl_call_ret([=]() -> lv_obj_t * {
    lv_obj_t *obj = lv_canvas_create(parent);
    if (obj == nullptr) return nullptr;
    lv_draw_buf_t *draw_buf = lv_draw_buf_create((uint32_t) w, (uint32_t) h, cf, 0);
    if (draw_buf == nullptr) {
      lv_obj_del(obj);
      return nullptr;
    }
    lv_canvas_set_draw_buf(obj, draw_buf);
    lv_obj_add_event_cb(obj, canvas_draw_buf_delete_cb, LV_EVENT_DELETE, draw_buf);
    return obj;
  });
  if (canvas == nullptr) {
    lua_pushnil(L);
    return 1;
  }
  lua_pushlightuserdata(L, canvas);
  return 1;
}

// lv.canvas_copy_from(dst, src, x, y)：把 src 画布整块贴到 dst 的 (x, y)
static int l_canvas_copy_from(lua_State *L) {
  lv_obj_t *dst = check_obj(L, 1);
  lv_obj_t *src = check_obj(L, 2);
  if (dst == nullptr || src == nullptr) return 0;
  int32_t x = (int32_t) luaL_checkinteger(L, 3);
  int32_t y = (int32_t) luaL_checkinteger(L, 4);
  lvgl_call_void([=]() {
    lv_draw_buf_t *src_buf = lv_canvas_get_draw_buf(src);
    if (src_buf == nullptr) return;
    lv_area_t area;
    area.x1 = x;
    area.y1 = y;
    area.x2 = x + (int32_t) src_buf->header.w - 1;
    area.y2 = y + (int32_t) src_buf->header.h - 1;
    lv_canvas_copy_buf(dst, &area, src_buf, nullptr);
  });
  return 0;
}

// lv.canvas_draw_rect(canvas, x, y, w, h [, radius [, color [, opa]]])：
// 用 LVGL 绘制管线在画布上画一个矩形，内部完成 init_layer/finish_layer。
static int l_canvas_draw_rect(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t x = (int32_t) luaL_checkinteger(L, 2);
  int32_t y = (int32_t) luaL_checkinteger(L, 3);
  int32_t w = (int32_t) luaL_checkinteger(L, 4);
  int32_t h = (int32_t) luaL_checkinteger(L, 5);
  int32_t radius = (int32_t) luaL_optinteger(L, 6, 0);
  uint32_t color = (uint32_t) luaL_optinteger(L, 7, 0xFFFFFF);
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 8, LV_OPA_COVER);
  if (w <= 0 || h <= 0) return 0;
  lvgl_call_void([=]() {
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_hex(color);
    dsc.bg_opa = opa;
    dsc.radius = radius;
    lv_area_t area;
    area.x1 = x;
    area.y1 = y;
    area.x2 = x + w - 1;
    area.y2 = y + h - 1;
    lv_draw_rect(&layer, &dsc, &area);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}

// 下面几个原语是同一套路：init_layer → 填 dsc → lv_draw_* → finish_layer。
// 每次调用都会各起一个 layer 并在结束时等绘制完成，元素多时优先考虑改成一次性绘制。

// lv.canvas_draw_text(canvas, x, y, text [, color [, opa [, font]]])
// font 传 lv.font_load(...) 的返回值，省略则用 lv_font_get_default()。
static int l_canvas_draw_text(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t x = (int32_t) luaL_checkinteger(L, 2);
  int32_t y = (int32_t) luaL_checkinteger(L, 3);
  size_t len = 0;
  const char *text = luaL_checklstring(L, 4, &len);
  uint32_t color = (uint32_t) luaL_optinteger(L, 5, 0xFFFFFF);
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 6, LV_OPA_COVER);
  const lv_font_t *font = nullptr;
  if (lua_islightuserdata(L, 7)) {
    font = static_cast<const lv_font_t *>(lua_touserdata(L, 7));
  }
  std::string text_copy(text != nullptr ? text : "", len);

  lvgl_call_void([=]() {
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text = text_copy.c_str();
    dsc.font = font != nullptr ? font : lv_font_get_default();
    dsc.color = lv_color_hex(color);
    dsc.opa = opa;

    // text_length 是"字符数"不是字节数，UTF-8 中文不能按 len 填，留 0 表示画到 '\0'
    lv_point_t size;
    lv_text_get_size(&size, dsc.text, dsc.font, dsc.letter_space, dsc.line_space, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);

    lv_area_t area;
    area.x1 = x;
    area.y1 = y;
    area.x2 = x + size.x - 1;
    area.y2 = y + size.y - 1;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_label(&layer, &dsc, &area);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}

// lv.canvas_draw_line(canvas, x1, y1, x2, y2 [, width [, color [, opa [, round]]]])
static int l_canvas_draw_line(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t x1 = (int32_t) luaL_checkinteger(L, 2);
  int32_t y1 = (int32_t) luaL_checkinteger(L, 3);
  int32_t x2 = (int32_t) luaL_checkinteger(L, 4);
  int32_t y2 = (int32_t) luaL_checkinteger(L, 5);
  int32_t width = (int32_t) luaL_optinteger(L, 6, 1);
  uint32_t color = (uint32_t) luaL_optinteger(L, 7, 0xFFFFFF);
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 8, LV_OPA_COVER);
  bool round = lua_toboolean(L, 9);

  lvgl_call_void([=]() {
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.p1.x = x1;
    dsc.p1.y = y1;
    dsc.p2.x = x2;
    dsc.p2.y = y2;
    dsc.width = width < 1 ? 1 : width;
    dsc.color = lv_color_hex(color);
    dsc.opa = opa;
    dsc.round_start = round ? 1 : 0;
    dsc.round_end = round ? 1 : 0;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_line(&layer, &dsc);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}

// lv.canvas_draw_arc(canvas, cx, cy, radius, start_angle, end_angle [, width [, color [, opa [, rounded]]]])
// 角度按 LVGL 约定：0° 在 3 点方向，90° 在 6 点方向。
static int l_canvas_draw_arc(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t cx = (int32_t) luaL_checkinteger(L, 2);
  int32_t cy = (int32_t) luaL_checkinteger(L, 3);
  int32_t radius = (int32_t) luaL_checkinteger(L, 4);
  int32_t start_angle = (int32_t) luaL_checkinteger(L, 5);
  int32_t end_angle = (int32_t) luaL_checkinteger(L, 6);
  int32_t width = (int32_t) luaL_optinteger(L, 7, 1);
  uint32_t color = (uint32_t) luaL_optinteger(L, 8, 0xFFFFFF);
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 9, LV_OPA_COVER);
  bool rounded = lua_toboolean(L, 10);

  lvgl_call_void([=]() {
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.center.x = cx;
    dsc.center.y = cy;
    dsc.radius = (uint16_t) (radius < 0 ? 0 : radius);
    dsc.start_angle = start_angle;
    dsc.end_angle = end_angle;
    dsc.width = width < 1 ? 1 : width;
    dsc.color = lv_color_hex(color);
    dsc.opa = opa;
    dsc.rounded = rounded ? 1 : 0;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_arc(&layer, &dsc);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}

// lv.canvas_draw_image(canvas, x, y, src [, opa])
// src 和 lv.img_set_src 一样：文件路径（相对路径按脚本目录解析）或 lightuserdata 指针。
static int l_canvas_draw_image(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t x = (int32_t) luaL_checkinteger(L, 2);
  int32_t y = (int32_t) luaL_checkinteger(L, 3);

  const void *src = nullptr;
  std::string normalized_path;
  if (lua_isstring(L, 4)) {
    normalized_path = normalize_lvgl_fs_path(L, lua_tostring(L, 4));
    src = normalized_path.c_str();
  } else if (lua_islightuserdata(L, 4)) {
    src = lua_touserdata(L, 4);
  }
  if (src == nullptr) return 0;
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 5, LV_OPA_COVER);

  lvgl_call_void([=]() {
    const void *resolved_src = normalized_path.empty() ? src : normalized_path.c_str();
    lv_image_header_t header;
    if (lv_image_decoder_get_info(resolved_src, &header) != LV_RESULT_OK) return;

    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = resolved_src;
    dsc.opa = opa;

    lv_area_t area;
    area.x1 = x;
    area.y1 = y;
    area.x2 = x + (int32_t) header.w - 1;
    area.y2 = y + (int32_t) header.h - 1;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_image(&layer, &dsc, &area);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}

// lv.canvas_draw_triangle(canvas, x1, y1, x2, y2, x3, y3 [, color [, opa]])
static int l_canvas_draw_triangle(lua_State *L) {
  lv_obj_t *canvas = check_obj(L, 1);
  if (canvas == nullptr) return 0;
  int32_t px[3];
  int32_t py[3];
  for (int i = 0; i < 3; i++) {
    px[i] = (int32_t) luaL_checkinteger(L, 2 + i * 2);
    py[i] = (int32_t) luaL_checkinteger(L, 3 + i * 2);
  }
  uint32_t color = (uint32_t) luaL_optinteger(L, 8, 0xFFFFFF);
  lv_opa_t opa = (lv_opa_t) luaL_optinteger(L, 9, LV_OPA_COVER);

  lvgl_call_void([=]() {
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    for (int i = 0; i < 3; i++) {
      dsc.p[i].x = px[i];
      dsc.p[i].y = py[i];
    }
    dsc.color = lv_color_hex(color);
    dsc.opa = opa;

    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_triangle(&layer, &dsc);
    lv_canvas_finish_layer(canvas, &layer);
  });
  return 0;
}
#endif  // LV_USE_CANVAS

static void set_int_field(lua_State *L, const char *name, int value) {
  lua_pushinteger(L, value);
  lua_setfield(L, -2, name);
}

// lv.obj_clean() / lv.obj_del() from Lua hit the same keyboard/textarea hazard as our own
// page wipe (see detach_keyboards), so route them through the detaching versions. The
// generated bindings in lua_lvgl_gen.h call lv_obj_clean()/lv_obj_del() directly and are
// replaced by these two when the `lvgl` table is built.
static int l_obj_clean_safe(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;
  lvgl_call_void([obj]() {
    if (!lv_obj_is_valid(obj)) return;
    detach_keyboards(obj);
    lv_obj_clean(obj);
  });
  return 0;
}

static int l_obj_del_safe(lua_State *L) {
  lv_obj_t *obj = check_obj(L, 1);
  if (obj == nullptr) return 0;
  lvgl_call_void([obj]() {
    if (!lv_obj_is_valid(obj)) return;
    detach_keyboards(obj);
    // Deleting a textarea on its own leaves a *sibling* keyboard pointing at it, so detach
    // the keyboards under the same parent as well.
    if (lv_obj_check_type(obj, &lv_textarea_class)) {
      lv_obj_t *parent = lv_obj_get_parent(obj);
      if (parent != nullptr) detach_keyboards(parent);
    }
    lv_obj_del(obj);
  });
  return 0;
}

void register_lvgl_api(lua_State *L, const std::string &script_path) {
  std::string app_dir = dir_from_path(script_path);
  set_script_dir(L, app_dir);

  auto *ctx = new LuaLvglContext;
  ctx->queue = xQueueCreate(16, sizeof(LuaLvglMsg));
  ctx->alive = true;
  ctx->script_path = script_path;
  set_lvgl_ctx(L, ctx);

  lua_newtable(L);  // lvgl
  lua_pushcfunction(L, l_app_page);
  lua_setfield(L, -2, "app_page");
  lua_pushcfunction(L, l_poll_events);
  lua_setfield(L, -2, "poll_events");
  lua_pushcfunction(L, l_batch_begin);
  lua_setfield(L, -2, "batch_begin");
  lua_pushcfunction(L, l_batch_end);
  lua_setfield(L, -2, "batch_end");

  register_lvgl_gen(L);

  lua_pushcfunction(L, l_anim_new);
  lua_setfield(L, -2, "anim_new");
  lua_pushcfunction(L, l_anim_del);
  lua_setfield(L, -2, "anim_del");
  lua_pushcfunction(L, l_anim_set_path);
  lua_setfield(L, -2, "anim_set_path");

  lua_pushcfunction(L, l_obj_add_event_cb);
  lua_setfield(L, -2, "obj_add_event_cb");
  lua_pushcfunction(L, l_event_get_code);
  lua_setfield(L, -2, "event_get_code");
  lua_pushcfunction(L, l_event_get_target);
  lua_setfield(L, -2, "event_get_target");
  lua_pushcfunction(L, l_event_get_user_data);
  lua_setfield(L, -2, "event_get_user_data");
  lua_pushcfunction(L, l_indev_get_act);
  lua_setfield(L, -2, "indev_get_act");
  lua_pushcfunction(L, l_indev_get_gesture_dir);
  lua_setfield(L, -2, "indev_get_gesture_dir");
  lua_pushcfunction(L, l_indev_get_point);
  lua_setfield(L, -2, "indev_get_point");
  lua_pushcfunction(L, l_btn_set_text);
  lua_setfield(L, -2, "btn_set_text");
  lua_pushcfunction(L, l_label_set_text_fmt);
  lua_setfield(L, -2, "label_set_text_fmt");
  lua_pushcfunction(L, l_dropdown_get_selected_str);
  lua_setfield(L, -2, "dropdown_get_selected_str");
  lua_pushcfunction(L, l_obj_center);
  lua_setfield(L, -2, "obj_center");
  lua_pushcfunction(L, l_img_set_src);
  lua_setfield(L, -2, "img_set_src");
  lua_pushcfunction(L, l_obj_set_style_pad_all);
  lua_setfield(L, -2, "obj_set_style_pad_all");
  lua_pushcfunction(L, l_obj_set_style_pad_hor);
  lua_setfield(L, -2, "obj_set_style_pad_hor");
  lua_pushcfunction(L, l_obj_set_style_pad_ver);
  lua_setfield(L, -2, "obj_set_style_pad_ver");
  lua_pushcfunction(L, l_obj_set_style_pad_gap);
  lua_setfield(L, -2, "obj_set_style_pad_gap");
  lua_pushcfunction(L, l_obj_set_style_size);
  lua_setfield(L, -2, "obj_set_style_size");
  lua_pushcfunction(L, l_font_load);
  lua_setfield(L, -2, "font_load");
  lua_pushcfunction(L, l_font_set_fallback);
  lua_setfield(L, -2, "font_set_fallback");
  lua_pushcfunction(L, l_font_get_fallback);
  lua_setfield(L, -2, "font_get_fallback");
  lua_pushcfunction(L, l_font_free);
  lua_setfield(L, -2, "font_free");
  lua_pushcfunction(L, l_timer_create);
  lua_setfield(L, -2, "timer_create");
  lua_pushcfunction(L, l_timer_del);
  lua_setfield(L, -2, "timer_del");
  lua_pushcfunction(L, l_btnmatrix_get_selected_btn);
  lua_setfield(L, -2, "btnmatrix_get_selected_btn");
  lua_pushcfunction(L, l_btnmatrix_get_btn_text);
  lua_setfield(L, -2, "btnmatrix_get_btn_text");
  lua_pushcfunction(L, l_btnmatrix_get_map);
  lua_setfield(L, -2, "btnmatrix_get_map");
#if LV_USE_OBSERVER
  lua_pushcfunction(L, l_subject_int);
  lua_setfield(L, -2, "subject_int");
  lua_pushcfunction(L, l_subject_set);
  lua_setfield(L, -2, "subject_set");
  lua_pushcfunction(L, l_subject_get);
  lua_setfield(L, -2, "subject_get");
#endif
#if LV_USE_CANVAS
  lua_pushcfunction(L, l_canvas_create_mem);
  lua_setfield(L, -2, "canvas_create_mem");
  lua_pushcfunction(L, l_canvas_copy_from);
  lua_setfield(L, -2, "canvas_copy_from");
  lua_pushcfunction(L, l_canvas_draw_rect);
  lua_setfield(L, -2, "canvas_draw_rect");
  lua_pushcfunction(L, l_canvas_draw_line);
  lua_setfield(L, -2, "canvas_draw_line");
  lua_pushcfunction(L, l_canvas_draw_arc);
  lua_setfield(L, -2, "canvas_draw_arc");
  lua_pushcfunction(L, l_canvas_draw_text);
  lua_setfield(L, -2, "canvas_draw_text");
  lua_pushcfunction(L, l_canvas_draw_image);
  lua_setfield(L, -2, "canvas_draw_image");
  lua_pushcfunction(L, l_canvas_draw_triangle);
  lua_setfield(L, -2, "canvas_draw_triangle");
#endif
  // align constants
  set_int_field(L, "ALIGN_CENTER", LV_ALIGN_CENTER);
  set_int_field(L, "ALIGN_TOP_LEFT", LV_ALIGN_TOP_LEFT);
  set_int_field(L, "ALIGN_TOP_MID", LV_ALIGN_TOP_MID);
  set_int_field(L, "ALIGN_TOP_RIGHT", LV_ALIGN_TOP_RIGHT);
  set_int_field(L, "ALIGN_LEFT_MID", LV_ALIGN_LEFT_MID);
  set_int_field(L, "ALIGN_RIGHT_MID", LV_ALIGN_RIGHT_MID);
  set_int_field(L, "ALIGN_BOTTOM_LEFT", LV_ALIGN_BOTTOM_LEFT);
  set_int_field(L, "ALIGN_BOTTOM_MID", LV_ALIGN_BOTTOM_MID);
  set_int_field(L, "ALIGN_BOTTOM_RIGHT", LV_ALIGN_BOTTOM_RIGHT);

  // flags
  set_int_field(L, "FLAG_HIDDEN", LV_OBJ_FLAG_HIDDEN);
  set_int_field(L, "FLAG_CLICKABLE", LV_OBJ_FLAG_CLICKABLE);
  set_int_field(L, "FLAG_CLICK_FOCUSABLE", LV_OBJ_FLAG_CLICK_FOCUSABLE);
  set_int_field(L, "FLAG_CHECKABLE", LV_OBJ_FLAG_CHECKABLE);
  set_int_field(L, "FLAG_SCROLLABLE", LV_OBJ_FLAG_SCROLLABLE);
  set_int_field(L, "FLAG_SCROLL_ELASTIC", LV_OBJ_FLAG_SCROLL_ELASTIC);
  set_int_field(L, "FLAG_SCROLL_MOMENTUM", LV_OBJ_FLAG_SCROLL_MOMENTUM);
  set_int_field(L, "FLAG_SCROLL_ONE", LV_OBJ_FLAG_SCROLL_ONE);
  set_int_field(L, "FLAG_SCROLL_CHAIN_HOR", LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
  set_int_field(L, "FLAG_SCROLL_CHAIN_VER", LV_OBJ_FLAG_SCROLL_CHAIN_VER);
  set_int_field(L, "FLAG_SCROLL_CHAIN", LV_OBJ_FLAG_SCROLL_CHAIN);
  set_int_field(L, "FLAG_SCROLL_ON_FOCUS", LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  set_int_field(L, "FLAG_SCROLL_WITH_ARROW", LV_OBJ_FLAG_SCROLL_WITH_ARROW);
  set_int_field(L, "FLAG_SNAPPABLE", LV_OBJ_FLAG_SNAPPABLE);
  set_int_field(L, "FLAG_PRESS_LOCK", LV_OBJ_FLAG_PRESS_LOCK);
  set_int_field(L, "FLAG_EVENT_BUBBLE", LV_OBJ_FLAG_EVENT_BUBBLE);
  set_int_field(L, "FLAG_GESTURE_BUBBLE", LV_OBJ_FLAG_GESTURE_BUBBLE);
  set_int_field(L, "FLAG_ADV_HITTEST", LV_OBJ_FLAG_ADV_HITTEST);
  set_int_field(L, "FLAG_IGNORE_LAYOUT", LV_OBJ_FLAG_IGNORE_LAYOUT);
  set_int_field(L, "FLAG_FLOATING", LV_OBJ_FLAG_FLOATING);
  set_int_field(L, "FLAG_OVERFLOW_VISIBLE", LV_OBJ_FLAG_OVERFLOW_VISIBLE);
  set_int_field(L, "FLAG_LAYOUT_1", LV_OBJ_FLAG_LAYOUT_1);
  set_int_field(L, "FLAG_LAYOUT_2", LV_OBJ_FLAG_LAYOUT_2);
  set_int_field(L, "FLAG_WIDGET_1", LV_OBJ_FLAG_WIDGET_1);
  set_int_field(L, "FLAG_WIDGET_2", LV_OBJ_FLAG_WIDGET_2);
  set_int_field(L, "FLAG_USER_1", LV_OBJ_FLAG_USER_1);
  set_int_field(L, "FLAG_USER_2", LV_OBJ_FLAG_USER_2);
  set_int_field(L, "FLAG_USER_3", LV_OBJ_FLAG_USER_3);
  set_int_field(L, "FLAG_USER_4", LV_OBJ_FLAG_USER_4);

  // state
  set_int_field(L, "STATE_DEFAULT", LV_STATE_DEFAULT);
  set_int_field(L, "STATE_CHECKED", LV_STATE_CHECKED);
  set_int_field(L, "STATE_FOCUSED", LV_STATE_FOCUSED);
  set_int_field(L, "STATE_PRESSED", LV_STATE_PRESSED);
  set_int_field(L, "STATE_DISABLED", LV_STATE_DISABLED);

  // part
  set_int_field(L, "PART_MAIN", LV_PART_MAIN);
  set_int_field(L, "PART_SCROLLBAR", LV_PART_SCROLLBAR);
  set_int_field(L, "PART_INDICATOR", LV_PART_INDICATOR);
  set_int_field(L, "PART_ITEMS", LV_PART_ITEMS);
  set_int_field(L, "PART_KNOB", LV_PART_KNOB);

  // anim
  set_int_field(L, "ANIM_OFF", LV_ANIM_OFF);
  set_int_field(L, "ANIM_ON", LV_ANIM_ON);

  // dir
  set_int_field(L, "DIR_NONE", LV_DIR_NONE);
  set_int_field(L, "DIR_LEFT", LV_DIR_LEFT);
  set_int_field(L, "DIR_RIGHT", LV_DIR_RIGHT);
  set_int_field(L, "DIR_TOP", LV_DIR_TOP);
  set_int_field(L, "DIR_BOTTOM", LV_DIR_BOTTOM);
  set_int_field(L, "DIR_HOR", LV_DIR_HOR);
  set_int_field(L, "DIR_VER", LV_DIR_VER);
  set_int_field(L, "DIR_ALL", LV_DIR_ALL);

  // layout
  set_int_field(L, "LAYOUT_FLEX", LV_LAYOUT_FLEX);

  // flex flow
  set_int_field(L, "FLEX_FLOW_ROW", LV_FLEX_FLOW_ROW);
  set_int_field(L, "FLEX_FLOW_COLUMN", LV_FLEX_FLOW_COLUMN);
  set_int_field(L, "FLEX_FLOW_ROW_WRAP", LV_FLEX_FLOW_ROW_WRAP);
  set_int_field(L, "FLEX_FLOW_ROW_REVERSE", LV_FLEX_FLOW_ROW_REVERSE);
  set_int_field(L, "FLEX_FLOW_ROW_WRAP_REVERSE", LV_FLEX_FLOW_ROW_WRAP_REVERSE);
  set_int_field(L, "FLEX_FLOW_COLUMN_WRAP", LV_FLEX_FLOW_COLUMN_WRAP);
  set_int_field(L, "FLEX_FLOW_COLUMN_REVERSE", LV_FLEX_FLOW_COLUMN_REVERSE);
  set_int_field(L, "FLEX_FLOW_COLUMN_WRAP_REVERSE", LV_FLEX_FLOW_COLUMN_WRAP_REVERSE);

  // flex align
  set_int_field(L, "FLEX_ALIGN_START", LV_FLEX_ALIGN_START);
  set_int_field(L, "FLEX_ALIGN_END", LV_FLEX_ALIGN_END);
  set_int_field(L, "FLEX_ALIGN_CENTER", LV_FLEX_ALIGN_CENTER);
  set_int_field(L, "FLEX_ALIGN_SPACE_EVENLY", LV_FLEX_ALIGN_SPACE_EVENLY);
  set_int_field(L, "FLEX_ALIGN_SPACE_AROUND", LV_FLEX_ALIGN_SPACE_AROUND);
  set_int_field(L, "FLEX_ALIGN_SPACE_BETWEEN", LV_FLEX_ALIGN_SPACE_BETWEEN);

  // opacity
  set_int_field(L, "OPA_TRANSP", LV_OPA_TRANSP);
  set_int_field(L, "OPA_COVER", LV_OPA_COVER);

  // gradient
  set_int_field(L, "GRAD_DIR_NONE", LV_GRAD_DIR_NONE);
  set_int_field(L, "GRAD_DIR_VER", LV_GRAD_DIR_VER);
  set_int_field(L, "GRAD_DIR_HOR", LV_GRAD_DIR_HOR);

  // border side
  set_int_field(L, "BORDER_SIDE_NONE", LV_BORDER_SIDE_NONE);
  set_int_field(L, "BORDER_SIDE_BOTTOM", LV_BORDER_SIDE_BOTTOM);
  set_int_field(L, "BORDER_SIDE_TOP", LV_BORDER_SIDE_TOP);
  set_int_field(L, "BORDER_SIDE_LEFT", LV_BORDER_SIDE_LEFT);
  set_int_field(L, "BORDER_SIDE_RIGHT", LV_BORDER_SIDE_RIGHT);
  set_int_field(L, "BORDER_SIDE_FULL", LV_BORDER_SIDE_FULL);
  set_int_field(L, "BORDER_SIDE_INTERNAL", LV_BORDER_SIDE_INTERNAL);

  // text decor
  set_int_field(L, "TEXT_DECOR_NONE", LV_TEXT_DECOR_NONE);
  set_int_field(L, "TEXT_DECOR_UNDERLINE", LV_TEXT_DECOR_UNDERLINE);
  set_int_field(L, "TEXT_DECOR_STRIKETHROUGH", LV_TEXT_DECOR_STRIKETHROUGH);

  // base dir
  set_int_field(L, "BASE_DIR_LTR", LV_BASE_DIR_LTR);
  set_int_field(L, "BASE_DIR_RTL", LV_BASE_DIR_RTL);
  set_int_field(L, "BASE_DIR_AUTO", LV_BASE_DIR_AUTO);
  set_int_field(L, "BASE_DIR_NEUTRAL", LV_BASE_DIR_NEUTRAL);
  set_int_field(L, "BASE_DIR_WEAK", LV_BASE_DIR_WEAK);

  // blend mode
  set_int_field(L, "BLEND_MODE_NORMAL", LV_BLEND_MODE_NORMAL);
  set_int_field(L, "BLEND_MODE_ADDITIVE", LV_BLEND_MODE_ADDITIVE);
  set_int_field(L, "BLEND_MODE_SUBTRACTIVE", LV_BLEND_MODE_SUBTRACTIVE);
  set_int_field(L, "BLEND_MODE_MULTIPLY", LV_BLEND_MODE_MULTIPLY);
  set_int_field(L, "BLEND_MODE_DIFFERENCE", LV_BLEND_MODE_DIFFERENCE);

  // text align
  set_int_field(L, "TEXT_ALIGN_LEFT", LV_TEXT_ALIGN_LEFT);
  set_int_field(L, "TEXT_ALIGN_CENTER", LV_TEXT_ALIGN_CENTER);
  set_int_field(L, "TEXT_ALIGN_RIGHT", LV_TEXT_ALIGN_RIGHT);
  set_int_field(L, "TEXT_ALIGN_AUTO", LV_TEXT_ALIGN_AUTO);

  // events
  set_int_field(L, "EVENT_ALL", LV_EVENT_ALL);
  set_int_field(L, "EVENT_PRESSED", LV_EVENT_PRESSED);
  set_int_field(L, "EVENT_PRESSING", LV_EVENT_PRESSING);
  set_int_field(L, "EVENT_RELEASED", LV_EVENT_RELEASED);
  set_int_field(L, "EVENT_CLICKED", LV_EVENT_CLICKED);
  set_int_field(L, "EVENT_SHORT_CLICKED", LV_EVENT_SHORT_CLICKED);
  set_int_field(L, "EVENT_LONG_PRESSED", LV_EVENT_LONG_PRESSED);
  set_int_field(L, "EVENT_LONG_PRESSED_REPEAT", LV_EVENT_LONG_PRESSED_REPEAT);
  set_int_field(L, "EVENT_VALUE_CHANGED", LV_EVENT_VALUE_CHANGED);
  set_int_field(L, "EVENT_GESTURE", LV_EVENT_GESTURE);
  set_int_field(L, "EVENT_KEY", LV_EVENT_KEY);
  set_int_field(L, "EVENT_FOCUSED", LV_EVENT_FOCUSED);
  set_int_field(L, "EVENT_DEFOCUSED", LV_EVENT_DEFOCUSED);
  set_int_field(L, "EVENT_DELETE", LV_EVENT_DELETE);
  set_int_field(L, "EVENT_SCREEN_UNLOAD_START", LV_EVENT_SCREEN_UNLOAD_START);
  set_int_field(L, "EVENT_SCREEN_LOAD_START", LV_EVENT_SCREEN_LOAD_START);
  set_int_field(L, "EVENT_SCREEN_LOADED", LV_EVENT_SCREEN_LOADED);
  set_int_field(L, "EVENT_SCREEN_UNLOADED", LV_EVENT_SCREEN_UNLOADED);

  // Replace the generated obj_clean/obj_del with the keyboard-safe versions above.
  lua_pushcfunction(L, l_obj_clean_safe);
  lua_setfield(L, -2, "obj_clean");
  lua_pushcfunction(L, l_obj_del_safe);
  lua_setfield(L, -2, "obj_del");

  lua_setglobal(L, "lvgl");

  lua_newtable(L);  // ui
  lua_pushcfunction(L, l_ui_hide_topbar);
  lua_setfield(L, -2, "hide_topbar");
  lua_pushcfunction(L, l_ui_show_topbar);
  lua_setfield(L, -2, "show_topbar");
  lua_pushcfunction(L, l_ui_show_notification);
  lua_setfield(L, -2, "show_notification");
  lua_pushcfunction(L, l_ui_close_notification);
  lua_setfield(L, -2, "close_notification");
  lua_pushcfunction(L, l_ui_ready);
  lua_setfield(L, -2, "ready");
  lua_pushcfunction(L, l_ui_font14);
  lua_setfield(L, -2, "font14");
  lua_setglobal(L, "ui");
}

// Only main.lua owns the app page: init.lua / one-shot scripts share the same directory and
// would otherwise wipe the UI that main.lua is building at the same time.
static void wipe_script_page(LuaLvglContext *ctx) {
  if (ctx == nullptr) return;
  static const char *suffix = "/main.lua";
  const size_t n = 9;
  if (ctx->script_path.size() < n || ctx->script_path.compare(ctx->script_path.size() - n, n, suffix) != 0) {
    return;
  }
  const std::string app_dir = dir_from_path(ctx->script_path);
  lv_obj_t *page = get_app_page(app_dir);
  if (page == nullptr) return;
  // 判活放在 LVGL 任务上，page 在这里只用于“页面没被注销/重建”的指针比较：
  // refresh_external_apps 的 unregister_app_page() + lv_obj_del_async() 会隔着一次
  // lv_timer_handler 把页面删掉，先判活再派发会留下野指针窗口。
  lvgl_call_void([app_dir, page]() {
    if (get_app_page(app_dir) != page) return;
    if (!lv_obj_is_valid(page)) return;
    detach_keyboards(page);
    lv_obj_clean(page);
  });
}

void cleanup_lvgl_api(lua_State *L) {
  LuaLvglContext *ctx = get_lvgl_ctx(L);
  if (ctx == nullptr) return;
  ctx->alive = false;

  // A script that errored or was aborted while inside lv.batch_begin() would otherwise
  // leave the display refresh paused.
  set_lvgl_batch_depth_for_task((void *) xTaskGetCurrentTaskHandle(), 0);
  set_lvgl_batch_paused_for_task((void *) xTaskGetCurrentTaskHandle(), false);
  lvgl_call_void([]() { resume_lvgl_rendering(); });

  for (auto &entry : ctx->timers) {
    LuaTimerCb *cb = entry.second;
    if (cb == nullptr) continue;
    lv_timer_t *timer = cb->timer;
    retire_lua_timer_cb(L, ctx, cb);
    if (timer != nullptr) {
      lvgl_call_void([timer]() {
        lv_timer_set_user_data(timer, nullptr);
        lv_timer_del(timer);
      });
    }
  }
  ctx->timers.clear();

  std::vector<LuaEventCb *> event_cbs(ctx->event_cbs.begin(), ctx->event_cbs.end());
  // 判活 + 摘回调必须在**同一个 LVGL 任务 job** 里完成，不能先在 Lua 任务上把
  // cb->obj 读出来再投递：
  //   Lua 任务读到 obj → 发 job →（主循环跑了一次 lv_timer_handler，控件被删）→ job 执行
  // 删除控件时 lua_event_trampoline 会同步把 cb->obj 置空，但这里手里已经是旧指针，
  // lv_obj_is_valid() 再去遍历已释放内存的 parent 链，就是
  // "EXCVADDR 0x... lv_obj_is_in_widget_tree"（进 USB 读卡器模式 abort_all() 时，
  // 应用收尾 / release_app_page() / 页面 lv_obj_del_async() 都在删控件，很容易撞上）。
  // 在 LVGL 任务上读则天然串行：非空就一定是活对象。
  (void) lvgl_call_ret([event_cbs]() -> int {
    for (LuaEventCb *cb : event_cbs) {
      if (cb == nullptr) continue;
      lv_obj_t *obj = cb->obj;
      struct _lv_event_dsc_t *dsc = cb->dsc;
      if (obj != nullptr && dsc != nullptr && lv_obj_is_valid(obj)) {
        lv_obj_remove_event_dsc(obj, dsc);
      }
      // 控件已经删掉时 trampoline 早就置空过了，这里只是统一收尾。
      cb->obj = nullptr;
      cb->dsc = nullptr;
    }
    return 0;
  });
  for (LuaEventCb *cb : event_cbs) {
    if (cb == nullptr) continue;
    delete_lua_event_cb(L, cb);
  }

  // 动画：LVGL 删控件时不会连带删挂在它上面的动画（只重置滚动动画），脚本退出时不掐掉，
  // 下一帧的 anim_timer 就会去操作已经释放的 var。先按模板的 var/exec_cb 删活对象，再放模板。
  std::vector<lv_anim_t *> anims(ctx->anims.begin(), ctx->anims.end());
  ctx->anims.clear();
  if (!anims.empty()) {
    (void) lvgl_call_ret([anims]() -> int {
      for (lv_anim_t *a : anims) {
        if (a != nullptr) lv_anim_delete(a->var, a->exec_cb);
      }
      return 0;
    });
    for (lv_anim_t *a : anims) delete a;
  }

  // The widgets this script built still reference the fonts/subjects that are freed below.
  // Wipe them first, and also wipe a page that is currently on screen: release_app_page()
  // deliberately keeps a visible page ("never wipe a visible page"), which would leave the
  // renderer dereferencing a freed lv_font_t. A blank page is the better failure mode.
  wipe_script_page(ctx);

  clear_all_font_fallback_refs(ctx);
  for (auto &entry : ctx->fonts) {
    lv_font_t *font = entry.first;
    LuaFontKind kind = entry.second;
    if (font == nullptr) continue;
    lvgl_call_void([=]() {
      switch (kind) {
        case LuaFontKind::BIN:
          lv_binfont_destroy(font);
          break;
        case LuaFontKind::TINY_TTF:
#if LV_USE_TINY_TTF
          lv_tiny_ttf_destroy(font);
#endif
          break;
      }
    });
  }
  ctx->fonts.clear();
#if LV_USE_OBSERVER
  // 先删 subject，它会把挂在控件上的 observer 一起摘掉
  for (lv_subject_t *subject : ctx->subjects) {
    lvgl_call_void([subject]() { lv_subject_delete(subject); });
  }
  ctx->subjects.clear();
#endif
  if (ctx->queue) {
    vQueueDelete(ctx->queue);
    ctx->queue = nullptr;
  }
  sweep_retired_lua_timer_cbs(ctx);
  set_lvgl_ctx(L, nullptr);
  delete ctx;
}

}  // namespace lua_runtime
}  // namespace esphome
#endif
