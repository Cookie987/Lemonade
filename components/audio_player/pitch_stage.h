#pragma once

#include "esphome/core/defines.h"

#include <cstddef>
#include <cstdint>
#include <memory>

#include "esphome/components/ring_buffer/ring_buffer.h"

#if defined(USE_ESP_AUDIO_EFFECTS)
#include <esp_ae_sonic.h>
#endif

namespace esphome::audio {
class AudioSinkTransferBuffer;
}

namespace esphome::speaker {
class Speaker;
}

namespace esphome::audio_player {

/// Optional stage between the decoder and the resampler.
///
/// With preserve_pitch disabled it copies PCM through unchanged and lets the
/// resampler implement varispeed (tempo and pitch both change). With it enabled
/// it time-stretches the PCM with Sonic at unchanged pitch and the resampler
/// only performs the sample-rate conversion.
class PitchStage {
 public:
  static std::unique_ptr<PitchStage> create(std::shared_ptr<ring_buffer::RingBuffer> input_ring,
                                            speaker::Speaker *speaker, uint32_t sample_rate, uint8_t channels,
                                            bool preserve_pitch, float speed);
  ~PitchStage();

  bool set_preserve_pitch(bool preserve_pitch);
  void set_speed(float speed);
  bool preserve_pitch() const { return this->preserve_pitch_; }
  float speed() const { return this->speed_; }

  /// Consumes buffered input and pushes processed PCM into the output ring.
  /// `input_finished` means the upstream decoder will not produce more data.
  void process(bool input_finished);
  bool finished() const { return this->finished_; }

 protected:
  PitchStage(std::shared_ptr<ring_buffer::RingBuffer> input_ring, uint32_t sample_rate, uint8_t channels,
             bool preserve_pitch, float speed);
  bool initialize_(speaker::Speaker *speaker);
  bool open_sonic_();
  void close_sonic_();
  void process_passthrough_();
  void process_sonic_();
  void update_finished_();

  std::shared_ptr<ring_buffer::RingBuffer> input_ring_;
  std::unique_ptr<audio::AudioSinkTransferBuffer> output_transfer_;
  uint32_t sample_rate_;
  uint8_t channels_;
  size_t bytes_per_frame_;
  bool preserve_pitch_;
  float speed_;

  bool input_finished_{false};
  bool sonic_flushed_{false};
  bool finished_{false};

  uint8_t *input_buffer_{nullptr};
  size_t input_len_{0};
  size_t input_offset_{0};

#if defined(USE_ESP_AUDIO_EFFECTS)
  esp_ae_sonic_handle_t sonic_{nullptr};
#endif
};

}  // namespace esphome::audio_player
