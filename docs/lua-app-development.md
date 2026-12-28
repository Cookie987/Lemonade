# Lua 应用开发指南

本文档面向运行在 LemonadeOS 上的 Lua 应用。当前运行时基于 Lua 5.4，并由固件注入 Lemonade 专用 API、LVGL UI API、HTTP/JSON 模块和简单持久化存储。

## 应用目录

已安装应用位于 SD 卡：

```text
/sdcard/opt/<app_id>/
  manifest.json
  init.lua
  main.lua
  assets/
  lib/
```

常见文件含义：

- `manifest.json`：应用元信息。桌面扫描、应用商店校验和图标加载都会读取它。
- `init.lua`：应用第一次点击时优先异步执行一次，适合做预热或迁移。如不需要请保持文件为空，否则会短暂出现错误页面。
- `main.lua`：应用入口。点击图标时执行，用于创建页面 UI 和进入事件循环。
- `assets/`：图片、字体等资源。LVGL 文件路径支持相对当前脚本目录。
- `lib/`：应用私有 Lua 模块。运行时会把 `<app_dir>/lib/?.lua` 加入 `package.path`。

运行时还会加入 `/sdcard/lib/?.lua`，可放共享库。仓库内示例应用把 `sys.lua` 放在应用自己的 `lib/` 下。

## Manifest

最小示例：

```json
{
  "id": "com.lemonade.hello",
  "name": "Hello",
  "version": "1.0.0",
  "manifest_version": 2,
  "min_api": 1,
  "type": "app",
  "description": "一个 Lemonade Lua 示例应用",
  "author": "Lemonade",
  "platform": ["s3_t"],
  "icon": "assets/icon.png"
}
```

字段说明：

- `id`：应用唯一 ID，建议反向域名，例如 `com.lemonade.calculator`。
- `name`：桌面显示名称。
- `version`：版本号。应用商店会用它判断升级。
- `manifest_version`：manifest 结构版本，当前为 `2`。固件遇到更高的结构版本会拒绝安装。
- `min_api`：应用需要的最低 Lua API level（见 `rtos.api_level`）。缺省视为 `0`，
  兼容任意版本。高于固件当前 API level 的包会在安装和启动时被拒绝并提示更新系统。
- `type`：`"app"`（默认）或 `"lib"`。`lib` 是纯库包：没有图标和页面，不出现在桌面，
  也不会出现在设置的应用管理里；其目录与 `lib/` 子目录会被加入所有应用的
  `package.path`（`require` 可直接加载）。安装位置为 `/sdcard/opt/<id>/`。
- `description`：详情页描述，也会作为本地已安装描述缓存。
- `author`：作者。
- `platform`：数组；当前触屏平台使用 `s3_t`。桌面扫描要求匹配。
- `icon`：相对应用目录的图标路径。桌面要求存在（`lib` 包可省略），推荐 96x96 PNG。

### API level 升级规则

- 新增绑定或模块：**不升级** API level，旧应用不受影响。
- 删除函数、修改函数签名或语义：API level 必须 +1，并在
  [lua-api-reference.md](lua-api-reference.md) 标注「引入于 API level N」。
- 应用可用 `rtos.api_level` 做能力探测（`if rtos.api_level >= 2 then ... end`），
  或用 `min_api` 整体声明最低要求，让旧固件给出明确提示而不是运行时报错。

## 启动流程

桌面扫描 `/sdcard/opt` 下每个子目录：

1. 读取 `manifest.json`。
2. 检查 `platform` 是否包含 `s3_t`。
3. 读取 `icon` 并创建 320x240 应用页面。
4. 将应用目录注册为 Lua 的 app page。

点击图标时：

1. 若存在 `init.lua` 且本轮尚未运行，先执行 `/sdcard/opt/<app_id>/init.lua`。
2. 执行 `/sdcard/opt/<app_id>/main.lua`。
3. 切换到应用页面，并把顶部标题设置为应用名称。

`run_file_async` 会防止同一路径重复并发运行。`main.lua` 一般应保持运行，持续轮询 LVGL 事件。

## 最小应用

```lua
local sys = require("sys")
local lv = lvgl

local page = lv.app_page()
if not page then return end

lv.obj_clean(page)
lv.obj_set_style_bg_color(page, 0xFFFFFF, 0)

local label = lv.label_create(page)
lv.label_set_text(label, "Hello Lemonade")
lv.obj_center(label)

sys.timerLoopStart(function()
    lv.poll_events(10)
end, 16)

sys.run()
```

要点：

- `lv.app_page()` 返回该应用专属页面；拿不到页面时应直接返回。
- 进入应用时通常先 `lv.obj_clean(page)`，避免旧对象残留。
- UI 回调需要 `lv.poll_events()` 分发；示例用 16ms 循环定时器。
- 第一次 `lv.poll_events()`（或主动调用 `ui.ready()`）之前页面不会切到前台，所以建界面时不会“一个个出现”；一般不需要手动调用 `ui.ready()`。
- 结尾调用 `sys.run()` 进入调度循环。
- 应用切到后台约 3 秒后会被**挂起**（任务暂停、定时器冻结，内存和状态保留，切回时立即恢复）；只有 PSRAM 剩余低于 512 KB 时，运行时才会停止最老的后台应用并释放它的 Lua 状态和页面。请在状态变化时及时持久化（`fskv` / `app.data_path`）。

## 资源路径

LVGL 图片和字体 API 支持相对路径：

```lua
local font = lv.font_load("assets/JetBrainsMono-Bold-7.ttf", 32)
lv.img_set_src(img, "assets/icon.png")
```

路径解析规则：

- `assets/a.png` 会解析到当前脚本目录下。
- `/sdcard/a.png` 会转换成 LVGL 文件系统路径。
- 已带驱动器前缀的路径保持原样。

字体加载：

- `.bin` 使用 LVGL binfont。
- 其他字体按 TTF 加载，需传入字号：`lv.font_load(path, size[, cache_size])`。

## 页面与事件

推荐把所有 UI 对象建在 `page` 下，并用局部表保存引用：

```lua
local refs = {}

refs.button = lv.btn_create(page)
lv.obj_set_size(refs.button, 120, 36)
lv.obj_align(refs.button, lv.ALIGN_CENTER, 0, 0)

local label = lv.label_create(refs.button)
lv.label_set_text(label, "点击")
lv.obj_center(label)

lv.obj_add_event_cb(refs.button, function(e)
    ui.show_notification("按钮被点击", "hello", 1500)
end, lv.EVENT_CLICKED)
```

事件回调中的常用函数：

- `lv.event_get_code(e)`：事件类型。
- `lv.event_get_target(e)`：触发对象。
- `lv.event_get_user_data(e)`：注册事件时传入的数据。

## 批量 UI 更新

从 Lua 任务线程调用 LVGL 时，运行时会把操作派发到 LVGL 所在线程。大量 UI 更新建议包在 batch 中：

```lua
local function with_batch(fn)
    lv.batch_begin()
    local ok, result = pcall(fn)
    lv.batch_end()
    if not ok then error(result) end
    return result
end
```

batch 内的写操作会排队，`batch_end()` 时统一刷新。需要读取返回值的 LVGL 调用会先刷新已有队列。

## 声明式 UI（uikit）

每个应用目录下的 `uikit.lua`（与 `sys.lua` 同级，随应用一起部署）提供状态驱动的声明式 UI：应用只描述“当前状态应该长什么样”，uikit 和上一棵树做 diff，只提交变化的操作。不需要它的应用可以直接删掉这个文件。

```lua
local uikit = require("uikit")

local app = uikit.app({
    state = { count = 0 },
    view = function(state)
        return {
            kind = "obj",
            key = "root",
            style = { width = 320, height = 240, bg_color = 0xF5F7FA },
            children = {
                { kind = "label", key = "count",
                  props = { text = "点击次数: " .. state.count },
                  style = { x = 16, y = 16, text_color = 0x1F2937 } },
                { kind = "btn", key = "inc",
                  props = { text = "+1" },
                  style = { align = { lv.ALIGN_CENTER, 0, 40 }, width = 96, height = 40,
                            bg_color = 0x1B54A6, radius = 10 },
                  on = { [lv.EVENT_CLICKED] = function()
                      app.set_state({ count = state.count + 1 })
                  end } },
            },
        }
    end,
})

app.mount(page)

sys.timerLoopStart(function()
    lv.poll_events(10)
    app.tick()
end, 16)

sys.run()
```

- `kind`：`obj`、`label`、`btn`、`img`、`textarea`、`bar`、`dropdown`、`keyboard`（`button`/`image` 是别名）。
- `key`：节点身份；同 key 且同 kind 复用，否则重建。动态列表务必给每个子节点稳定的 key。
- `style`：几何（`x`、`y`、`width`、`height`、`align = {lv.ALIGN_*, x, y}`）和常用样式（`bg_color`、`bg_opa`、`text_color`、`text_font`、`radius`、`border_width`、`border_color`、`pad_*`、`shadow_*`）。
- `props`：按 kind 的属性（label 的 `text`/`long_mode`/`recolor`，textarea 的 `text`/`placeholder`/`one_line`，img 的 `src`，bar 的 `value`/`range`，dropdown 的 `options`/`selected`，keyboard 的 `textarea`；btn 的 `text` 会自动创建一个居中 label），以及 `hidden`/`clickable`/`scrollable`/`scroll_dir`/`scrollbar_mode`/`flex_flow`/`flex_align`。
- `on`：`{ [lv.EVENT_*] = function(event, node) ... end }`；每个节点注册一个 `EVENT_ALL` 回调，按事件码分发。处理函数里只改状态（`app.set_state`），不要直接改控件。
- `parts`：`{ [lv.PART_INDICATOR] = { bg_color = ..., radius = ... } }`，给 bar 等控件的子部件设置样式。
- `ref = function(obj, node)`：需要保留的命令式子树（例如 2048 的动画棋盘）可以拿到底层对象自己管理；uikit 只负责外层的声明式布局，不会删除 `ref` 里创建的控件。
- `app.set_state(patch)` 只合并状态并标脏；`app.tick()` 在下一帧做一次 render。整棵 diff 包在一个 batch 里，渲染暂停到 batch 结束，所以更新是一次性出现的。
- 在按钮/行的事件里切换界面时，建议用 `sys.timerStart` 延后一帧（例如 `schedule(function() ... end)`），避免在事件处理中删除正在派发事件的那个控件。
- `app.mount(parent)` / `app.unmount()` 负责挂载/卸载根节点。

## UI actor 架构

- **UI actor**：LVGL 所在的主线程是唯一碰控件的线程；app 的 `lv.*` 调用是投递给它的消息，按顺序执行。
- **App actor**：每个 app 的 Lua 状态在独立任务上，状态只被自己的任务修改；`uikit` 把一轮状态变化合并成一次 UI 事务。
- **Worker actor**：HTTP 在独立 worker 上执行，完成后通过 `MSG_HTTP` 把结果投回 app；Lua 任务和 UI 线程都不被阻塞。
- **生命周期**：后台约 3 秒挂起（任务暂停、定时器冻结），只有 PSRAM 低于 512 KB 才停止并释放；见“最小应用”里的说明。
- 为什么不让 Lua 直接跑在 UI 线程：JSON/文件/UI 构建这类耗时 Lua 会直接卡住渲染和触摸。actor 拆分让 UI 线程只做 UI，app 再慢也不影响状态栏/返回手势；代价是 `lv.*` 走消息队列，`uikit` 的 diff + batch 把消息压到每帧一次事务。

## 存储

应用上下文会提供私有数据目录：

```text
/sdcard/var/opt/<app_id>/data
```

可通过 `app.data_path("file.txt")` 获取应用私有路径，`app.free_space()` 查询私有目录所在卷的剩余字节数（SD 卡不可用时返回 `nil`）。

删除和重命名直接传私有目录内的相对路径。先关闭文件，再调用这两个接口。重命名不会创建目标父目录或覆盖已有目标，删除目录时要求目录为空。

```lua
local moved = app.rename("cache/book.tmp", "cache/book.txt")
local removed = app.remove("cache/expired.txt")
```

简单键值存储使用 `fskv`，底层文件为：

```text
/sdcard/var/opt/<app_id>/fskv.json
```

示例：

```lua
fskv.init()
fskv.set("theme", "dark")
fskv.sett("settings", "volume", 6)

local theme = fskv.get("theme")
local volume = fskv.get("settings", "volume")
```

## 网络请求

HTTP 模块用法（**放在 `sys.taskInit` 里是异步的**，请求期间界面/其他协程继续跑）：

```lua
local http = require("http")
local json = require("json")

sys.taskInit(function()
    local status, headers, body = http.request("GET", "https://example.com/api", nil, nil, {
        timeout = 12000,
    })

    if status == 200 and type(body) == "string" then
        local data = json.decode(body)
    end
end)
```

`status` 为负数时表示底层错误码；非 2xx 仍会返回 HTTP 状态码。

- 在协程里（`sys.taskInit`、`sys.taskInitEx`）调用时：请求跑在独立 HTTP worker 上，当前协程挂起，完成后自动恢复并把 `(status, headers, body)` 作为返回值；不需要手动加锁。
- 在 main chunk、`sys.timerStart` 回调、LVGL 事件回调里直接调用时仍是**阻塞**的（保持旧行为）——期间这个应用的定时器、`lv.poll_events` 和触摸回调都会停，别在这些地方发大请求。
- 进度回调（`opts.callback`）可以和异步共存：回调在 app 任务上执行，默认约 100 ms 一次，首帧和结束那一拍必到。下载+进度条可以这样写：

```lua
sys.taskInit(function()
    local status, headers, written = http.request("GET", url, nil, nil, {
        dst = app.data_path("cache/book.txt"),
        callback = function(total, got)
            -- total 可能是 0（chunked 响应），那只能显示已下载字节数
            log.info("dl", got, "/", total)
        end,
    })
end)
```

- 每个脚本最多同时 4 个异步请求；应用停止时会自动取消未完成的请求。

## 时间与日期

设备上 `os.date("*t")` / `os.time()` 走 libc，而 ESPHome 为了省 flash 去掉了 `setenv("TZ")`/`tzset()`，所以 **`os.date` 拿到的是 UTC，不是本地时间**（差 8 小时）。要本地时间用运行时的 `rtos.localTime()`：

```lua
local t = rtos.localTime()        -- 走固件 time: 里配置的时区
if t.valid then                   -- false = SNTP 还没同步
    log.info("app", t.year, t.month, t.day, t.hour, t.minute)
end

local past = rtos.localTime(1700000000)   -- 指定 epoch 也行
```

`os.time{T=...}` 也不要用来做日期运算：它按 UTC 解释字段，跨时区/跨夏令时会漂。纯日期算术（加减天数、某月天数、星期几）自己算，参考 `packages/lua/com.lemonade.calendar/lib/lunar.lua` 里的 `solarDays` / `weekday`。

## 中文输入

Lua 应用可以像聊天页一样用固件里的拼音输入法，见 `docs/lua-api-reference.md` 的 `keyboard_set_candidate_list` / `keyboard_reset_ime`。要点是给键盘挂一个候选词容器，并**不要**覆盖键盘的默认 map（`英`/`中` 切换键在默认 map 里）。

## 停止与生命周期

应用停止是**协作式**的：运行时置一个 abort 标记，脚本在下一个“边界”自己退出，而不是从外部删任务或释放 Lua 状态（外部释放会踩到正在执行的 Lua 堆和 `g_storage_lock`，那条路是故意不做的）。

边界包括：

- **每 1000 条 Lua VM 指令**一次指令计数钩子，主线程和所有协程都装了。纯 Lua 死循环（`while true do end`）也会在这里被打断。
- `sys.wait` / `rtos.receive` 的每个 100 ms 分片，`delay_ms` 的每个 50 ms 分片。
- `lv.poll_events`、同步 `http.request` 的传输过程。
- 后台挂起（park）时的 100 ms 轮询。

几个重要结论：

- `pcall` / `xpcall` / `coroutine.resume` **不能吞掉停止**：捕获到错误时如果正在停止，运行时会重新抛出，一路走到顶层。不要用 `while true do pcall(...) end` 之类的结构来扛停止。
- 只有 **C 调用内部**不能被中断（FATFS 读写、`luaL_loadfile` 编译、原生 C 循环）。它们返回后，下一条 VM 指令就会退出。真正永不返回的 C 调用没有安全的中断办法，只能重启设备。
- 停止时运行时会做 C 侧清理（LVGL 回调/定时器、HTTP 请求、`rtos` 定时器、Lua 状态），然后释放页面。**不要依赖 Lua 侧的收尾逻辑**：表的 `__gc` 已被禁止，停止路径上也不保证你的 `pcall` 清理块会执行。状态变化要及时持久化（`fskv` / `app.data_path`）。
- 后台约 3 秒挂起（任务暂停、定时器冻结），PSRAM 剩余低于 512 KB 时才会停止最老的后台应用并释放它的 Lua 状态和页面。
- 音频播放由独立的 C 侧 `audio_player` 服务执行。应用被挂起时音频可以继续播放；应用停止时运行时会自动按归属停止播放。应用自己仍需在切歌、停止或退出前及时保存播放状态，不要依赖 Lua 定时器在挂起期间继续运行。

## 标准库与沙箱

Lua 标准库不是全量开放的：能装/摘钩子、绕过 SD 闸门、直接退出进程的入口被摘掉。目的有两个——保证“任何脚本都能被停止”，以及避免脚本绕过存储层的并发保护。

保留（正常使用）：

- `string`、`table`、`math`、`utf8`、`coroutine`、`package`、`collectgarbage`
- `require`（Lua 模块，按 `package.path` 搜索；`json`、`http` 是运行时预注册的模块，直接从 `package.loaded` 命中）
- `os.time` / `os.date` / `os.clock` / `os.difftime`（注意 `os.date` 在设备上是 UTC，见「时间与日期」）
- `io`（暂时保留，见下）
- `debug.traceback`（`sys.lua` 的错误回显要用）

移除/禁止：

| 入口 | 原因 |
| --- | --- |
| `debug` 除 `traceback` 外的全部函数（`sethook`、`getregistry`、`setmetatable`、`getinfo`、upvalue 系列…） | 钩子和注册表是停止判定的一部分，不能让脚本改；`debug.setmetatable` 还能绕过下面的 `__gc` 限制 |
| `os.exit`、`os.execute`、`os.remove`、`os.rename`、`os.tmpname`、`os.setlocale` | 直接退出进程，或绕过 `lua_storage_enter()` 的 SD 闸门改文件 |
| `package.loadlib` | 原生动态库入口；设备上没有 dlopen，本来也加载不了 |
| `dofile`、`loadfile` | 直接用 `fopen` 读文件，绕开 SD 闸门 |
| 表的 `__gc` | `setmetatable(t, {__gc = ...})` 会报错。GC 元方法里钩子是关的，Lua finalizer 死循环会让脚本停不下来；运行时的 userdata（`fskv` 迭代器、`io` 文件等）的 C finalizer 不受影响 |

注意：

- `setmetatable` 只禁止**表**挂 `__gc`；脚本没有创建 userdata 的能力，也不存在“用 userdata 绕过”的路径。
- 即使通过 `getmetatable(file)` 之类把运行时 userdata 元表的 `__gc` 改成 Lua 函数，GC 也会忽略它（只执行 C 函数 finalizer），所以不用担心这种写法让应用停不下来。
- 没有 `debug.sethook`，脚本无法安装/卸载任何钩子。
- `require` 加载 Lua 文件时内部走 `luaL_loadfile`（`fopen`），**不经过** SD 闸门；`io.open` 同理。这两个是当前仅剩的、可能和 `usb_msc` 抢 SD 的口子。应用应尽量在启动阶段完成 `require`，运行期文件读写优先用 `fskv` 和 `fs`。`io` 暂时保留（`com.lemonade.novel` 在用），后续给 `fs` 补齐文件 API 后会移除。

## 开发建议

- UI 应用优先使用 `sys.timerLoopStart(function() lv.poll_events(10) end, 16)`。
- 网络请求前后更新 UI 时，先给出“加载中”状态，再请求；网络请求放到 `sys.taskInit` 里，避免阻塞界面。
- 资源尽量放在应用目录，使用相对路径。
- 长文本 label 设置宽度和 `long_mode`，避免 320x240 屏幕溢出。
- 回调里出现错误会显示“Lua 脚本错误”页面；复杂回调建议用 `pcall` 包住关键逻辑。
- 应用卸载或升级时，应用目录会被替换；持久数据应放到 `app.data_dir()` 或 `fskv`。
