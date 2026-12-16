#pragma once

#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Indexed by uncompressed PCM, FLAC, and ALAC respectively.
extern volatile uint32_t denver_pcm_failures[4];
uint32_t denver_pcm_missed_reloads(unsigned format);
extern volatile uint32_t denver_flac_slots;
extern volatile uint32_t denver_flac_max_fill_ms;
extern volatile uint32_t denver_alac_slots, denver_alac_block_bytes, denver_alac_max_fill_ms;
extern volatile uint32_t denver_aac_slots, denver_aac_block_bytes, denver_aac_max_fill_ms;
extern volatile uint32_t denver_pcm_ram_silence_runs;
extern volatile uint32_t denver_pcm_batch_reads;

bool denver_wav_name(const char *path);
const char *denver_pcm_format(const char *path);
bool denver_wav_start(const char *path, uint32_t position_ms, uint8_t volume, uint32_t *duration,
                      bool paused);
bool denver_wav_seek(uint32_t position_ms, uint8_t volume);
uint32_t denver_wav_sample_rate(void);
void denver_wav_stop(void);
bool denver_wav_service(void);
bool denver_wav_service_during_draw(void);
void denver_wav_set_volume(uint8_t volume);
bool denver_wav_set_paused(bool paused, uint8_t volume);

#ifdef __cplusplus
}
#endif
