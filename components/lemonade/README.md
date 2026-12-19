# `lemonade` 组件（LemonadeOS 服务层）

跟界面无关的固件底座都收在这里。YAML 里配一个 `lemonade:` 块，lambda 里直接调
`lemonade::storage()` / `chat()` / `media()` / `home()` 这些自由函数（都是静态单例，
组件没配置也能用，只是走默认值）。

## 边界规矩

- **放进来**：数据、状态、IO、解码、模型——"没有 LVGL 也能写、也能验"的东西。
- **不放进**：页面布局、动画、文案、`lv_obj_*` 调用。凡是需要 LVGL 对象的，留在 YAML；
  组件只通过 `void *` 指针或 id 字符串登记外部对象（例如桌面图标的 `lv_obj_t *`）。
- 依赖方向单向：`chat → storage`、`home → storage + media`、`media → storage`。
  本组件不依赖 `lua_runtime` / `app_store` / `usb_msc`（反过来它们可以调 `storage()`）。

## 文件

| 文件 | 作用 |
| --- | --- |
| `lemonade.h/.cpp` | `LemonadeOS` 组件：把 YAML 配置灌进各服务，主循环里驱动 `chat().tick()` |
| `storage.h/.cpp` | 介质解析（SD / 内部）+ 路径、目录、原子写、追加写、跨介质复制 |
| `messages.h/.cpp` | 消息 ring：PSRAM 上的变长记录 + 追加落盘 + 超限压缩（以前叫 `log_store`/`JsonlLog`） |
| `chat.h/.cpp` | 聊天数据层：联系人模型（内存 + 去抖落盘）、频道/私聊两份 ring、旧数据迁移 |
| `media.h/.cpp` | 运行时图片：全屏背景 JPEG、应用图标 PNG，统一 PSRAM 缓存预算 |
| `home.h/.cpp` | 主屏幕模型：扫描 `/sdcard/opt`、图标表、网格坐标、布局持久化 |

## 配置

```yaml
lemonade:
  storage:
    prefer_sd: true            # 有卡写卡；无卡自动回落内部存储
    sd_root: /sdcard/var
    internal_root: /data
  media:
    image_cache_bytes: 1572864 # 图标缓存预算，超了回落 LVGL 文件源
  home:
    app_dir: /sdcard/opt
    grid_cols: 3
    max_icons: 32
    grid_first_x: -96
    grid_dx: 96
    grid_first_y: -45
    grid_dy: 90
```

## 数据落在哪

```
<根>/chat/contacts.json          联系人（favorite / unread / last_*），格式与旧版一致
<根>/chat/pub.jsonl              频道消息，一行一条
<根>/chat/priv/<fnv1a>.jsonl     每个联系人一份，一行一条
<根>/home/layout.json            桌面图标坐标（格式与旧 app_layout.json 一致）
```

`<根>` 在 SD 模式是 `/sdcard/var`，内部模式是 `/data`，由 `storage().on_sd()` 决定。

一行消息长这样：`{"t":"2026-12-05 01:19:10","f":"cookie987","c":"内容"}`

**旧数据迁移**：首次启动时若目标文件不存在，会把内部存储根上的
`contacts.json` / `chat_public.json` / `chat_private_<hash>.json` / `app_layout.json`
导入新位置，原文件改名成 `.bak` 保留（不删，可回滚）。

## 为什么要 SD 卡

ESP32-S3 在写/擦 flash 期间会关 cache，而 PSRAM 走同一个 cache。原来每收到一条聊天消息
都要把整份 200 条的 JSON 重写一遍（十几 KB 的 littlefs 写），这段时间里 LVGL 的 draw
buffer（在 PSRAM 里）完全动不了，所以表现为整屏卡顿。SD 卡走 SDMMC + DMA，不关 cache、
不擦 flash，写卡只占用写它的那个任务。

## 落盘时序（聊天）

1. MQTT 回调 → `chat().append_private/append_public()`：只进 PSRAM ring（加锁，O(1)），
   不碰文件系统。
2. 主循环 `LemonadeOS::loop()` → `chat().tick()`：距上次写入超过 1.5 秒才落盘；
   追加只写新行，文件超过上限 + 32 行才整份压缩一次（`.tmp` + `rename` 原子替换）。
3. 联系人同理：改字段只打脏标记，1.5 秒后写一次 `contacts.json`。

因此断电最多丢最近 1.5 秒的消息，换来的是一条消息几乎零磁盘开销。

## 存储介质切换

- 设置页「消息 → 设置 → 聊天数据存 SD 卡」控制偏好（`switch: platform: lvgl`，
  `restore_mode` 存在 NVS 里）。
- 可用性由 YAML 侧推进来：开机 `sdcard_init`、插拔卡 `sd_card_inserted/removed`、
  USB 读卡器模式进出（`usb_msc.yaml`）都会调 `storage().set_sd_available()`。
- 切换后 `chat().rebind_storage()` 会把内存里的数据整份重写到新根（RAM 是真相，
  磁盘是快照），并把另一个根上还没搬过来的会话复制过去。

## 内存口径

内部 SRAM 是紧资源，这个组件对它的占用被刻意压到很小：

- **消息 ring 全在 PSRAM，且正文变长**：`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`，
  正文多长就占多少，不再按 200 条 × 定长上限一次性预留（以前是 200 × 253 字节 = 50KB）。
  每份 ring 另有一份字节预算，超了从最旧的丢：

  | | 正文上限 | 内存预算 | 条数上限 |
  | --- | --- | --- | --- |
  | 频道 `chat/pub.jsonl` | 199 字节 | 64KB | 200 |
  | 私聊 `chat/priv/*.jsonl` | 3KB | 192KB | 200 |

  预算含记录结构体本身，所以私聊在「全是 3KB 长消息」时约 60 条，在「全是短消息」时
  200 条照样全留。至少留 1 条：单条正文比整份预算还大时也不会被丢。
- **关掉会话就释放**（`close_private()` → `release()`），不是常驻。
- **读写全流式**：追加逐行 `fwrite`、载入逐行 `fgetc`，不再临时拼几十 KB 的
  `std::string`（早期版本正是这个把内部堆打成碎片，看起来像"永久少了 30KB"）。
  载入只读文件尾部 `预算 + 32KB`，行缓冲在 PSRAM（按正文上限 ×6 的转义最坏情况给）。
  行缓冲、行 JSON、载入的每一条记录都用 PSRAM 分配器，不碰内部堆。
- **桌面模型只存最小集**：`HomeApp` 只有 id/title/坐标；图标路径、init/main 路径、
  页面 id 都按需拼（派生出 `ScannedApp`），不再和 YAML 侧的数组重复存 8 份字符串。
- **所有 JSON 文档走 PSRAM 分配器**（`psram_json.h`）：联系人、桌面布局、每条消息的
  行解析、manifest 都不再消耗内部堆做几百次小分配。

排查"内存变少回不来"时看 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)`：
它比 free size 更能说明内部堆有没有被打碎。

## 排查

- 日志 TAG：`lemonade` / `lemonade.storage` / `lemonade.chat` / `lemonade.messages` /
  `lemonade.media` / `lemonade.home`。
- 聊天数据看起来"没写进去"：先看 `lemonade.chat: 聊天存储就绪，根目录 …` 那行确认落点，
  再确认 1.5 秒去抖是否已经过去。
- 桌面图标位置不对：`home/layout.json` 是按图标 id 存的，换顺序不会错位；新应用用网格
  默认位（`default_slot`）。
