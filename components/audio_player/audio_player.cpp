#include "audio_player.h"

#include "esphome/components/audio/audio_decoder.h"
#include "esphome/components/audio/audio_reader.h"
#include "esphome/components/audio/audio_resampler.h"
#include "esphome/components/ring_buffer/ring_buffer.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/psram_budget.h"
#include "pitch_stage.h"

#include <sdkconfig.h>
#include <esp_err.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace esphome::audio_player {

static const char *const TAG = "audio_player";

static constexpr size_t RAW_RING_BUFFER_SIZE = 48 * 1024;
// 64 KiB of decoded PCM holds ~341 ms of 48 kHz stereo 16-bit audio
// (or ~683 ms mono), giving the decoder headroom while Sonic is running.
static constexpr size_t DECODED_RING_BUFFER_SIZE = 64 * 1024;
static constexpr size_t DECODER_TRANSFER_BUFFER_SIZE = 8 * 1024;
static constexpr size_t RESAMPLER_TRANSFER_BUFFER_SIZE = 8 * 1024;
static constexpr size_t RESAMPLER_OUTPUT_RING_BUFFER_SIZE = 8 * 1024;
static constexpr size_t INITIAL_PREBUFFER_BYTES = 8 * 1024;
static constexpr uint32_t OUTPUT_SAMPLE_RATE = 48000;
static constexpr size_t AUDIO_TASK_STACK_SIZE = 8192;
static constexpr UBaseType_t AUDIO_TASK_PRIORITY = 2;
static constexpr size_t AUDIO_PSRAM_BUDGET_BYTES = 512 * 1024;
static constexpr size_t CODEC_PSRAM_RESERVE_MAX = 240 * 1024;
// micro-opus uses a single non-threadsafe 120 KB pseudostack in PSRAM. It is
// allocated on first use and lives until reboot, so its share must stay
// reserved after the first Opus playback ends.
static constexpr size_t OPUS_PSEUDOSTACK_PSRAM_BYTES = 120 * 1024;
static constexpr size_t OPUS_CODEC_PSRAM_RESERVE = 240 * 1024;
static bool s_opus_pseudostack_accounted = false;

extern "C" void audio_player_psram_budget_link_anchor();

static constexpr uint32_t MASTER_VOLUME_PREF_SEED = 0x4C4D4E44UL;  // "LMND"
static constexpr uint32_t MASTER_VOLUME_PREF_KEY = 0xA0D10F1U;

static AudioPlayer *g_audio_player = nullptr;
static constexpr float LOW_BATTERY_SLEEP = 10.0f;
static constexpr float LOW_BATTERY_WAKE = 15.0f;

AudioPlayer *get_audio_player() { return g_audio_player; }

static float clamp_volume(float volume) { return std::clamp(volume, 0.0f, 1.0f); }

static size_t codec_psram_reserve(audio::AudioFileType type) {
  // Upper bounds for the decoder state that is allocated inside the codec
  // libraries. Those libraries are configured as PSRAM-only; this reservation
  // makes them part of the same 512 KiB audio budget as the pipeline buffers.
  switch (type) {
    case audio::AudioFileType::MP3:
      return 32 * 1024;
    case audio::AudioFileType::FLAC:
      return 128 * 1024;
    case audio::AudioFileType::OPUS:
      return s_opus_pseudostack_accounted ? OPUS_CODEC_PSRAM_RESERVE - OPUS_PSEUDOSTACK_PSRAM_BYTES
                                          : OPUS_CODEC_PSRAM_RESERVE;
    case audio::AudioFileType::VORBIS:
      return 128 * 1024;
    case audio::AudioFileType::WAV:
      return 8 * 1024;
    case audio::AudioFileType::NONE:
    default:
      return 8 * 1024;
  }
}

namespace {
class CodecReserveGuard {
 public:
  explicit CodecReserveGuard(size_t bytes) : bytes_(bytes) {}
  ~CodecReserveGuard() {
    if (this->bytes_ != 0) {
      psram_budget::release(this->bytes_);
    }
  }
  CodecReserveGuard(const CodecReserveGuard &) = delete;
  CodecReserveGuard &operator=(const CodecReserveGuard &) = delete;

  bool shrink_to(size_t wanted) {
    if (wanted >= this->bytes_) {
      return false;
    }
    psram_budget::release(this->bytes_ - wanted);
    this->bytes_ = wanted;
    return true;
  }

  /// Converts part of this guard's reservation into a permanent reservation
  /// that survives the guard, so the destructor releases only the remainder.
  void keep_reserved(size_t bytes) {
    if (bytes < this->bytes_) {
      this->bytes_ -= bytes;
    } else {
      this->bytes_ = 0;
    }
  }

 private:
  size_t bytes_;
};
}  // namespace

void AudioPlayer::setup() {
  psram_budget::configure(AUDIO_PSRAM_BUDGET_BYTES);
  // Forces the strong media_lib allocator overrides into the link (see
  // audio_psram_overrides.cpp).
  audio_player_psram_budget_link_anchor();
  g_audio_player = this;
  this->load_master_volume_();
  if (this->speaker_ != nullptr) {
    this->speaker_->set_volume(this->master_volume_.load());
  }

#ifdef CONFIG_PM_ENABLE
  if (esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "audio_apb", &this->pm_apb_lock_) != ESP_OK) {
    ESP_LOGW(TAG, "Failed to create APB power lock");
  }
#endif

  if (xTaskCreatePinnedToCore(audio_task_, "audio_player", AUDIO_TASK_STACK_SIZE, this, AUDIO_TASK_PRIORITY,
                              &this->task_handle_, 0) != pdPASS) {
    ESP_LOGE(TAG, "Failed to create audio task");
    this->mark_failed();
  }
}

void AudioPlayer::load_master_volume_() {
  if (global_preferences == nullptr) {
    return;
  }
  auto pref = global_preferences->make_preference<float>(MASTER_VOLUME_PREF_SEED ^ MASTER_VOLUME_PREF_KEY);
  float volume = this->master_volume_.load();
  if (pref.load(&volume) && std::isfinite(volume)) {
    this->master_volume_.store(clamp_volume(volume));
  }
}

void AudioPlayer::save_master_volume_() {
  if (global_preferences == nullptr) {
    return;
  }
  auto pref = global_preferences->make_preference<float>(MASTER_VOLUME_PREF_SEED ^ MASTER_VOLUME_PREF_KEY);
  float volume = this->master_volume_.load();
  pref.save(&volume);
}

void AudioPlayer::set_master_volume(float volume) {
  if (!this->speaker_enabled_.load()) {
    ESP_LOGW(TAG, "Volume change ignored: speaker is off");
    return;
  }
  volume = clamp_volume(volume);
  if (std::fabs(volume - this->master_volume_.load()) < 0.001f) {
    return;
  }
  this->master_volume_.store(volume);
  if (this->speaker_ != nullptr) {
    this->speaker_->set_volume(volume);
  }
  this->save_master_volume_();
}

void AudioPlayer::set_speaker_enabled(bool enabled) {
  if (this->speaker_enabled_.exchange(enabled) == enabled) {
    return;
  }
  ESP_LOGI(TAG, "Speaker %s", enabled ? "enabled" : "disabled");
  // During boot the LVGL switch can be restored before this component's setup
  // finishes. The first check_power_() after the audio task exists will apply
  // the state, and AudioPlayer::loop() also re-checks the policy.
  if (this->task_handle_ != nullptr) {
    this->check_power_();
  }
}

void AudioPlayer::set_speed(float speed, bool preserve_pitch) {
  if (preserve_pitch) {
    this->speed_.store(std::clamp(speed, 0.5f, 2.0f));
    this->preserve_pitch_.store(true);
  } else {
    this->preserve_pitch_.store(false);
    this->speed_.store(std::clamp(speed, 0.25f, 4.0f));
  }
}

void AudioPlayer::set_preserve_pitch(bool preserve_pitch) {
  if (preserve_pitch) {
    this->speed_.store(std::clamp(this->speed_.load(), 0.5f, 2.0f));
  }
  this->preserve_pitch_.store(preserve_pitch);
}

void AudioPlayer::set_pre_gain(float gain) {
  this->pre_gain_.store(std::clamp(gain, 0.0f, 2.0f));
}

bool AudioPlayer::is_codec_suspended() const { return this->audio_dac_ != nullptr && this->audio_dac_->is_suspended(); }

std::string AudioPlayer::get_state_string() const {
  switch (this->state_.load()) {
    case PlaybackState::IDLE:
      return "IDLE";
    case PlaybackState::PLAYING:
      return "PLAYING";
    case PlaybackState::PAUSED:
      return "PAUSED";
    case PlaybackState::ERROR:
      return "ERROR";
    default:
      return "IDLE";
  }
}

std::string AudioPlayer::get_uri() const {
  std::lock_guard<std::mutex> lock(this->request_mutex_);
  if (!this->active_uri_.empty()) {
    return this->active_uri_;
  }
  return this->pending_uri_;
}

std::string AudioPlayer::get_owner() const {
  std::lock_guard<std::mutex> lock(this->request_mutex_);
  if (!this->active_owner_.empty()) {
    return this->active_owner_;
  }
  return this->pending_owner_;
}

bool AudioPlayer::take_pending_(std::string *uri, std::string *owner) {
  std::lock_guard<std::mutex> lock(this->request_mutex_);
  if (!this->has_pending_) {
    return false;
  }
  *uri = this->pending_uri_;
  *owner = this->pending_owner_;
  this->has_pending_ = false;
  this->pending_uri_.clear();
  this->pending_owner_.clear();
  this->active_uri_ = *uri;
  this->active_owner_ = *owner;
  // A pending request waits for the previous item to stop. Once we take it,
  // clear the stop flag atomically with respect to stop()/play().
  this->stop_requested_.store(false);
  // Mark active while still holding the request lock so a stop()+play() pair
  // arriving before the worker starts cannot lose the stop of this request.
  this->active_.store(true);
  return true;
}

void AudioPlayer::clear_pending_() {
  std::lock_guard<std::mutex> lock(this->request_mutex_);
  this->has_pending_ = false;
  this->pending_uri_.clear();
  this->pending_owner_.clear();
}

void AudioPlayer::set_state_(PlaybackState state) { this->state_.store(state); }

void AudioPlayer::wake_codec_() {
  if (this->audio_dac_ != nullptr && this->audio_dac_->is_suspended()) {
    if (!this->audio_dac_->resume()) {
      ESP_LOGW(TAG, "Failed to resume ES8311");
    }
  }
}

void AudioPlayer::ensure_power_lock_() {
#ifdef CONFIG_PM_ENABLE
  if (this->power_locked_) {
    return;
  }
  // ESP_PM_APB_FREQ_MAX keeps APB at its maximum and is a stronger mode than
  // PM_MODE_LIGHT_SLEEP, so it also prevents automatic light sleep.
  if (this->pm_apb_lock_ != nullptr) esp_pm_lock_acquire(this->pm_apb_lock_);
  this->power_locked_ = true;
#endif
}

void AudioPlayer::release_power_lock_() {
#ifdef CONFIG_PM_ENABLE
  if (!this->power_locked_) {
    return;
  }
  if (this->pm_apb_lock_ != nullptr) esp_pm_lock_release(this->pm_apb_lock_);
  this->power_locked_ = false;
#endif
}

bool AudioPlayer::play(const std::string &uri, const std::string &owner) {
  if (uri.empty() || this->is_failed()) {
    return false;
  }
  if (!this->speaker_enabled_.load()) {
    ESP_LOGW(TAG, "Playback refused: speaker is off");
    return false;
  }
  const bool restricted = !this->unrestricted_.load();
  if (restricted && this->low_battery_latched_.load()) {
    ESP_LOGW(TAG, "Playback refused: battery below 10%% and low-battery limit is enabled");
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(this->request_mutex_);
    this->pending_uri_ = uri;
    this->pending_owner_ = owner;
    this->has_pending_ = true;
    // A paused/active worker must give way so the latest request wins. The
    // worker drains the current item and immediately picks up the pending one.
    if (this->active_.load()) {
      this->stop_requested_.store(true);
    } else {
      this->stop_requested_.store(false);
    }
    // Keep the APB clock up and light sleep out of the I2S enable/disable path.
    this->ensure_power_lock_();
  }
  this->pause_requested_.store(false);
  this->set_state_(PlaybackState::PLAYING);
  {
    std::lock_guard<std::mutex> lock(this->power_mutex_);
    this->wake_codec_();
  }
  if (this->task_handle_ != nullptr) {
    xTaskNotifyGive(this->task_handle_);
  }
  return true;
}

void AudioPlayer::stop() {
  {
    std::lock_guard<std::mutex> lock(this->request_mutex_);
    this->has_pending_ = false;
    this->pending_uri_.clear();
    this->pending_owner_.clear();
    this->stop_requested_.store(true);
  }
  this->pause_requested_.store(false);
  this->set_state_(PlaybackState::IDLE);
  if (this->task_handle_ != nullptr) {
    xTaskNotifyGive(this->task_handle_);
  }
}

void AudioPlayer::pause() {
  if (this->state_.load() == PlaybackState::PLAYING) {
    this->pause_requested_.store(true);
    this->set_state_(PlaybackState::PAUSED);
  }
}

void AudioPlayer::resume() {
  if (this->state_.load() == PlaybackState::PAUSED) {
    this->pause_requested_.store(false);
    this->set_state_(PlaybackState::PLAYING);
    if (this->task_handle_ != nullptr) {
      xTaskNotifyGive(this->task_handle_);
    }
  }
}

void AudioPlayer::stop_for_owner(const std::string &owner) {
  auto *player = g_audio_player;
  if (player == nullptr || owner.empty()) {
    return;
  }

  bool should_stop = false;
  bool pending_cleared = false;
  {
    std::lock_guard<std::mutex> lock(player->request_mutex_);
    if (player->has_pending_ && player->pending_owner_ == owner) {
      player->has_pending_ = false;
      player->pending_uri_.clear();
      player->pending_owner_.clear();
      pending_cleared = true;
    }
    if (!player->active_owner_.empty() && player->active_owner_ == owner) {
      should_stop = true;
      player->stop_requested_.store(true);
    }
  }

  if (should_stop) {
    player->pause_requested_.store(false);
    if (!player->active_.load()) {
      player->set_state_(PlaybackState::IDLE);
    }
  } else if (pending_cleared && !player->active_.load()) {
    player->set_state_(PlaybackState::IDLE);
  }
  if (player->task_handle_ != nullptr) {
    xTaskNotifyGive(player->task_handle_);
  }
}

void AudioPlayer::update_power_policy(bool screen_off, float battery_soc, bool unrestricted) {
  this->screen_off_.store(screen_off);
  this->battery_soc_.store(battery_soc);
  this->unrestricted_.store(unrestricted);

  if (battery_soc < LOW_BATTERY_SLEEP) {
    this->low_battery_latched_.store(true);
  } else if (battery_soc > LOW_BATTERY_WAKE) {
    this->low_battery_latched_.store(false);
  }
  this->check_power_();
}

void AudioPlayer::check_power_() {
  std::lock_guard<std::mutex> lock(this->power_mutex_);
  const bool restricted = !this->unrestricted_.load();
  const bool low_battery = this->low_battery_latched_.load();
  const bool quiet = !this->is_active();
  const bool speaker_off = !this->speaker_enabled_.load();
  const bool sleep_required = speaker_off || (restricted && (low_battery || (this->screen_off_.load() && quiet)));

  if (sleep_required) {
    // A paused session no longer produces sound either; end it so the codec can
    // actually enter suspend and release its playback resources.
    if (this->is_active()) {
      this->stop();
    }
    if (!this->active_.load() && this->audio_dac_ != nullptr && !this->audio_dac_->is_suspended()) {
      // Do not cut the codec while the speaker is still clocking out DMA data. The speaker's
      // loop runs on this same main loop, so request the stop and suspend on a later check.
      if (this->speaker_ != nullptr && !this->speaker_->is_stopped()) {
        this->speaker_->stop();
        return;
      }
      if (this->audio_dac_->suspend()) {
        ESP_LOGI(TAG, "ES8311 suspended by audio power policy");
      } else {
        ESP_LOGW(TAG, "ES8311 suspend failed");
      }
    }
    return;
  }

  if (this->audio_dac_ != nullptr && this->audio_dac_->is_suspended() && !this->active_.load()) {
    if (this->audio_dac_->resume()) {
      ESP_LOGI(TAG, "ES8311 resumed by audio power policy");
    } else {
      ESP_LOGW(TAG, "ES8311 resume failed");
    }
  }
}

void AudioPlayer::loop() {
  const uint32_t now = millis();
  if (now - this->last_power_check_ms_ < 100) {
    return;
  }
  this->last_power_check_ms_ = now;
  this->check_power_();
}

void AudioPlayer::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Audio Player:\n"
                "  Output: 48000 Hz, 16-bit, source channel count\n"
                "  PSRAM buffers: raw %u KiB, decoded %u KiB, transfers %u+%u KiB\n"
                "  Master volume: %.0f%%\n"
                "  Speed: %.2fx, pre-master gain: %.2f",
                (unsigned) (RAW_RING_BUFFER_SIZE / 1024), (unsigned) (DECODED_RING_BUFFER_SIZE / 1024),
                (unsigned) (DECODER_TRANSFER_BUFFER_SIZE / 1024), (unsigned) (RESAMPLER_TRANSFER_BUFFER_SIZE / 1024),
                this->master_volume_.load() * 100.0f, this->speed_.load(), this->pre_gain_.load());
  ESP_LOGCONFIG(TAG, "  Pitch mode: %s", this->preserve_pitch_.load() ? "preserve" : "follow speed");
  ESP_LOGCONFIG(TAG, "  PSRAM budget: %u KiB shared, strict PSRAM-only (no internal fallback)",
                (unsigned) (psram_budget::limit() / 1024));
}

void AudioPlayer::audio_task_(void *arg) {
  auto *self = static_cast<AudioPlayer *>(arg);

  while (true) {
    std::string uri;
    std::string owner;
    if (self->take_pending_(&uri, &owner)) {
      self->run_playback_(uri);
      self->active_.store(false);
      continue;
    }

    self->active_.store(false);
    {
      std::lock_guard<std::mutex> lock(self->request_mutex_);
      if (!self->has_pending_) {
        self->release_power_lock_();
      }
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  }
}

void AudioPlayer::run_playback_([[maybe_unused]] const std::string &uri) {
  bool speaker_paused = false;
  bool failed = false;
  bool natural_end = false;

  auto stop_speaker_safe = [this]() {
    if (this->speaker_ == nullptr) {
      return;
    }
    this->speaker_->stop();
    const uint32_t deadline = millis() + 500;
    while (!this->speaker_->is_stopped() && millis() < deadline) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  };

  auto cleanup = [this, &stop_speaker_safe](bool error) {
    {
      std::lock_guard<std::mutex> lock(this->request_mutex_);
      this->active_owner_.clear();
    }
    if (this->speaker_ != nullptr) {
      this->speaker_->set_pause_state(false);
      if (error) {
        stop_speaker_safe();
        this->set_state_(PlaybackState::ERROR);
      } else if (this->stop_requested_.load()) {
        stop_speaker_safe();
        this->set_state_(PlaybackState::IDLE);
      } else {
        this->set_state_(PlaybackState::IDLE);
      }
    } else {
      this->set_state_(error ? PlaybackState::ERROR : PlaybackState::IDLE);
    }
  };

  if (this->speaker_ == nullptr) {
    cleanup(true);
    return;
  }

  const size_t initial_codec_reserve =
      s_opus_pseudostack_accounted ? 128 * 1024 : CODEC_PSRAM_RESERVE_MAX;
  if (!psram_budget::reserve(initial_codec_reserve)) {
    ESP_LOGE(TAG, "Audio PSRAM budget exhausted before playback (%u/%u KiB used)",
             (unsigned) (psram_budget::used() / 1024), (unsigned) (psram_budget::limit() / 1024));
    cleanup(true);
    return;
  }
  CodecReserveGuard codec_reserve(initial_codec_reserve);

  ESP_LOGI(TAG, "Playback start: %s", uri.c_str());
  this->wake_codec_();

  std::shared_ptr<ring_buffer::RingBuffer> raw_ring = ring_buffer::RingBuffer::create(
      RAW_RING_BUFFER_SIZE, ring_buffer::RingBuffer::MemoryPreference::EXTERNAL_ONLY_BUDGETED);
  std::shared_ptr<ring_buffer::RingBuffer> decoded_ring = ring_buffer::RingBuffer::create(
      DECODED_RING_BUFFER_SIZE, ring_buffer::RingBuffer::MemoryPreference::EXTERNAL_ONLY_BUDGETED);
  if (raw_ring == nullptr || decoded_ring == nullptr) {
    ESP_LOGE(TAG, "Failed to allocate PSRAM ring buffers");
    cleanup(true);
    return;
  }
  std::weak_ptr<ring_buffer::RingBuffer> raw_weak = raw_ring;
  std::weak_ptr<ring_buffer::RingBuffer> decoded_weak = decoded_ring;

  audio::AudioReader reader(DECODER_TRANSFER_BUFFER_SIZE);
  audio::AudioFileType file_type = audio::AudioFileType::NONE;
  esp_err_t err = reader.start(uri, file_type);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to open audio source: %s (%s)", uri.c_str(), esp_err_to_name(err));
    cleanup(true);
    return;
  }
  codec_reserve.shrink_to(codec_psram_reserve(file_type));
  err = reader.add_sink(raw_weak);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach reader sink: %s", esp_err_to_name(err));
    cleanup(true);
    return;
  }

  audio::AudioDecoder decoder(DECODER_TRANSFER_BUFFER_SIZE, DECODER_TRANSFER_BUFFER_SIZE);
  err = decoder.start(file_type);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Unsupported audio format for %s: %s", uri.c_str(), esp_err_to_name(err));
    cleanup(true);
    return;
  }
  err = decoder.add_source(raw_weak);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach decoder source: %s", esp_err_to_name(err));
    cleanup(true);
    return;
  }
  err = decoder.add_sink(decoded_weak);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach decoder sink: %s", esp_err_to_name(err));
    cleanup(true);
    return;
  }

  std::shared_ptr<ring_buffer::RingBuffer> resampler_output_ring = ring_buffer::RingBuffer::create(
      RESAMPLER_OUTPUT_RING_BUFFER_SIZE, ring_buffer::RingBuffer::MemoryPreference::EXTERNAL_ONLY_BUDGETED);
  if (resampler_output_ring == nullptr) {
    ESP_LOGE(TAG, "Failed to allocate PSRAM resampler output ring");
    cleanup(true);
    return;
  }
  std::weak_ptr<ring_buffer::RingBuffer> resampler_output_weak = resampler_output_ring;

  audio::AudioResampler resampler(RESAMPLER_TRANSFER_BUFFER_SIZE, RESAMPLER_TRANSFER_BUFFER_SIZE);
  resampler.set_speed(this->preserve_pitch_.load() ? 1.0f : this->speed_.load());
  resampler.set_gain(this->pre_gain_.load());
  err = resampler.add_source(decoded_weak);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach resampler source: %s", esp_err_to_name(err));
    cleanup(true);
    return;
  }
  err = resampler.add_sink(resampler_output_weak);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to attach resampler sink: %s", esp_err_to_name(err));
    cleanup(true);
    return;
  }

  std::unique_ptr<PitchStage> pitch_stage;
  bool reader_finished = false;
  bool decoder_finished = false;
  bool resampler_finished = false;
  bool resampler_started = false;
  bool playback_started = false;
  audio::AudioStreamInfo input_info;
  audio::AudioStreamInfo output_info;

  while (!this->stop_requested_.load()) {
    if (this->pause_requested_.load()) {
      if (!speaker_paused && this->speaker_ != nullptr) {
        this->speaker_->set_pause_state(true);
        speaker_paused = true;
      }
      vTaskDelay(pdMS_TO_TICKS(20));
      if (this->stop_requested_.load()) {
        break;
      }
      continue;
    }
    if (speaker_paused) {
      if (this->speaker_ != nullptr) {
        this->speaker_->set_pause_state(false);
      }
      speaker_paused = false;
    }

    // Apply speed/gain changes while the stream is live. In pitch-preserving
    // mode Sonic owns the tempo factor and the resampler runs at unity speed.
    if (resampler_started && pitch_stage != nullptr) {
      const bool preserve = this->preserve_pitch_.load();
      const float speed = this->speed_.load();
      if (preserve != pitch_stage->preserve_pitch()) {
        if (preserve) {
          pitch_stage->set_speed(speed);
          if (!pitch_stage->set_preserve_pitch(true)) {
            ESP_LOGE(TAG, "Failed to enable pitch-preserving mode within the PSRAM budget");
            failed = true;
            break;
          }
        } else if (!pitch_stage->set_preserve_pitch(false)) {
          ESP_LOGE(TAG, "Failed to disable pitch-preserving mode");
          failed = true;
          break;
        }
      } else if (preserve) {
        pitch_stage->set_speed(speed);
      }
      resampler.set_speed(preserve ? 1.0f : speed);
      resampler.set_gain(this->pre_gain_.load());
    }

    if (!reader_finished) {
      audio::AudioReaderState reader_state = reader.read();
      if (reader_state == audio::AudioReaderState::FINISHED) {
        reader_finished = true;
      } else if (reader_state == audio::AudioReaderState::FAILED) {
        ESP_LOGE(TAG, "Audio reader failed: %s", uri.c_str());
        failed = true;
        break;
      }
    }

    if (!decoder_finished) {
      audio::AudioDecoderState decoder_state = decoder.decode(reader_finished);
      if (decoder_state == audio::AudioDecoderState::FAILED) {
        ESP_LOGE(TAG, "Audio decoder failed: %s", uri.c_str());
        failed = true;
        break;
      }
      if (decoder_state == audio::AudioDecoderState::FINISHED) {
        decoder_finished = true;
      }

      if (!resampler_started && decoder.get_audio_stream_info().has_value()) {
        input_info = decoder.get_audio_stream_info().value();
        output_info = audio::AudioStreamInfo(16, input_info.get_channels(), OUTPUT_SAMPLE_RATE);
        const bool preserve = this->preserve_pitch_.load();
        const float speed = this->speed_.load();
        resampler.set_speed(preserve ? 1.0f : speed);
        if (resampler.start(input_info, output_info, 16, 4) != ESP_OK) {
          ESP_LOGE(TAG, "Failed to start resampler");
          failed = true;
          break;
        }
        pitch_stage = PitchStage::create(resampler_output_ring, this->speaker_, OUTPUT_SAMPLE_RATE,
                                         input_info.get_channels(), preserve, speed);
        if (pitch_stage == nullptr) {
          ESP_LOGE(TAG, "Failed to start pitch stage within the PSRAM budget");
          failed = true;
          break;
        }
        this->speaker_->set_audio_stream_info(output_info);
        this->speaker_->set_volume(this->master_volume_.load());
        resampler_started = true;
        ESP_LOGI(TAG, "Stream: %u Hz, %u ch -> %u Hz, pitch %s", (unsigned) input_info.get_sample_rate(),
                 (unsigned) input_info.get_channels(), (unsigned) OUTPUT_SAMPLE_RATE,
                 preserve ? "preserved" : "follows speed");
      }
    }

    if (resampler_started) {
      if (!playback_started) {
        const size_t buffered = decoded_ring->available();
        if (reader_finished || buffered >= INITIAL_PREBUFFER_BYTES) {
          playback_started = true;
        }
      }
      if (playback_started) {
        if (!resampler_finished) {
          // The resampler blocks while writing to its (same-task) output ring.
          // Only call it when the ring can accept its whole output transfer
          // buffer; otherwise let the pitch stage drain the ring first. This
          // is the backpressure point when the speaker is saturated, so the
          // audio task never waits on itself.
          if (resampler_output_ring->free() >= RESAMPLER_TRANSFER_BUFFER_SIZE) {
            int32_t ms_differential = 0;
            audio::AudioResamplerState resample_state = resampler.resample(decoder_finished, &ms_differential);
            if (resample_state == audio::AudioResamplerState::FAILED) {
              ESP_LOGE(TAG, "Audio resampler failed");
              failed = true;
              break;
            }
            if (resample_state == audio::AudioResamplerState::FINISHED) {
              resampler_finished = true;
            }
          }
        }
        if (pitch_stage != nullptr) {
          pitch_stage->process(resampler_finished);
        }
      }
    }

    if (decoder_finished && !resampler_started) {
      ESP_LOGE(TAG, "Audio stream ended before a valid header was decoded");
      failed = true;
      break;
    }
    if (decoder_finished && resampler_finished && (pitch_stage == nullptr || pitch_stage->finished())) {
      natural_end = true;
      break;
    }

    if (!reader_finished || !decoder_finished ||
        (playback_started && (!resampler_finished || (pitch_stage != nullptr && !pitch_stage->finished())))) {
      vTaskDelay(1);
    }
  }

  if (!failed) {
    if (this->stop_requested_.load()) {
      stop_speaker_safe();
      this->set_state_(PlaybackState::IDLE);
    } else if (natural_end) {
      this->speaker_->set_pause_state(false);
      this->speaker_->finish();
      const uint32_t deadline = millis() + 3000;
      while (!this->speaker_->is_stopped() && millis() < deadline) {
        if (this->stop_requested_.load()) {
          stop_speaker_safe();
          break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
      }
      if (!this->speaker_->is_stopped()) {
        stop_speaker_safe();
      }
      this->set_state_(PlaybackState::IDLE);
    } else {
      stop_speaker_safe();
      this->set_state_(PlaybackState::IDLE);
    }
  } else {
    stop_speaker_safe();
    this->set_state_(PlaybackState::ERROR);
  }

  if (file_type == audio::AudioFileType::OPUS && resampler_started && !s_opus_pseudostack_accounted) {
    // The codec initialized, so its persistent pseudostack is now in PSRAM.
    // Keep that share reserved; only the transient codec memory is released
    // when this scope exits.
    s_opus_pseudostack_accounted = true;
    codec_reserve.keep_reserved(OPUS_PSEUDOSTACK_PSRAM_BYTES);
  }

  {
    std::lock_guard<std::mutex> lock(this->request_mutex_);
    this->active_owner_.clear();
  }
  ESP_LOGI(TAG, "Playback stopped: %s", uri.c_str());
}

}  // namespace esphome::audio_player
