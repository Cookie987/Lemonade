#pragma once

#include "esphome/components/lua_runtime/lua_runtime.h"
#include "esphome/components/sd_mmc_card/sd_mmc_card.h"
#include "esphome/components/switch/switch.h"
#include "esphome/core/component.h"

#ifdef CONFIG_PM_ENABLE
#include <esp_pm.h>
#endif

#if defined(USE_ESP32_VARIANT_ESP32S3)
#include "tinyusb_msc.h"
#endif

namespace esphome::usb_msc {

/// Turns the Type-C port into a USB card reader and back, at runtime.
///
/// ON  = the port is a USB *device*: the PC sees the SD card as a mass-storage
///       volume and can read/write files on it. The firmware itself has no SD card
///       while this is active (sd_mmc_card stays suspended and reports "no card").
/// OFF = back to normal: SD card mounted again, USB host stack running again.
///
/// The ESP32-S3 has one USB OTG controller and one internal PHY, so the two roles
/// cannot coexist. Entering therefore tears the host stack down
/// (usb_host::USBHost::shutdown()), takes the card over at block level
/// (sd_mmc_card::prepare_raw_card()) and runs esp_tinyusb's MSC backend on it;
/// leaving does the reverse.
///
/// Requirement: no USB device may be attached when switching on. The IDF host
/// library refuses to deregister a client that still holds a device, and it has no
/// way to abort an in-flight transfer, so the switch reports an error instead of
/// leaving the bus half torn down.
class UsbMscSwitch : public switch_::Switch, public Component {
 public:
  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_sd_card(sd_mmc_card::SdMmc *sd_card) { this->sd_card_ = sd_card; }
  void set_allow_light_sleep(bool allow_light_sleep) { this->allow_light_sleep_ = allow_light_sleep; }
  /// usb_mode's switch: re-applied when the host stack comes back, because installing
  /// it puts the PHY back into host mode while the switch may say "console".
  void set_usb_mode_switch(switch_::Switch *usb_mode_switch) { this->usb_mode_switch_ = usb_mode_switch; }
  /// Optional: Lua apps are stopped before the card is handed over, so they shut down
  /// while the filesystem still exists instead of failing mid-IO (or half-way through a
  /// write) once it disappears.
  void set_lua_runtime(lua_runtime::LuaRuntime *lua_runtime) { this->lua_runtime_ = lua_runtime; }

  bool is_active() const { return this->active_; }

 protected:
  void write_state(bool state) override;
  bool enter_msc_();
  void exit_msc_();
  /// Bring the USB host stack (and with it every usb_uart client) back up.
  bool restore_host_();
  void acquire_pm_locks_();
  void release_pm_locks_();

  sd_mmc_card::SdMmc *sd_card_{nullptr};
  switch_::Switch *usb_mode_switch_{nullptr};
  lua_runtime::LuaRuntime *lua_runtime_{nullptr};
  /// Card handle handed out by sd_mmc_card::prepare_raw_card() while active.
  sdmmc_card_t *raw_card_{nullptr};
  /// esp_tinyusb 3.x storage handle while the card reader is active.
  tinyusb_msc_storage_handle_t msc_storage_{nullptr};
  bool active_{false};
  bool allow_light_sleep_{false};
  bool pm_locks_held_{false};
#ifdef CONFIG_PM_ENABLE
  esp_pm_lock_handle_t apb_lock_{nullptr};
  esp_pm_lock_handle_t no_sleep_lock_{nullptr};
#endif
};

}  // namespace esphome::usb_msc
