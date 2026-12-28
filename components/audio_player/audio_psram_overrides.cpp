#include "esphome/core/defines.h"

#if defined(USE_AUDIO_PLAYER) && defined(USE_ESP_AUDIO_EFFECTS)

#include "esphome/core/psram_budget.h"

#include <cstddef>

// esp_audio_effects ships weak default wrappers for the media_lib allocator.
// Provide strong definitions so its Sonic time-stretch (and anything else it
// allocates) uses the same strict, 512 KiB shared PSRAM budget as the rest of
// the audio pipeline. These functions never fall back to internal RAM.
//
// This object lives in libsrc.a, which is linked before the prebuilt
// esp_audio_effects archive. AudioPlayer::setup() calls the anchor below so
// the linker is forced to extract this object and make the strong definitions
// visible before the weak ones are pulled in.
extern "C" {

void audio_player_psram_budget_link_anchor() {}

void *media_lib_malloc(size_t size) { return esphome::psram_budget::allocate(size); }

void media_lib_free(void *buf) { esphome::psram_budget::deallocate(buf); }

void *media_lib_caps_malloc_align(size_t align, size_t size, int caps) {
  (void) caps;
  return esphome::psram_budget::allocate_aligned(align, size);
}

void *media_lib_calloc(size_t num, size_t size) { return esphome::psram_budget::allocate_zeroed(num, size); }

void *media_lib_realloc(void *buf, size_t size) { return esphome::psram_budget::reallocate(buf, size); }

}  // extern "C"

#endif
