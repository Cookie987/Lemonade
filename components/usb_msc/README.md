# usb_msc —— USB 读卡器模式（把 SD 卡当 U 盘交给电脑）

LemonadeOS 只有一个 Type-C 口。平时它要么是 **USB-Serial-JTAG 串口**（日志到电脑），
要么是 **USB 主机**（读插在同一个口上的 USB CDC 设备，例如 K5）。这个组件把它再切成
第三种角色：**USB 设备**，电脑上出现一个可读写的 U 盘，里面就是 SD 卡上的文件。

切换是**运行时**的，不用重新烧写、不用重启：

```yaml
switch:
  - platform: usb_msc
    id: switch_usb_storage
    name: "USB 读卡器模式"
    sd_card: sd                 # sd_mmc_card 的 id
    usb_mode_switch: switch_usb_mode   # 可选：退出后按它的状态还 PHY
    allow_light_sleep: false    # 见下
```

`packages/s3_touch/usb_msc.yaml` 已经这样配好了，挂进 `touch-firmware.yaml`。

* **ON**：Type-C 变成 MSC 设备，PC 上多一个 U 盘（FAT 卷，也就是整张 SD 卡）。
* **OFF**：原路返回 —— MSC 拆掉、SD 卡还给 FATFS（立刻重新挂载）、主机栈重建。

## 为什么不是"直接调个 API 就行"

三个硬约束叠在一起：

1. **只有一个 USB OTG 控制器 + 一份内部 PHY**。主机模式和设备模式不能并存，
   谁要用 PHY 谁就得先把对方的栈卸干净。
2. **`usb_host` 没法自己停**。IDF 的 `usb_host_client_deregister()` 要求客户端
   不持有设备、没有在途传输、也不在 `usb_host_client_handle_events()` 里；
   每个 `USBClient` 的 FreeRTOS 任务常年阻塞在那个函数里。所以必须让客户端任务
   **自己**退出并注销 —— 这部分能力是本仓库 fork 里新加的（见下）。
3. **FATFS 不能和"原始扇区访问"共存**。PC 直接按 512 字节扇区读写，绕过了 ESP32
   这边的 FATFS 缓存；两边同时在写必然把文件系统写坏。所以要把卡从 FATFS 上摘下来。

于是"切换"实际是三段式：

```
进入：USBHost::shutdown()        // 停 client 任务 + usb_host_uninstall()，交还 OTG PHY
      sd_mmc_card::prepare_raw_card()   // 卸 FATFS（顺带 deinit SDMMC host）→ 重新按块设备初始化
      tinyusb_msc_storage_init_sdmmc() + tinyusb_driver_install()   // MSC 设备栈上线

退出：tinyusb_msc_storage_unmount() + tinyusb_driver_uninstall()（顺带删 PHY）
      sd_mmc_card::release_raw_card()   // deinit 裸总线、立刻重挂 FATFS
      USBHost::startup()                // 重装 host 库 + 重启所有 client 任务
      usb_mode 开关的状态重放           // 决定 PHY 留给串口还是给 OTG 主机
```

## 依赖的两处改动

### 1. ESPHome fork（`H:\Github\esphome`）

`esphome/components/usb_host` 增加了客户端/主机的生命周期：

| 新增 | 作用 |
| --- | --- |
| `USBClient::start()` | 注册 client、分配传输缓冲、起事件任务（`setup()` 也走它） |
| `USBClient::stop()` | 让事件任务退出 `usb_host_client_handle_events()` 并由它自己注销；失败会回滚（任务重新拉起） |
| `USBHost::shutdown()` / `startup()` | 依次停/起所有 client，再 `usb_host_uninstall()` / `usb_host_install()` |
| `USBHost::instance()` | 进程内单例，给需要抢 OTG 的组件用 |

两个坑写在这里，改动这段代码前务必看一眼：

* **注销必须由 client 任务自己做**：`usb_host_client_deregister()` 要求
  `handling_events == 0`，所以只能先 `usb_host_client_unblock()` 把阻塞的
  `handle_events()` 叫醒，任务退出循环后再自己注销。注销失败（还有在途传输/接口没释放）
  就回滚：把任务重新拉起来，栈保持原样。
* **`usb_host_uninstall()` 之前要先泵一次事件**：最后一个 client 注销时会置
  `USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS`，而 uninstall 要求 `lib_event_flags == 0`。
  只有 `usb_host_lib_handle_events(0, &flags)` 会读并清掉这些标志，所以
  `uninstall_stack()` 先泵事件、再 uninstall，失败重试 3 次。
* **uninstall 之前必须先把 device 全部 free 掉**（实测踩过，会 `Abort` 死机）：
  `usb_host_uninstall()` 内部是 `ESP_ERROR_CHECK(hub_uninstall())` →
  `hcd_port_deinit()`，而 `hcd_port_deinit()` 要求 **HCD 一条 pipe 都不剩**。
  `usbh` 里只要还留着一个「枚举过但没释放」的 device 对象，它就占着 EP0 的
  default pipe（`usbh.c: usbh_dev_init` 里 `hcd_pipe_alloc`，`usbh_dev_free` 里才
  `hcd_pipe_free`），于是 `ESP_ERROR_CHECK` 直接 `abort()` —— 不是返回错误，是整机重启。
  所以 `shutdown()` 先 `usb_host_device_free_all()`，再泵事件等
  `USB_HOST_LIB_EVENT_FLAGS_ALL_FREE`（最多 1 s），最后用 `usb_host_lib_info()`
  确认 `num_devices == 0` 才敢 uninstall；条件不满足就报错返回，让开关退回 OFF。

`USBClient::loop()` / `transfer_in()` / `transfer_out()` 在停止状态下直接返回，
`USBHost::loop()` 在库没装时直接返回，不会在停栈期间访问已释放的对象。

### 2. 本仓库 `components/sd_mmc_card`

* `set_suspended(true/false)`：暂停 1 s 的探测/重挂循环，避免和读卡器抢 SDMMC host。
* `prepare_raw_card()`：卸 FATFS → `sdmmc_host_init()` + `sdmmc_host_init_slot()` +
  `sdmmc_card_init()`，返回一个**只做了块级初始化**的 `sdmmc_card_t *`。
  注意不能用 IDF 的 `esp_vfs_fat_sdcard_unmount()` 之后再拿旧 card：它会顺手
  `sdmmc_host_deinit()` 并 `free(card)`（`fatfs/vfs/vfs_fat_sdmmc.c: unmount_card_core`），
  所以这里先卸再重新初始化总线。
* `release_raw_card()`：`sdmmc_host_deinit()` + 释放句柄 + 立刻重挂 FATFS。

## 使用注意

1. **切进读卡器模式时口上不能插着 USB 设备**（K5 之类）。IDF 的主机库没有中止在途
   传输的 API，客户端还握着设备时会拒绝注销 —— 这时开关会失败、状态留在 OFF，
   日志里是 `USB device still attached, cannot release the host stack` /
   `Could not stop the USB host stack`。拔掉设备再切即可。
   好消息是：要用 U 盘，本来就得把 K5 拔掉，因为只有一个口。
2. **读卡器模式下 SD 卡对固件不可见**：Lua 应用、应用商店、拼音词库都当"没插卡"，
   `sd_mmc_card` 会 `publish_card_state_(false)`（界面上和拔卡一样）。
   所以进入读卡器模式时会先 `lua_runtime.abort_all()` 把所有 Lua 应用停掉 —— 让它们
   在文件系统还在的时候收尾（关文件、清自己的 LVGL 页面），而不是等卡消失后撞成
   「Lua 脚本错误」页，也减少半途写卡的概率。

   但 `abort_all()` 只是**请求**停止（协作式：脚本在下一个 `rtos.receive` 边界或
   每 1000 条 VM 指令的钩子上才退出），所以它后面必须再走一道**闸门**
   （`lua_runtime::storage_close()`）：

   ```
   abort_all()                       // 请求所有脚本退出
   storage_close(1500)               // 关闸门 + 等在 FATFS 里的那个调用出来
   prepare_raw_card()                // 卸 FATFS、按块设备重新初始化
   ```

   * 闸门一关，Lua 侧的 `fskv.*` / `fs.*` / 下载落盘 / 启动脚本全部直接失败（抛
     `Lua script aborted because the SD card is not available`，按"预期内的停止"
     处理，不弹错误页），**不会再有调用走进 FATFS**。
   * 闸门关之前已经在 FATFS 里的那一个由 `storage_close()` 等它出来。没有这一步时，
     卸挂载会把正在跑 `f_unlink` 的任务脚下的 diskio impl 抽走（
     `ff_diskio_unregister()` 把 `s_impl[pdrv]` 置空），崩在
     `ff_disk_read()`，`EXCVADDR = 0x8` 就是 NULL + 8 处的 `read` 函数指针。
   * 长时间占用 SD 的操作（应用商店安装/刷新、`http.request` 落盘）会声明自己
     （`lua_storage_long_begin/end`），`storage_close()` 见到就直接拒绝切换：开关
     留在 OFF，日志写 `SD card is still in use ... try again`，等它干完再开。
   * 退出读卡器模式、卡重新挂回 FATFS 之后才 `storage_open()`。

3. **那个口这时没有日志**。要看日志走 WiFi：API / Dashboard / MQTT（本工程
   `logger.on_message` 已经把日志发到 `logs/<mac>`），或者引一根 UART0 调试线。
   USB-Serial-JTAG 驱动不卸载也没事：`usb_serial_jtag_vfs.c` 的写路径是 fail-fast
   的（`TX_FLUSH_TIMEOUT_US` = 50 ms，之后 `tx_tried_blocking` 一直丢字节），
   不会把主循环卡死。
4. **light sleep 会杀死 USB**：读卡器模式自己持有 `ESP_PM_APB_FREQ_MAX` +
   `ESP_PM_NO_LIGHT_SLEEP`（逻辑和 `usb_mode` 主机模式那套一样）。
   `allow_light_sleep: true` 能省电，但 U 盘会掉。
5. **和「USB 主机模式」互斥**：两个模式抢同一份 USB PHY，所以谁被开启谁赢 ——
   开主机模式会先把读卡器关掉（`usb_mode` 的 switch 调 `msc_switch->turn_off()`），
   反之开读卡器会先把主机模式关掉。设置页里随后把被占用的那一行置灰、去掉
   `LV_OBJ_FLAG_CLICKABLE`，从 HA/API 硬开也会被 C++ 拒绝（日志里写原因）。

   两种入口的行为略有差别，都是刻意的：

   * **屏幕上**：被占用的那一行点不动（开关 DISABLED + 不可点 + 50% 透明度），
     所以流程是「先把开着的那个关掉，再开另一个」。
   * **HA / MQTT / API**：直接 `turn_on` 另一个会先把当前模式关掉（谁后开谁赢），
     不会出现两个都 ON 的状态。
6. **Windows 上先"安全弹出"再拔线**。PC 的 FAT 驱动有写缓存，拔线前没 flush
   就是文件系统损坏 —— 这条和真 U 盘一样。
7. **速度**是 USB Full-Speed：理论上限 12 Mbps，实测几个百 KB/s 到 ~1 MB/s 量级，
   改几个文件够用，整卡备份会很慢。SD 侧是 4-bit SDMMC，瓶颈在 USB。
8. **只支持 ESP32-S3**（P4/S31 的 USB PHY 结构不同，S2 没有 USB-Serial-JTAG），
   其它 variant 在配置校验阶段就报错。
9. **不会跨重启保持**：`restore_mode: ALWAYS_OFF`，重启永远回到正常模式
   （这是最后的逃生口：万一切换出错，断电重启即可）。

## 实现要点

`switch/usb_msc_switch.cpp`：

* `get_setup_priority()` = `setup_priority::HARDWARE`（排在 `usb_host` 的 BUS 和
  `usb_uart` client 的 IO 之后，保证切换时两个栈都已经在跑）。
* `enter_msc_()` 的次序是「停主机栈 → `lua_runtime.abort_all()` →
  `lua_runtime.storage_close()` → `prepare_raw_card()` → MSC 装栈」，任何一步失败
  都把闸门、FATFS、主机栈按相反顺序还原（`storage_open()` / `release_raw_card()` /
  `restore_host_()`），开关状态与真实状态不会不一致。
* 设备身份：VID/PID = `0x303A/0x4002`（esp_tinyusb 给 MSC 的默认 PID），
  产品串 `LemonadeOS SD Card`，序列号取芯片 MAC。配置描述符由 esp_tinyusb 按
  `CONFIG_TINYUSB_MSC_ENABLED` 生成（单 MSC 接口，bulk EP 64 字节）。
* `CONFIG_TINYUSB_MSC_MOUNT_PATH` 被改成 `/msc`：esp_tinyusb 在 PC 弹出卷时会
  自己把卡挂到固件里（`tud_umount_cb`），这个路径不是固件用的，退出时再卸掉，
  避免它去接管 `/sdcard` 或 `/data`。

## 依赖

`espressif/esp_tinyusb` 钉在 `1.7.6~1`：这一版的 `tinyusb_msc_storage_init_sdmmc()`
接受**已经初始化好的** `sdmmc_card_t *`，正好配合 `prepare_raw_card()`；
2.x/3.x 改成了 handle API，虽然也能用但要跟着改代码。

## 排错

| 现象 | 看什么 |
| --- | --- |
| 开关自己跳回 OFF | 日志 `usb_msc` 标签：多半是 `usb_host` 停不下来（设备还插着）或 `tinyusb_driver_install` 失败 |
| 开关自己跳回 OFF，日志有 `SD card is still in use` | 应用商店在装/刷新，或者有 `http.request` 正在往卡上写文件。等它结束再开；`Lua filesystem call still running after 1500 ms` 则是某个 Lua 任务卡在文件系统调用里超过 1.5 s（大文件拷贝之类） |
| 一翻开关就整机重启，backtrace 里有 `hub_uninstall` / `hcd_port_deinit` | `USBHost::shutdown()` 忘了在 uninstall 前 `usb_host_device_free_all()`：`usbh` 残留 device 占着 EP0 pipe，`hcd_port_deinit()` 变 `ESP_ERROR_CHECK` abort。fork 已修（见上），换固件即可 |
| 一翻开关就重启，backtrace 里有 `lv_obj_is_in_widget_tree` / `cleanup_lvgl_api` / `lv_obj_is_valid` | Lua 运行时的 `LuaEventCb::obj` 是野指针：控件早就删了，但 DELETE 消息没被消费（应用被杀、队列满、handler 已 unref），teardown 里再拿它做 `lv_obj_is_valid()`。已在 `lua_lvgl.cpp` 的 `lua_event_trampoline()` 修：收到 `LV_EVENT_DELETE` 先清 `obj`/`dsc`，再走原来的提前返回 |
| 切进读卡器模式后重启，backtrace 里有 `ff_disk_read` / `f_unlink` / `vfs_fat_unlink` / `l_fskv_get` | FATFS 在某个 Lua 任务还在里面时被卸掉了。见上面「使用注意 2」的闸门（`lua_runtime::storage_close()`）；老固件没有这一步 |
| PC 上没出现 U 盘 | 先确认切成功后 `usb_msc: USB card reader active`；再确认线是数据线、口是那个 Type-C |
| 出现了但显示"需要格式化" | 卡上没有 FAT 分区（比如整卡被写成 ext4）；本组件不改分区表，也不格式化 |
| 写入后文件丢失/卡损坏 | 没安全弹出就拔线；或者卡本身接触不良（4-bit 下 D1/D2/D3 虚焊会读写出错） |
| 退出后没日志 | `usb_mode_switch` 没配或 `usb_mode` 的开关被改成 ON（那就变成了主机模式） |
| 退出后 SD 卡读不到 | 日志 `sd_mmc_card`：`release_raw_card()` 会立刻重挂，失败会每秒重试；真不行断电重启 |

## 当前验证状态

* `esphome config touch3.2_canary.yaml` 通过；`esphome compile touch3.2_canary.yaml`
  通过（Flash 73.1%、RAM 69.8%，app 分区放得下）。
* **尚未上机验证**。上机时要重点看三件事：
  1. 切 ON 之后 PC 是否枚举出 U 盘、容量/文件是否正常；
  2. 在 PC 上写文件、安全弹出、切回 OFF 之后 `/sdcard` 是否立刻能看到改动；
  3. 反复进出几次是否稳定（`usb_host_uninstall()` 每次都要成功，日志里不该出现
     `usb_host_uninstall failed`；反复进出后 K5 主机通道还能不能用）。
