# Lua 运行时 API 参考

本文档按当前 `components/lua_runtime/` 实现整理。除受限制的 Lua 标准库（见下面的「Lua 标准库与沙箱」）外，运行时会注入全局对象：`log`、`rtos`、`esp`、`lemonade`、`app`、`switch`、`rtttl`、`audio`（仅 T_3.2）、`lvgl`、`ui`、`fskv`，并注册 `json`、`http` 模块。

## Lua 标准库与沙箱

标准库不是全量开放。完整规则和原因见 [lua-app-development.md 的「标准库与沙箱」](lua-app-development.md#标准库与沙箱)，这里只列结论：

- **保留**：`string`、`table`、`math`、`utf8`、`coroutine`、`package`、`collectgarbage`、`require`、`os.time` / `os.date` / `os.clock` / `os.difftime`、`io`、`debug.traceback`。
- **移除**：`debug` 除 `traceback` 外的全部函数（`sethook`、`getregistry`、`setmetatable`、`getinfo`、upvalue 系列…）；`os.exit` / `os.execute` / `os.remove` / `os.rename` / `os.tmpname` / `os.setlocale`；`package.loadlib`；`dofile`；`loadfile`。
- **禁止**：表的 `__gc` —— `setmetatable(t, {__gc = ...})` 会报错。运行时自己的 userdata（`fskv` 迭代器、`io` 文件等）的 C finalizer 正常执行。
- 脚本无法安装/卸载钩子；`pcall` / `xpcall` / `coroutine.resume` 不能吞掉停止请求。

## 全局函数

### `delay_ms(ms)`

阻塞当前 Lua 任务指定毫秒数。运行时会分片检查 OTA / abort 状态。

```lua
delay_ms(500)
```

## `log`

日志输出模块。`log("tag", ...)` 等价于 `log.info("tag", ...)`。

常量：

- `log.LOG_SILENT`
- `log.LOG_DEBUG`
- `log.LOG_INFO`
- `log.LOG_WARN`
- `log.LOG_ERROR`
- `log.LOG_FATAL`

函数：

- `log.setLevel(level)`：设置日志级别，`level` 可为数字或字符串：`"DEBUG"`、`"INFO"`、`"WARN"`、`"ERROR"` 等。
- `log.getLevel()`：返回当前日志级别数字。
- `log.style([style])`：不传参返回当前样式；传 `0..2` 修改样式。
- `log.debug(tag, ...)`
- `log.info(tag, ...)`
- `log.warn(tag, ...)`
- `log.error(tag, ...)`

示例：

```lua
log.setLevel("DEBUG")
log.info("hello", "started", app.package())
```

## `rtos`

底层消息、定时器和系统信息接口。普通应用优先使用 `sys`，直接调用 `rtos` 时要理解其消息循环。

常量：

- `rtos.INF_TIMEOUT`：无限等待。
- `rtos.MSG_TIMER`：定时器消息 ID。
- `rtos.api_level`：当前固件的 Lua API level（整数）。新绑定引入时不变，
  语义破坏性变更时 +1；manifest 的 `min_api` 与它比较（见开发指南 Manifest 一节）。

函数：

- `rtos.receive([timeout_ms]) -> msg, param, exparam`：从运行时队列读取消息。超时返回 `-1`。每个 100 ms 分片检查一次停止请求，是应用最常用的停止边界。
- `rtos.timer_start(id, timeout_ms[, repeat]) -> 1|0`：启动定时器。`repeat == 0` 为单次，非 0 为周期。
- `rtos.timer_stop(id)`：停止定时器。
- `rtos.reboot()`：当前实现会拒绝脚本重启请求，只写日志。
- `rtos.buildDate() -> string`
- `rtos.bsp() -> string`：如 `ESP32S3`。
- `rtos.version([numeric]) -> string[, 0, 32]`
- `rtos.standy([timeout_ms])`：延时等待；函数名按现有实现保留。
- `rtos.meminfo([type]) -> total, used, max_used`：`type` 可为 `"lua"`、`"psram"` 或其他默认堆。
- `rtos.firmware() -> string`
- `rtos.setPaths(path1[, path2[, path3[, path4]]])`：向 `package.path` 前追加模块路径。路径里 `%s` 会替换成 `?`。
- `rtos.nop()`
- `rtos.autoCollectMem([period[, mid[, high]]])`：配置自动 GC 策略。
- `rtos.millis() -> integer`：自启动起的**单调**毫秒（64 位，不回绕）。
- `rtos.micros() -> integer`：同上，微秒。

  为什么需要它们：`os.time()` / `rtos.localTime()` 是挂钟，SNTP 同步或手动对时会让它跳变，算 `t2 - t1` 可能得到负数；`os.clock()` 是 CPU 时间，任务睡眠或等消息时几乎不走。测历时、节流、帧率统计一律用 `rtos.millis()`。

  `rtos.millis()` / `rtos.micros()` 与 LVGL 的 tick 无关，也不受 `lv.tick_get` 影响，随时可读、无副作用。跨 49.7 天不需要特殊处理（64 位不回绕）。

  ```lua
  local start = rtos.millis()
  -- ... 干活 ...
  log.info("bench", string.format("%d ms", rtos.millis() - start))
  ```
- `rtos.localTime([epoch]) -> table`：按**固件配置的时区**把 epoch（默认现在）转换成日期时间。

  返回字段：`year`、`month`、`day`、`hour`、`minute`、`second`、`weekday`（0=周日，与 `os.date("*t").wday - 1` 一致）、`yearday`、`isdst`、`unix`、`valid`。

  为什么需要它：ESPHome 为了省 flash 去掉了 `setenv("TZ")`/`tzset()`（见 fork 的 `esphome/core/time.cpp`），所以设备上 `os.date("*t")` 拿到的是 **UTC**，比本地时间差 8 小时。要拿本地时间请用这个接口，不要用 `os.date`。`valid` 为 `false` 表示 SNTP 还没同步到时间。

  ```lua
  local t = rtos.localTime()
  if t.valid then
      log.info("cal", string.format("%04d-%02d-%02d %02d:%02d", t.year, t.month, t.day, t.hour, t.minute))
  end
  ```

## `sys`

`sys` 是 Lua 侧协程调度库，位于 `packages/lua/lib/sys.lua`。应用通常：

```lua
local sys = require("sys")
```

任务：

- `sys.taskInit(fun, ...) -> coroutine`：创建并启动协程任务。
- `sys.taskInitEx(fun, taskName, cbFun, ...) -> coroutine`：创建带定向消息队列的高级任务。
- `sys.taskDel(taskName)`：释放高级任务记录。

等待：

- `sys.wait(ms)`：只能在 `sys.taskInit` 创建的任务中调用。
- `sys.waitUntil(id[, ms]) -> ok, ...`：等待发布消息，超时返回 `false`。
- `sys.waitUntilExt(id[, ms]) -> message|false, ...`
- `sys.waitMsg(taskName[, target[, ms]]) -> msg|nil`

定时器：

- `sys.timerStart(fnc, ms, ...) -> timer_id|nil`
- `sys.timerLoopStart(fnc, ms, ...) -> timer_id|nil`
- `sys.timerStop(timer_id)` 或 `sys.timerStop(fnc, ...)`
- `sys.timerStopAll(fnc)`
- `sys.timerIsActive(timer_id)` 或 `sys.timerIsActive(fnc, ...)`

消息：

- `sys.subscribe(id, callback)`
- `sys.unsubscribe(id, callback)`
- `sys.publish(id, ...)`
- `sys.sendMsg(taskName, param1, param2, param3, param4) -> boolean`
- `sys.cleanMsg(taskName) -> boolean`

主循环：

- `sys.run()`：持续调用 `sys.safeRun()`。
- `sys.safeRun()`：分发 Lua 消息并从 `rtos.receive()` 读取底层消息。

停止语义：

- `sys.wait` / `sys.run` 内部都走 `rtos.receive`，每个 100 ms 分片检查一次停止请求，所以它是最可靠的“停止边界”。
- 停止不是 `coroutine.close`，也不是交给脚本处理的普通错误：`pcall` / `xpcall` 捕获到它时会重新抛出；不要指望在清理代码里“接住”停止。
- 纯 Lua 死循环（包括 `sys.taskInit` 协程里的）会由每 1000 条指令一次的计数钩子打断；只有 C 调用内部无法中断。

## `esp`

- `esp.random() -> integer`
- `esp.random(upper) -> integer`：返回 `1..upper`。
- `esp.random(lower, upper) -> integer`
- `esp.mac() -> string|nil`：返回 Wi-Fi STA MAC。

## `lemonade`

- `lemonade.uid() -> string|nil`：返回设备 UID；为空时返回 `nil`。

## `app`

应用上下文。只有脚本路径位于 `/sdcard/opt/<app_id>/...` 时才会有完整上下文。

全局常量：

- `APP_PACKAGE`
- `APP_DIR`
- `APP_DATA_DIR`

函数：

- `app.package() -> string|nil`
- `app.dir() -> string|nil`
- `app.data_dir() -> string|nil`：确保数据目录存在。
- `app.data_path(relative_path) -> string|nil`：返回私有数据路径。拒绝绝对路径和 `..`。
- `app.mkdir([relative_path]) -> boolean`：创建私有数据目录或其子目录。
- `app.remove(relative_path) -> boolean`：删除文件或空目录，不递归删除。
- `app.rename(old_path, new_path) -> boolean`：重命名或移动文件、目录。目标父目录须已存在，SD 卡上的同名目标不会被覆盖。
- `app.free_space() -> number|nil`：返回私有目录所在卷（SD 卡）的剩余字节数，查询失败返回 `nil`。

`app.remove` 和 `app.rename` 的所有路径都相对于当前应用的 `/sdcard/var/opt/<app_id>/data/`。直接传 `"cache/book.txt"`，不要传 `app.data_path()` 返回的绝对路径。成功返回 `true`，缺少应用上下文、路径无效或文件操作失败时返回 `false`。读卡器模式下与 `fs` 一样抛出存储不可用错误。

私有路径接口将反斜杠视为分隔符，忽略重复分隔符和单独的 `.` 段。拒绝绝对路径、`..` 段、冒号、控制字符（含 NUL）以及以点或空格结尾的名称。删除和重命名还会拒绝过长路径及指向私有根目录本身的路径。

`app.free_space()` 是整卷剩余空间，不是应用配额（应用没有配额）。值超过 2 GiB 时
会以浮点数返回（Lua 在 `LUA_32BITS` 下整数只有 32 位），只适合做量级判断。

示例：

```lua
local path = app.data_path("cache/result.json")
if path then
    app.mkdir("cache")
end

local free = app.free_space()
if free and free < 2 * 1024 * 1024 then
    log.warn("app", "剩余空间不足 2MB")
end
```

## `fskv`

应用私有文件键值存储。要求脚本位于 `/sdcard/opt/<app_id>/` 下。支持 string、number、boolean、table。

- `fskv.init() -> boolean`
- `fskv.set(key, value) -> boolean`
- `fskv.sett(key, subkey, value) -> boolean`：设置表字段；`value` 省略或为 `nil` 时删除字段。
- `fskv.get(key[, subkey]) -> value|nil`
- `fskv.del(key) -> boolean`
- `fskv.clear() -> boolean`
- `fskv.iter() -> iterator|nil`：store 为空时返回 `nil`。
- `fskv.next(iterator) -> key|nil`
- `fskv.status() -> file_size, volume_total, key_count`

遍历示例：

```lua
local it = fskv.iter()
while it do
    local key = fskv.next(it)
    if not key then break end
    log.info("fskv", key, fskv.get(key))
end
```

限制：

- 单个值 JSON 编码后最大约 4095 字节，整个 store 最大 64 KiB。
- 表会通过 JSON 保存，函数、userdata、thread 不支持。
- key 与 subkey 必须是长度大于 0 的字符串（或数字），不能含 `\0`；不满足时返回 `false` / `nil`。
- 值中含 `\0` 的字符串会被拒绝（JSON 无法表示，静默截断会损坏数据）。
- 表要么是 `1..n` 连续数组，要么全部用字符串键。混合或稀疏的数字键会被拒绝，因为经 JSON 往返后会变成字符串键（`t[1]` 变成 `nil`）。
- `fskv.sett()` 要求目标 key 不存在或已是表；若它当前是字符串/数组等非表值，会返回 `false` 而不会覆盖。
- `fskv.set(key, nil)` 返回 `false`；删除请用 `fskv.del(key)`。

## `json`

通过 `require("json")` 使用。

- `json.encode(value[, pretty]) -> string`
- `json.stringify(value[, pretty]) -> string`
- `json.decode(text) -> value`
- `json.parse(text) -> value`
- `json.null`：JSON null 哨兵值。

## `http`

通过 `require("http")` 使用。

```lua
local status, headers, body = http.request(method, url, headers, body, opts, ca_pem, client_cert_pem, client_key_pem, client_key_password)
```

参数：

- `method`：支持 `GET`、`POST`、`PUT`、`PATCH`、`DELETE`、`HEAD`、`OPTIONS` 等。
- `url`：`http://` 或 `https://`。
- `headers`：请求头 table，可为 `nil`。
- `body`：请求体字符串，可为 `nil`。
- `opts.timeout`：毫秒。`0` 表示无限等待；默认 10 分钟。
- `opts.dst`：若设置，响应体写入文件，第三返回值为写入字节数。
- `opts.debug`：打印调试日志。
- `opts.ipv6`：使用 IPv6 地址类型。
- `opts.callback(content_length, body_length, userdata)`：下载进度回调。异步路径下也在 app 任务上执行（约 100 ms 节流），可以和 `dst` 同时用。
- `opts.userdata`：传给进度回调。

返回：

- 成功：`status_code, response_headers, response_body_or_bytes`
- 失败：`negative_error_code, nil, nil`

`http.request_async` 与 `http.request` 是同一实现，推荐直接用协程：

```lua
sys.taskInit(function()
    local status, headers, body = http.request("GET", url, nil, nil, {timeout = 12000})
    -- 请求在 worker 上执行，这里被恢复时拿到 (status, headers, body)
end)
```

- **在协程里调用（例如 `sys.taskInit`）时是异步的**：请求交给常驻的 HTTP worker 池（每个 worker 20 KB PSRAM 栈，按需创建、最多 4 个，不随请求创建销毁），当前协程挂起；完成后 `rtos.receive` 恢复协程并把 `(status_code, headers, body_or_bytes)` 作为 `http.request` 的返回值。请求期间 LVGL、状态栏和其他协程继续运行。
- **进度回调可以和异步同时用**：worker 只把 `(content_length, body_length)` 写进 job 并发一条 `MSG_HTTP`，真正的 Lua 回调在 app 任务上执行，所以 `dst` + `callback` + 协程不会退化成阻塞实现。回调默认节流到约 100 ms 一次，首帧和传输完成那一拍一定上报。
- `opts.callback` 报错不会中止传输，只记一次日志；阻塞路径（下面一条）里回调返回 `false` 仍会中止请求，保持旧行为。
- 在 main chunk、定时器回调、LVGL 事件回调里调用（不可 yield）时仍是**阻塞**实现，期间本应用的定时器、`lv.poll_events` 和触摸回调都不会运行（只有该应用卡住，系统其他部分照常）。
- 每个脚本最多同时 4 个异步请求，超出会立即返回 `-ESP_ERR_NO_MEM`；失败返回同样是 `negative_error_code, nil, nil`。worker 数也是 4，所以多个脚本同时请求时会排队执行（不会互相抢占名额）。
- 应用被停止时会取消它未完成的异步请求；挂起（park）不会取消，恢复后继续投递结果。

## `switch`

- `switch.get_state(identifier) -> boolean|nil, err`

`identifier` 可匹配 ESPHome switch 的 object id 或 name。

## `rtttl`

- `rtttl.play(player_name, song)`
- `rtttl.stop(player_name)`
- `rtttl.is_playing(player_name) -> boolean`

找不到播放器时会抛出 Lua 错误。

## `audio`

仅 T_3.2（`lemonade_tc32`）具备音频硬件，其他机型上 `audio` 为 `nil`。接口由 Lemonade 的 `components/audio_player/` 提供，C++ 侧也可以直接调用 `audio_player::AudioPlayer`（`id(audio_player32)` 或 `audio_player::get_audio_player()`）。

播放运行在独立的常驻任务里，不使用 Lua 任务轮询，因此应用切到后台挂起后播放可以继续；应用停止时运行时会自动停止并释放属于它的播放资源。`play` 的路径可以是 SD 卡本地文件（`/sdcard/...` 或 `file:///...`），也可以是 HTTP(S) URL。支持 MP3、WAV、FLAC、Ogg Vorbis 和 Ogg Opus，输出固定为 48 kHz / 16-bit。

音频缓冲（ring buffer、transfer buffer、重采样器、I2S speaker、Sonic 时间拉伸）共用 512KB PSRAM 预算；PSRAM 不足时播放启动或切换模式会失败，不会回退到内部 SRAM。解码器状态固定放在 PSRAM 并按编解码器预留额度（Vorbis 码本表为性能保留在内部 RAM）；Opus 首次播放后其 120KB 伪栈常驻 PSRAM，仍计入预算。

- `audio.play(uri[, options]) -> boolean`：开始播放并替换当前播放。`options` 可选字段：`volume`/`gain`（主音量之前的播放增益，0~2）、`speed`（倍速，0.25~4）、`preserve_pitch`（保持音调，默认 `false`）、`master_volume`（全局主音量，0~1）。`preserve_pitch` 为 `true` 时倍速范围限制为 0.5~2；为 `false` 时倍速会同时改变音高。低电量限制开启且电量低于 10% 时返回 `false`。
- `audio.pause()` / `audio.resume()` / `audio.stop()`
- `audio.get_state() -> "IDLE"|"PLAYING"|"PAUSED"|"ERROR"`，别名 `audio.state()`
- `audio.is_playing() -> boolean`（仅 PLAYING）
- `audio.is_active() -> boolean`（PLAYING 或 PAUSED）
- `audio.volume_set(v)` / `audio.gain_set(v)`：设置当前播放的 pre-master 增益，`audio.volume_get()` / `audio.gain_get()` 读取；范围 0~2。
- `audio.master_volume_set(v)` / `audio.master_volume_get()`：全局主音量（ES8311 硬件音量），范围 0~1，会保存到 preferences。
- `audio.speed_set(v[, preserve_pitch])` / `audio.speed_get()`：倍速，0.25~4；`preserve_pitch` 默认 `false`，此时倍速改变会同时改变音高；传入 `true` 时范围限制为 0.5~2，并使用 Sonic 时间拉伸保持音调不变。`audio.preserve_pitch_set(boolean)` / `audio.preserve_pitch_get()` 单独读写当前音调保持模式（开启时会把当前倍速限制到 0.5~2）。
- `audio.uri()` / `audio.last_url()`：最近一次播放的 URI。
- `audio.is_suspended() -> boolean`：ES8311 是否处于省电休眠。

```lua
if audio then
    audio.master_volume_set(0.6)
    audio.play("/sdcard/Music/song.mp3", { speed = 1.25, preserve_pitch = true, volume = 0.8 })
    audio.pause()
    audio.resume()
end
```

主音量也可在「设置 → 声音 → 音频主音量」中调整。开发者选项里的「允许息屏/低电量播放」仅本次运行有效、不保存；关闭该限制时，息屏且无播放或电量低于 10% 会通过 I2C 休眠 ES8311，电量高于 15% 后恢复。

## `ui`

Lemonade UI 辅助接口：

- `ui.hide_topbar()`
- `ui.show_topbar()`
- `ui.show_notification(message[, suffix[, delay_ms]])`
- `ui.close_notification([suffix])`
- `ui.ready()`
- `ui.font14() -> font|nil`

默认情况下 Lua 应用顶部会显示系统状态栏（标题 + 时间 + 电量，透明底）。`ui.hide_topbar()` 会隐藏整条状态栏（适合需要全屏绘制的应用），`ui.show_topbar()` 恢复当前应用的状态栏。

`ui.ready()` 通知运行时“界面已经建好，可以切到前台了”。通常不需要手动调用：应用第一次调用 `lv.poll_events()` 时就视为 ready，页面才会从桌面切过来，因此不会出现半成品一帧帧画出来的情况。只有在你进入事件循环前还有一段耗时初始化、想先把页面显示出来时才需要提前调用。

`suffix` 用于匹配已有通知并更新，或关闭指定通知。空 suffix 关闭全部通知。

## `lvgl`

`lvgl` 是 LVGL 的 Lua 绑定。对象、字体、定时器等以 lightuserdata 表示。

基础：

- `lvgl.app_page() -> obj|nil`
- `lvgl.poll_events([timeout_ms]) -> processed_count`
- `lvgl.batch_begin()`
- `lvgl.batch_end()`

事件：

- `lvgl.obj_add_event_cb(obj, callback, code[, user_data])`
- `lvgl.event_get_code(e) -> integer`
- `lvgl.event_get_target(e) -> obj`
- `lvgl.event_get_user_data(e) -> value`

输入：

- `lvgl.indev_get_act() -> indev|nil`
- `lvgl.indev_get_gesture_dir(indev) -> integer`
- `lvgl.indev_get_point(indev) -> {x=..., y=...}|nil`

辅助：

- `lvgl.obj_center(obj)`
- `lvgl.btn_set_text(btn, text)`
- `lvgl.label_set_text_fmt(label, fmt, ...)`
- `lvgl.dropdown_get_selected_str(dropdown) -> string`
- `lvgl.img_set_src(img, src)`
- `lvgl.font_load(path, size[, cache_size]) -> font|nil`
- `lvgl.font_set_fallback(font, fallback)`
- `lvgl.font_get_fallback(font) -> font|nil`
- `lvgl.font_free(font)`
- `lvgl.timer_create(callback, period_ms[, user_data]) -> timer`
- `lvgl.timer_del(timer)`

常用对象与控件函数：

- `obj_create`、`obj_del`、`obj_clean`
- `obj_get_child`、`obj_get_child_cnt`
- `obj_set_pos`、`obj_set_x`、`obj_set_y`、`obj_set_size`、`obj_set_width`、`obj_set_height`
- `obj_align`、`obj_align_to`、`obj_set_align`
- `obj_add_flag`、`obj_clear_flag`、`obj_has_flag`
- `obj_add_state`、`obj_clear_state`、`obj_has_state`
- `obj_set_scroll_dir`、`obj_set_scrollbar_mode`、`obj_scroll_to_view`、`obj_scroll_to_y`
- 大量 `obj_set_style_*` 样式函数
- `btn_create`
- `label_create`、`label_set_text`、`label_get_text`、`label_set_long_mode`、`label_set_recolor`
- `textarea_create` 及 `textarea_*`
- `keyboard_create`、`keyboard_set_textarea`、`keyboard_set_mode`
- `keyboard_set_candidate_list`、`keyboard_reset_ime`：中文拼音输入法（见下）
- `dropdown_create` 及 `dropdown_*`
- `img_create` 及 `img_*`
- `list_create`、`list_add_text`、`list_add_btn`
- `msgbox_create`、`msgbox_close`
- `btnmatrix_create` 及 `btnmatrix_*`
- `bar_create` 及 `bar_*`
- `switch_create`、`switch_set_orientation`、`switch_get_orientation`
- `checkbox_create`、`checkbox_set_text`
- `slider_create` 及 `slider_*`（`slider_set_value`、`slider_set_range`、`slider_set_mode`、`slider_get_value`……）
- `spinbox_create` 及 `spinbox_*`（`spinbox_set_value`、`spinbox_set_range`、`spinbox_increment`……）
- `spinner_create`、`spinner_set_anim_params`
- `roller_create` 及 `roller_*`（`roller_set_options`、`roller_set_selected`、`roller_get_selected`……）
- `table_create` 及 `table_*`（`table_set_cell_value`、`table_set_row_count`、`table_set_cell_ctrl`……）
- `tabview_create` 及 `tabview_*`（`tabview_add_tab`、`tabview_set_active`、`tabview_get_content`……）
- `imagebutton_create` 及 `imagebutton_*`（`imagebutton_set_src`、`imagebutton_set_state`……）
- `qrcode_create` 及 `qrcode_*`（`qrcode_set_data`、`qrcode_set_size`……）
- `canvas_create` 及 `canvas_*`（见下）

数据绑定（subject）：

```lua
local s = lv.subject_int(50)          -- 整数 subject，参数是初值
lv.slider_set_range(slider, 0, 100)
lv.slider_bind_value(slider, s)       -- 拖动滑块写回 subject，subject 变化也会更新滑块
lv.subject_set(s, 80)                 -- 程序里改值
local v = lv.subject_get(s)           -- 80
```

- `subject_int([init]) -> subject|nil`、`subject_set(subject, value)`、`subject_get(subject) -> integer`
- subject 的生命周期跟着脚本走：脚本结束时统一删除，挂在控件上的 observer 一并摘掉，不用手动释放。
- 能绑定的控件函数：`slider_bind_value`、`spinbox_bind_value`、`roller_bind_value`（依赖 `LV_USE_OBSERVER`，本仓库在 `packages/s3_touch/lemonade.yaml` 里打开）。

画布（canvas）：

```lua
local cv = lv.canvas_create_mem(page, 64, 64)   -- 缓冲由 C 侧申请和托管，默认 RGB565
lv.canvas_fill_bg(cv, 0xFFFFFF, lv.OPA_COVER)
lv.canvas_set_px(cv, 10, 10, 0xFF0000, lv.OPA_COVER)
lv.canvas_draw_rect(cv, 4, 4, 20, 10, 6, 0x00FF00, lv.OPA_COVER)  -- x,y,w,h,radius,color,opa
local px = lv.canvas_get_px(cv, 10, 10)                           -- 0xAARRGGBB
```

- `canvas_create_mem(parent, w, h[, color_format]) -> canvas|nil`：缓冲用 `lv_draw_buf_create` 申请，画布删除时自动释放。
- 颜色约定：`canvas_set_px` / `canvas_fill_bg` / `canvas_draw_rect` 用 `0xRRGGBB`；`canvas_get_px` / `canvas_set_palette` 用 `0xAARRGGBB`。
- `canvas_copy_from(dst, src, x, y)`：把 src 画布整块贴到 dst 的 (x, y)，不用自己拼 `lv_area_t`。
- `canvas_draw_rect(canvas, x, y, w, h[, radius[, color[, opa]]])`：内部走 `lv_canvas_init_layer`/`lv_canvas_finish_layer`，所以 Lua 侧不需要 `lv_layer_t`。
- 更复杂的绘制（文字、图片、渐变）建议还是加 C 侧 helper，或者用 `canvas_get_image()` 把画布当图源。

中文拼音输入（与聊天页同一套实现）：

```lua
-- 候选词容器：键盘会把候选按钮矩阵放进这个容器，自己摆一个等高（约 30px）的 obj 在键盘上方
local cand = lv.obj_create(page)
lv.obj_set_size(cand, 320, 30)
lv.obj_set_scroll_dir(cand, lv.DIR_HOR)
lv.obj_set_style_bg_opa(cand, lv.OPA_TRANSP, lv.PART_MAIN)  -- 透明，别涂白底
lv.obj_add_flag(cand, lv.FLAG_HIDDEN)                       -- 没有候选词时不占地方

local kb = lv.keyboard_create(page)
lv.keyboard_set_candidate_list(kb, cand)        -- 必须在切中文模式前后都成立
lv.keyboard_set_mode(kb, lv.KEYBOARD_MODE_TEXT_LOWER)  -- 默认英文；点键盘上的「英」进中文
```

要点：

- **LVGL 不会「点输入框自动弹键盘」**，键盘显隐完全归应用管。必须自己给 textarea 挂 `EVENT_CLICKED` / `EVENT_FOCUSED` 去显示键盘，否则键盘一旦被收起（例如按键盘自带的「收起」），用户再点输入框就再也没有输入入口。
- 键盘的「收起」会给自己和 textarea 各发一次 `EVENT_CANCEL`。是「只收键盘、留在编辑态」还是「退出编辑」，由应用在这个回调里决定；建议把「编辑态」和「键盘是否可见」拆成两个状态，收起后点输入框还能弹回来。
- 不给 `keyboard_set_candidate_list` 的话，中文候选词无处显示，只能看到拼音在输入框里。
- 键盘自带的 `英`/`中` 键在 `KEYBOARD_MODE_TEXT_LOWER` 与 `KEYBOARD_MODE_IME_CHN` 之间切换，所以**不要**给键盘设自定义 map，否则这两个键就没了。
- 键盘在「完成」时往键盘自己和 textarea 各发一次 `EVENT_READY`。
- 候选词容器要透明底，并且**没有候选词时整条隐藏** —— 候选按钮矩阵由键盘创建，应用只能看容器里子控件是否可见（`obj_get_child` + `obj_has_flag(FLAG_HIDDEN)`）来判断；容器一直显示会多出一条空白，盖住下面的内容。摆位也要避开键盘（或把输入框挪到键盘上方）。
- 中文候选词依赖固件里 `fonts/glyphs.yaml` 的字表；输入法只从拼音词典里取词，字表缺字会显示成方框。

完整生成绑定列表见 `components/lua_runtime/lua_lvgl_gen.h` 的 `register_lvgl_gen()`。

常用常量：

- 对齐：`ALIGN_CENTER`、`ALIGN_TOP_LEFT`、`ALIGN_TOP_MID`、`ALIGN_TOP_RIGHT`、`ALIGN_BOTTOM_MID` 等。
- flag：`FLAG_HIDDEN`、`FLAG_CLICKABLE`、`FLAG_SCROLLABLE`、`FLAG_CHECKABLE` 等。
- state：`STATE_DEFAULT`、`STATE_CHECKED`、`STATE_FOCUSED`、`STATE_PRESSED`、`STATE_DISABLED`。
- part：`PART_MAIN`、`PART_SCROLLBAR`、`PART_INDICATOR`、`PART_ITEMS`、`PART_KNOB`。
- 方向：`DIR_NONE`、`DIR_LEFT`、`DIR_RIGHT`、`DIR_TOP`、`DIR_BOTTOM`、`DIR_HOR`、`DIR_VER`、`DIR_ALL`。
- flex：`FLEX_FLOW_ROW`、`FLEX_FLOW_COLUMN`、`FLEX_FLOW_ROW_WRAP`、`FLEX_ALIGN_CENTER` 等。
- 透明度：`OPA_TRANSP`、`OPA_COVER`。
- 文本：`TEXT_ALIGN_LEFT`、`TEXT_ALIGN_CENTER`、`TEXT_ALIGN_RIGHT`。
- 事件：`EVENT_CLICKED`、`EVENT_VALUE_CHANGED`、`EVENT_FOCUSED`、`EVENT_SCREEN_UNLOAD_START` 等。
