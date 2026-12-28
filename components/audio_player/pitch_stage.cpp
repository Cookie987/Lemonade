#include "pitch_stage.h"

#include "esphome/components/audio/audio_transfer_buffer.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/log.h"
#include "esphome/core/psram_budget.h"

#include <algorithm>
#include <cstring>

namespace esphome::audio_player {

static const char *const TAG = "audio_player.pitch";

static constexpr size_t PITCH_INPUT_BUFFER_SIZE = 4 * 1024;
static constexpr size_t PITCH_TRANSFER_BUFFER_SIZE = 4 * 1024;

std::unique_ptr<PitchStage> PitchStage::create(std::shared_ptr<ring_buffer::RingBuffer> input_ring,
                                               speaker::Speaker *speaker, uint32_t sample_rate, uint8_t channels,
                                               bool preserve_pitch, float speed) {
  if (input_ring == nullptr || speaker == nullptr || channels == 0 || sample_rate == 0) {
    return nullptr;
  }
  std::unique_ptr<PitchStage> stage(
      new PitchStage(std::move(input_ring), sample_rate, channels, preserve_pitch, speed));
  if (!stage->initialize_(speaker)) {
    return nullptr;
  }
  return stage;
}

PitchStage::PitchStage(std::shared_ptr<ring_buffer::RingBuffer> input_ring, uint32_t sample_rate, uint8_t channels,
                       bool preserve_pitch, float speed)
    : input_ring_(std::move(input_ring)),
      sample_rate_(sample_rate),
      channels_(channels),
      bytes_per_frame_(static_cast<size_t>(channels) * sizeof(int16_t)),
      preserve_pitch_(preserve_pitch),
      speed_(std::clamp(speed, 0.5f, 2.0f)) {
  if (this->bytes_per_frame_ != 0) {
    this->input_buffer_ = static_cast<uint8_t *>(psram_budget::allocate(PITCH_INPUT_BUFFER_SIZE));
  }
}

bool PitchStage::initialize_(speaker::Speaker *speaker) {
  this->output_transfer_ = audio::AudioSinkTransferBuffer::create(PITCH_TRANSFER_BUFFER_SIZE);
  if (this->output_transfer_ == nullptr || this->input_buffer_ == nullptr) {
    ESP_LOGE(TAG, "Failed to allocate pitch-stage PSRAM buffers");
    return false;
  }
  this->output_transfer_->set_sink(speaker);
  if (this->preserve_pitch_ && !this->open_sonic_()) {
    return false;
  }
  return true;
}

PitchStage::~PitchStage() {
  this->close_sonic_();
  if (this->input_buffer_ != nullptr) {
    psram_budget::deallocate(this->input_buffer_);
    this->input_buffer_ = nullptr;
  }
}

bool PitchStage::open_sonic_() {
#if defined(USE_ESP_AUDIO_EFFECTS)
  if (this->sonic_ != nullptr) {
    return true;
  }
  esp_ae_sonic_cfg_t cfg{};
  cfg.sample_rate = this->sample_rate_;
  cfg.channel = this->channels_;
  cfg.bits_per_sample = 16;
  esp_ae_err_t err = esp_ae_sonic_open(&cfg, &this->sonic_);
  if (err != ESP_AE_ERR_OK) {
    ESP_LOGE(TAG, "Failed to open Sonic at %u Hz / %u ch (%d)", (unsigned) this->sample_rate_,
             (unsigned) this->channels_, (int) err);
    this->sonic_ = nullptr;
    return false;
  }
  err = esp_ae_sonic_set_pitch(this->sonic_, 1.0f);
  if (err == ESP_AE_ERR_OK) {
    err = esp_ae_sonic_set_speed(this->sonic_, this->speed_);
  }
  if (err != ESP_AE_ERR_OK) {
    ESP_LOGE(TAG, "Failed to configure Sonic (%d)", (int) err);
    this->close_sonic_();
    return false;
  }
  ESP_LOGD(TAG, "Sonic enabled at %u Hz / %u ch / %.2fx", (unsigned) this->sample_rate_,
           (unsigned) this->channels_, this->speed_);
  return true;
#else
  return false;
#endif
}

void PitchStage::close_sonic_() {
#if defined(USE_ESP_AUDIO_EFFECTS)
  if (this->sonic_ != nullptr) {
    esp_ae_sonic_close(this->sonic_);
    this->sonic_ = nullptr;
  }
#endif
}

bool PitchStage::set_preserve_pitch(bool preserve_pitch) {
  if (preserve_pitch == this->preserve_pitch_) {
    return true;
  }
  if (preserve_pitch) {
    if (!this->open_sonic_()) {
      return false;
    }
  } else {
    this->close_sonic_();
  }
  this->preserve_pitch_ = preserve_pitch;
  // Keep any PCM already prefetched from the resampler. The new mode will
  // consume it instead of dropping it; only Sonic's internal look-ahead is
  // discarded when leaving pitch-preserving mode.
  this->sonic_flushed_ = false;
  this->finished_ = false;
  return true;
}

void PitchStage::set_speed(float speed) {
  const float clamped = std::clamp(speed, 0.5f, 2.0f);
  if (clamped == this->speed_) {
    return;
  }
  this->speed_ = clamped;
#if defined(USE_ESP_AUDIO_EFFECTS)
  if (this->sonic_ != nullptr) {
    const esp_ae_err_t err = esp_ae_sonic_set_speed(this->sonic_, this->speed_);
    if (err != ESP_AE_ERR_OK) {
      ESP_LOGW(TAG, "Failed to set Sonic speed %.2fx (%d)", this->speed_, (int) err);
    }
  }
#endif
}

void PitchStage::process(bool input_finished) {
  if (this->finished_) {
    return;
  }
  if (input_finished) {
    this->input_finished_ = true;
  }

  // Push any pending processed data first so the transfer buffer has room.
  this->output_transfer_->transfer_data_to_sink(0, false);
  if (this->preserve_pitch_) {
    this->process_sonic_();
  } else {
    this->process_passthrough_();
  }
  this->output_transfer_->transfer_data_to_sink(0, false);
  this->update_finished_();
}

void PitchStage::process_passthrough_() {
  size_t free_bytes = this->output_transfer_->free();
  free_bytes -= free_bytes % this->bytes_per_frame_;
  if (free_bytes == 0) {
    return;
  }
  // A mode switch can leave a small amount of PCM prefetched for Sonic. Feed
  // that first so it is not lost when pitch preservation is turned off.
  if (this->input_offset_ < this->input_len_) {
    size_t pending = this->input_len_ - this->input_offset_;
    size_t copy_bytes = std::min(pending, free_bytes);
    copy_bytes -= copy_bytes % this->bytes_per_frame_;
    if (copy_bytes > 0) {
      std::memcpy(this->output_transfer_->get_buffer_end(), this->input_buffer_ + this->input_offset_, copy_bytes);
      this->output_transfer_->increase_buffer_length(copy_bytes);
      this->input_offset_ += copy_bytes;
    }
    if (this->input_offset_ >= this->input_len_) {
      this->input_offset_ = 0;
      this->input_len_ = 0;
    } else {
      return;
    }
  }
  free_bytes = this->output_transfer_->free();
  free_bytes -= free_bytes % this->bytes_per_frame_;
  if (free_bytes == 0) {
    return;
  }
  const size_t bytes =
      this->input_ring_->read(this->output_transfer_->get_buffer_end(), free_bytes, 0);
  if (bytes > 0) {
    this->output_transfer_->increase_buffer_length(bytes);
  }
}

void PitchStage::process_sonic_() {
#if defined(USE_ESP_AUDIO_EFFECTS)
  if (this->sonic_ == nullptr) {
    return;
  }
  const size_t frame_bytes = this->bytes_per_frame_;

  if (this->input_offset_ >= this->input_len_) {
    this->input_offset_ = 0;
    this->input_len_ = 0;
    const size_t max_read = PITCH_INPUT_BUFFER_SIZE - (PITCH_INPUT_BUFFER_SIZE % frame_bytes);
    this->input_len_ = this->input_ring_->read(this->input_buffer_, max_read, 0);
  }

  const size_t in_frames = (this->input_len_ - this->input_offset_) / frame_bytes;
  const size_t out_frames_cap = this->output_transfer_->free() / frame_bytes;
  if (out_frames_cap == 0 || (in_frames == 0 && !this->input_finished_)) {
    return;
  }

  esp_ae_sonic_in_data_t in_data{};
  in_data.samples = this->input_buffer_ + this->input_offset_;
  in_data.num = static_cast<uint32_t>(in_frames);
  esp_ae_sonic_out_data_t out_data{};
  out_data.samples = this->output_transfer_->get_buffer_end();
  out_data.needed_num = static_cast<uint32_t>(out_frames_cap);

  const esp_ae_err_t err = esp_ae_sonic_process(this->sonic_, &in_data, &out_data);
  if (err != ESP_AE_ERR_OK) {
    ESP_LOGW(TAG, "Sonic process failed (%d)", (int) err);
    return;
  }
  if (out_data.out_num > 0) {
    this->output_transfer_->increase_buffer_length(out_data.out_num * frame_bytes);
  }
  this->input_offset_ += in_data.consume_num * frame_bytes;
  if (this->input_offset_ >= this->input_len_) {
    this->input_offset_ = 0;
    this->input_len_ = 0;
  }

  if (this->input_finished_ && in_frames == 0 && this->input_len_ == 0 &&
      this->input_ring_->available() == 0 && out_data.out_num == 0) {
    // No input and no cached output: the zero-input call has flushed Sonic.
    this->sonic_flushed_ = true;
  }
#endif
}

void PitchStage::update_finished_() {
  const bool input_drained = this->input_finished_ && this->input_ring_->available() == 0;
  if (!input_drained) {
    this->finished_ = false;
    return;
  }
  if (this->preserve_pitch_) {
    this->finished_ = this->input_len_ == 0 && this->sonic_flushed_ &&
                      this->output_transfer_->available() == 0;
  } else {
    this->finished_ = this->input_len_ == 0 && this->output_transfer_->available() == 0;
  }
}

}  // namespace esphome::audio_player
