#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/components/audio_dac/audio_dac.h"

#include <atomic>
#include <esp_pm.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mutex>
#include <string>

namespace esphome::audio_player {

/// Playback state exposed to Lua and C callers.
enum class PlaybackState : uint8_t {
  IDLE = 0,
  PLAYING,
  PAUSED,
  ERROR,
};

class AudioPlayer : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void set_speaker(speaker::Speaker *speaker) { this->speaker_ = speaker; }
  void set_audio_dac(audio_dac::AudioDac *audio_dac) { this->audio_dac_ = audio_dac; }

  /// Starts playback of a local path (`/sdcard/...`, `file://...`) or an HTTP(S) URL.
  /// `owner` identifies the caller (a Lua script path for Lua apps) and is used to stop
  /// playback automatically when that script exits.
  bool play(const std::string &uri, const std::string &owner = "");
  void stop();
  void pause();
  void resume();

  /// Master volume in [0, 1], applied by the ES8311 after the per-playback gain stage.
  void set_master_volume(float volume);
  float get_master_volume() const { return this->master_volume_.load(); }

  /// Master speaker enable switch. When disabled, playback and master-volume
  /// changes are refused, the current session is stopped, and the audio codec
  /// is suspended (even when the screen is on).
  void set_speaker_enabled(bool enabled);
  bool get_speaker_enabled() const { return this->speaker_enabled_.load(); }

  /// Playback speed multiplier. In normal mode the range is [0.25, 4.0] and the
  /// pitch follows the speed. With `preserve_pitch` the range is limited to
  /// [0.5, 2.0] and Sonic time-stretches the PCM so the pitch stays unchanged.
  void set_speed(float speed, bool preserve_pitch = false);
  float get_speed() const { return this->speed_.load(); }
  bool get_preserve_pitch() const { return this->preserve_pitch_.load(); }
  void set_preserve_pitch(bool preserve_pitch);

  /// Per-playback linear PCM gain applied before the master volume, in [0, 2].
  void set_pre_gain(float gain);
  float get_pre_gain() const { return this->pre_gain_.load(); }

  PlaybackState get_state() const { return this->state_.load(); }
  bool is_playing() const { return this->state_.load() == PlaybackState::PLAYING; }
  bool is_active() const {
    const auto state = this->state_.load();
    return state == PlaybackState::PLAYING || state == PlaybackState::PAUSED;
  }
  bool is_codec_suspended() const;
  std::string get_state_string() const;
  std::string get_uri() const;
  std::string get_owner() const;

  /// Called from the main loop every second (or on battery/screen changes).
  /// Sleeps the ES8311 when the screen is off and nothing is playing, or when
  /// battery is below 10%. The low-battery latch only clears above 15%.
  /// `unrestricted` is the developer option that disables these power limits.
  void update_power_policy(bool screen_off, float battery_soc, bool unrestricted);

  /// Stops playback owned by a Lua script that is exiting. Safe to call from any task.
  static void stop_for_owner(const std::string &owner);
  static AudioPlayer *get_global();

 protected:
  static void audio_task_(void *arg);
  void run_playback_(const std::string &uri);
  bool take_pending_(std::string *uri, std::string *owner);
  void clear_pending_();
  void set_state_(PlaybackState state);
  void check_power_();
  void load_master_volume_();
  void save_master_volume_();
  void wake_codec_();
  void ensure_power_lock_();
  void release_power_lock_();

  speaker::Speaker *speaker_{nullptr};
  audio_dac::AudioDac *audio_dac_{nullptr};
  TaskHandle_t task_handle_{nullptr};

  std::atomic<PlaybackState> state_{PlaybackState::IDLE};
  std::atomic<bool> active_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> pause_requested_{false};
  std::atomic<bool> speaker_enabled_{true};
  std::atomic<float> master_volume_{0.5f};
  std::atomic<float> speed_{1.0f};
  std::atomic<bool> preserve_pitch_{false};
  std::atomic<float> pre_gain_{1.0f};
  // Held while a playback session is pending or running so DFS/light sleep
  // cannot lower the APB clock or stop I2S/DMA. Guarded by request_mutex_.
  bool power_locked_{false};
  esp_pm_lock_handle_t pm_apb_lock_{nullptr};

  // Power-policy inputs (main-loop only except the low battery latch read by play()).
  std::atomic<bool> screen_off_{false};
  std::atomic<bool> unrestricted_{false};
  std::atomic<bool> low_battery_latched_{false};
  std::atomic<float> battery_soc_{100.0f};
  uint32_t last_power_check_ms_{0};

  mutable std::mutex request_mutex_;
  std::mutex power_mutex_;
  bool has_pending_{false};
  std::string pending_uri_;
  std::string pending_owner_;
  std::string active_uri_;
  std::string active_owner_;
};

AudioPlayer *get_audio_player();

}  // namespace esphome::audio_player
