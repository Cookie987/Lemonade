#include "usb_msc_switch.h"

#ifdef USE_ESP32
#include <cstdio>

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#if defined(USE_ESP32_VARIANT_ESP32S3)
// The host stack has to be stopped before a device stack can own the OTG PHY.
#include "esphome/components/usb_host/usb_host.h"
#include "tinyusb.h"
#include "tusb.h"
#include "tinyusb_msc.h"
#endif

namespace esphome::usb_msc {

static const char *const TAG = "usb_msc";

#if defined(USE_ESP32_VARIANT_ESP32S3)

namespace {

// esp_tinyusb builds the configuration descriptor from Kconfig
// (CONFIG_TINYUSB_MSC_ENABLED -> a single MSC interface), so only the identity
// strings are ours. Index 0 must stay the language ID array: 0 = language, 1..3 =
// manufacturer/product/serial of the device descriptor, 4 = MSC interface string
// (STRID_MSC_INTERFACE in esp_tinyusb's default descriptor).
const char LANG_ID[2] = {0x09, 0x04};
char SERIAL_NUMBER[24] = "lemonade";
const char *STRING_DESCRIPTORS[] = {LANG_ID, "LemonadeOS", "LemonadeOS SD Card", SERIAL_NUMBER, "SD Card"};
constexpr int STRING_DESCRIPTOR_COUNT = 5;

const tusb_desc_device_t DEVICE_DESCRIPTOR = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_UNSPECIFIED,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,   // Espressif VID, as every esp_tinyusb default uses
    .idProduct = 0x4002,  // the auto-assigned "MSC" PID of esp_tinyusb
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

}  // namespace

float UsbMscSwitch::get_setup_priority() const {
  // After usb_host (BUS) and the usb_uart client (IO), so both are up before the
  // switch can be flipped.
  return setup_priority::HARDWARE;
}

void UsbMscSwitch::setup() {
  // Card-reader mode is never resumed across a boot (see __init__.py); the state is
  // published so HA/API shows OFF even if an old preference said otherwise.
  this->publish_state(false);
  if (this->sd_card_ == nullptr) {
    ESP_LOGE(TAG, "No sd_card configured - nothing to export over USB");
    this->mark_failed();
  }
}

void UsbMscSwitch::write_state(bool state) {
  if (state == this->active_) {
    this->publish_state(state);
    return;
  }

  if (state) {
    if (!this->enter_msc_()) {
      // Stay OFF: the port keeps working as a USB host / console.
      this->publish_state(false);
      return;
    }
    this->active_ = true;
    this->publish_state(true);
    return;
  }

  this->exit_msc_();
  this->active_ = false;
  this->publish_state(false);
}

bool UsbMscSwitch::enter_msc_() {
  // 主机模式开着就先关掉它（谁被开启谁赢）：它持有 PHY 和 PM 锁，关掉等于把 PHY
  // 还给 USB-Serial-JTAG，主机栈也会停在干净状态，之后我们才抢得到 OTG。
  if (this->usb_mode_switch_ != nullptr && this->usb_mode_switch_->state) {
    ESP_LOGI(TAG, "USB host mode is active, turning it off first");
    this->usb_mode_switch_->turn_off();
    if (this->usb_mode_switch_->state) {
      ESP_LOGW(TAG, "Could not leave USB host mode");
      return false;
    }
  }

  auto *host = usb_host::USBHost::instance();
  if (host == nullptr || !host->is_installed()) {
    ESP_LOGE(TAG, "USB host stack is not running - cannot hand the OTG peripheral over");
    return false;
  }
  if (this->sd_card_ == nullptr) {
    ESP_LOGE(TAG, "No sd_card configured");
    return false;
  }

  // 1. The host library owns the OTG controller and the PHY, and IDF offers no way to
  //    take the PHY from a live host stack: release it first.
  if (!host->shutdown()) {
    ESP_LOGE(TAG, "Could not stop the USB host stack - unplug any USB device from the port and retry");
    // shutdown() may already have stopped the clients before giving up, so bring the
    // stack back instead of leaving usb_uart dead until the next reboot.
    this->restore_host_();
    return false;
  }

  // 2. SD 卡马上要被摘掉：先让所有 Lua 应用收尾（关文件、清掉自己的 LVGL 页面），
  //    不要等文件系统消失后让它们撞成「Lua 脚本错误」页，也减少半途写卡的概率。
  //    放在主机栈停掉之后：那一步失败时不该白白把用户正在用的应用杀掉。
  if (this->lua_runtime_ != nullptr) {
    ESP_LOGI(TAG, "Stopping Lua apps before the SD card goes to the PC");
    this->lua_runtime_->abort_all();
    if (!this->lua_runtime_->list_apps().empty()) {
      // A script that is still winding down cannot finish here: its LVGL cleanup is queued
      // on the main loop, which is the one we are running on. Let the unmount go ahead -
      // 它剩下的收尾工作由下面的 SD 闸门挡住，不会再碰文件系统。
      ESP_LOGD(TAG, "Lua apps still winding down, taking the card anyway");
    }
  }

  // 3. 关掉 Lua 侧的 SD 闸门。abort_all() 只是"请求停止"：脚本可能还在某个 fskv/fs
  //    调用里（收尾时顺手存一下状态很常见），也可能正阻塞在 http 请求里，等它自己退出
  //    是不能依赖的。闸门一关，新的 Lua 文件系统调用直接失败、不会进 FATFS；已经在里
  //    面的那一个由 storage_close() 等它出来。以前没有这一步，卸挂载会把正在跑
  //    f_unlink 的任务脚下的 diskio impl 抽走 —— 崩在 ff_disk_read()，EXCVADDR 0x8。
  if (this->lua_runtime_ != nullptr && !this->lua_runtime_->storage_close(1500)) {
    ESP_LOGW(TAG, "SD card is still in use (Lua script / app store / download) - not handing it over, try again");
    this->restore_host_();
    return false;
  }

  // 4. Take the card over at block level; FATFS goes away with it.
  sdmmc_card_t *card = this->sd_card_->prepare_raw_card();
  if (card == nullptr) {
    // 卡还在 FATFS 上（prepare_raw_card 自己重新挂回去了），闸门得重新打开。
    if (this->lua_runtime_ != nullptr) this->lua_runtime_->storage_open();
    this->restore_host_();
    return false;
  }
  // 从这里开始卡不在固件这边了：闸门保持关闭，Lua 侧的文件系统调用会直接失败，而不是
  // 撞到已经不在 VFS 里的 /sdcard。

  // 5. esp_tinyusb 3.x: MSC 是 driver + storage 两层。先装驱动，再把卡片注册成
  //    存储后端（所有权直接交给 USB host，不在固件侧挂 FATFS），最后装设备栈。
  tinyusb_msc_driver_config_t msc_driver_config{};
  // esp_tinyusb mounts the card on its own when the PC ejects the volume
  // (tud_umount_cb). Keep that away from /sdcard and /data: this path is never
  // used by the firmware.
  msc_driver_config.user_flags.auto_mount_off = 1;
  esp_err_t err = tinyusb_msc_install_driver(&msc_driver_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "tinyusb_msc_install_driver failed: %s", esp_err_to_name(err));
    this->sd_card_->release_raw_card(card);
    if (this->lua_runtime_ != nullptr) this->lua_runtime_->storage_open();
    this->restore_host_();
    return false;
  }

  esp_vfs_fat_mount_config_t fat_config{};
  fat_config.format_if_mount_failed = false;
  fat_config.max_files = 4;
  fat_config.allocation_unit_size = 16 * 1024;
  tinyusb_msc_storage_config_t storage_config{};
  storage_config.medium.card = card;
  storage_config.fat_fs.config = fat_config;
  storage_config.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
  err = tinyusb_msc_new_storage_sdmmc(&storage_config, &this->msc_storage_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "tinyusb_msc_new_storage_sdmmc failed: %s", esp_err_to_name(err));
    tinyusb_msc_uninstall_driver();
    this->sd_card_->release_raw_card(card);
    if (this->lua_runtime_ != nullptr) this->lua_runtime_->storage_open();
    this->restore_host_();
    return false;
  }

  // The PC keys its driver/volume cache on VID:PID + serial, so give it the chip MAC.
  char mac[MAC_ADDRESS_BUFFER_SIZE];
  get_mac_address_into_buffer(mac);
  snprintf(SERIAL_NUMBER, sizeof(SERIAL_NUMBER), "%s", mac);
  tinyusb_config_t tusb_config{};
  // 内部全速 PHY：phy 配置保持零值（skip_setup=false / self_powered=false），
  // 等价旧 API 的 external_phy=false；PM 锁仍由本组件自己管理（pm_lock_enable=false）。
  tusb_config.port = TINYUSB_PORT_FULL_SPEED_0;
  tusb_config.descriptor.device = &DEVICE_DESCRIPTOR;
  tusb_config.descriptor.string = STRING_DESCRIPTORS;
  tusb_config.descriptor.string_count = STRING_DESCRIPTOR_COUNT;
  err = tinyusb_driver_install(&tusb_config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(err));
    tinyusb_msc_delete_storage(this->msc_storage_);
    this->msc_storage_ = nullptr;
    tinyusb_msc_uninstall_driver();
    this->sd_card_->release_raw_card(card);
    if (this->lua_runtime_ != nullptr) this->lua_runtime_->storage_open();
    this->restore_host_();
    return false;
  }

  this->raw_card_ = card;
  // USB cannot survive light sleep: a pending transfer dies with it and the PC drops
  // the device off the bus. Hold the same locks usb_mode holds in host mode.
  this->acquire_pm_locks_();
  ESP_LOGI(TAG, "USB card reader active - the SD card belongs to the PC until the switch is turned off");
  return true;
}

void UsbMscSwitch::exit_msc_() {
  // auto_mount_off (set on enter) keeps esp_tinyusb from re-mounting the card to
  // the firmware when the PC ejects, so there is no explicit unmount step here.
  esp_err_t err = tinyusb_driver_uninstall();
  if (err != ESP_OK)
    ESP_LOGW(TAG, "tinyusb_driver_uninstall failed: %s", esp_err_to_name(err));
  if (this->msc_storage_ != nullptr) {
    if (tinyusb_msc_delete_storage(this->msc_storage_) != ESP_OK)
      ESP_LOGW(TAG, "tinyusb_msc_delete_storage failed");
    this->msc_storage_ = nullptr;
  }
  err = tinyusb_msc_uninstall_driver();
  if (err != ESP_OK)
    ESP_LOGW(TAG, "tinyusb_msc_uninstall_driver failed: %s", esp_err_to_name(err));

  this->release_pm_locks_();

  if (this->sd_card_ != nullptr)
    this->sd_card_->release_raw_card(this->raw_card_);
  this->raw_card_ = nullptr;

  // 卡已经重新挂回 FATFS，Lua 侧的文件系统调用可以继续了。
  if (this->lua_runtime_ != nullptr) this->lua_runtime_->storage_open();

  if (!this->restore_host_()) {
    this->status_set_error(LOG_STR("USB host restart failed"));
    return;
  }

  // usb_host_install() puts the PHY back into OTG host mode. Who keeps it is usb_mode's
  // decision (USB-Serial-JTAG console vs the OTG host controller), so replay its state
  // instead of leaving the console dead behind the user's back.
  if (this->usb_mode_switch_ != nullptr) {
    if (this->usb_mode_switch_->state) {
      this->usb_mode_switch_->turn_on();
    } else {
      this->usb_mode_switch_->turn_off();
    }
  } else {
    ESP_LOGW(TAG, "No usb_mode switch configured - the USB PHY stays with the OTG host controller");
  }

  this->status_clear_error();
  ESP_LOGI(TAG, "USB card reader stopped - the SD card is back with the firmware");
}

bool UsbMscSwitch::restore_host_() {
  auto *host = usb_host::USBHost::instance();
  if (host == nullptr) {
    ESP_LOGE(TAG, "usb_host component is gone - cannot restore the USB host stack");
    return false;
  }
  if (!host->startup()) {
    ESP_LOGE(TAG, "Failed to bring the USB host stack back up - reboot to recover");
    return false;
  }
  return true;
}

// Same reasoning as usb_mode: as soon as the chip enters light sleep a pending USB
// transfer fails and the device drops off the bus. Both locks pin the PM mode floor
// above PM_MODE_LIGHT_SLEEP.
void UsbMscSwitch::acquire_pm_locks_() {
#ifdef CONFIG_PM_ENABLE
  if (this->allow_light_sleep_ || this->pm_locks_held_)
    return;

  if (this->apb_lock_ == nullptr &&
      esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "usb_msc_apb", &this->apb_lock_) != ESP_OK) {
    this->apb_lock_ = nullptr;
  }
  if (this->no_sleep_lock_ == nullptr &&
      esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_msc_slp", &this->no_sleep_lock_) != ESP_OK) {
    this->no_sleep_lock_ = nullptr;
  }
  if (this->apb_lock_ == nullptr && this->no_sleep_lock_ == nullptr) {
    ESP_LOGW(TAG, "Could not create power management locks - the card reader will drop out when the device sleeps");
    return;
  }
  if (this->apb_lock_ != nullptr)
    esp_pm_lock_acquire(this->apb_lock_);
  if (this->no_sleep_lock_ != nullptr)
    esp_pm_lock_acquire(this->no_sleep_lock_);
  this->pm_locks_held_ = true;
  ESP_LOGI(TAG, "PM locks held (APB max + no light sleep) while the card reader is active");
#endif
}

void UsbMscSwitch::release_pm_locks_() {
#ifdef CONFIG_PM_ENABLE
  if (!this->pm_locks_held_)
    return;
  if (this->apb_lock_ != nullptr)
    esp_pm_lock_release(this->apb_lock_);
  if (this->no_sleep_lock_ != nullptr)
    esp_pm_lock_release(this->no_sleep_lock_);
  this->pm_locks_held_ = false;
  ESP_LOGI(TAG, "PM locks released - light sleep is allowed again");
#endif
}

void UsbMscSwitch::dump_config() {
  LOG_SWITCH("", "USB Card Reader Switch", this);
  ESP_LOGCONFIG(TAG,
                "  Active: %s\n"
                "  Allow light sleep while active: %s%s",
                YESNO(this->active_), YESNO(this->allow_light_sleep_),
                this->pm_locks_held_ ? " (PM locks held)" : "");
}

#else  // not ESP32-S3

float UsbMscSwitch::get_setup_priority() const { return setup_priority::HARDWARE; }

void UsbMscSwitch::setup() {
  this->publish_state(false);
  ESP_LOGE(TAG, "usb_msc only supports the ESP32-S3 (shared USB FSLS PHY)");
  this->mark_failed();
}

void UsbMscSwitch::write_state(bool state) { this->publish_state(false); }
bool UsbMscSwitch::enter_msc_() { return false; }
void UsbMscSwitch::exit_msc_() {}
bool UsbMscSwitch::restore_host_() { return false; }
void UsbMscSwitch::acquire_pm_locks_() {}
void UsbMscSwitch::release_pm_locks_() {}
void UsbMscSwitch::dump_config() { LOG_SWITCH("", "USB Card Reader Switch", this); }

#endif  // USE_ESP32_VARIANT_ESP32S3

}  // namespace esphome::usb_msc
#endif  // USE_ESP32
