#pragma once

#include <string>

struct lua_State;
struct _lv_obj_t;
typedef struct _lv_obj_t lv_obj_t;

namespace esphome {
namespace lua_runtime {

void register_app_page(const std::string &app_dir, lv_obj_t *page);
void unregister_app_page(const std::string &app_dir);
bool is_active_app_page();
// 指定对象是不是 Lua 应用页（不是 ESPHome 的 lvgl page）。
// 锁屏恢复时要靠它判断“解锁后要回到的是应用页”：应用页是裸 lv_scr_load 显示的，
// 屏幕上真正切过去要等一帧动画，此时 lv_screen_active() 还停在锁屏/密码页。
bool is_app_page(lv_obj_t *page);
// 反查：应用页对应的应用目录（未登记过返回空串）。锁屏输入备用凭据后，
// 用它判断“锁屏前停在的应用”是不是白名单里的应用。
std::string app_dir_for_page(lv_obj_t *page);
// 该应用页对应的 Lua 应用是否自己调用过 ui.hide_topbar()（true = 应用要求整条隐藏）。
// 解锁恢复时用它尊重应用自己的意愿，而不是无条件显示 compat 状态栏。
bool app_page_topbar_hidden(lv_obj_t *page);
bool active_app_topbar_hidden();
void register_lvgl_api(lua_State *L, const std::string &script_path);
void cleanup_lvgl_api(lua_State *L);
void show_lua_error_on_app_page(const std::string &script_path, const std::string &message);

// Deferred app page launch: on icon click the page is not shown immediately, it is shown
// once the Lua UI reports ready (ui.ready() or the first poll_events) so the renderer never
// sees a half-built page, or after a timeout so a broken script cannot leave the user on
// the home screen. While waiting, a cover animation is shown over the icon and it swallows
// input until the page appears or the launch is cancelled.
bool is_app_page_ready(const std::string &app_dir);
void request_app_page_launch(const std::string &app_dir, lv_obj_t *icon);
// Returns true when a pending launch was actually cancelled (the caller can then restore
// the launched-from page's chrome, e.g. hide the status bar again).
bool cancel_app_page_launch();
void dismiss_launch_cover();
void notify_app_page_ready(const std::string &app_dir);
void tick_app_page_launch();

// App lifecycle helpers: which app page is on screen, and dropping a stopped app's widgets.
std::string active_app_dir();
void release_app_page(const std::string &app_dir);
// True while an app is being launched / has never been foreground yet. The runtime must not
// stop or park it: its page is still being built and is not the active screen yet.
bool is_app_launching(const std::string &app_dir);
// True while a tapped app is waiting to be shown.
bool is_app_launch_pending();
// True while any app is still in its launch window (requested/rebuilt but not foreground
// yet). The app-center refresh uses this to avoid abort_all racing a launch.
bool is_any_app_launching();
// Re-arms a launch request without the cover animation (used when a previous task was
// aborted and the app is restarted by the runtime).
void rearm_app_page_launch(const std::string &app_dir);

// Dispatch LVGL API calls onto the LVGL owner task (main loop task).
void set_lvgl_owner_task(void *task_handle);
void process_lvgl_jobs();

}  // namespace lua_runtime
}  // namespace esphome
