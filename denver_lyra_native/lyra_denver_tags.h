#pragma once
#include <stddef.h>
#include <stdint.h>

namespace lyra::media { struct Track; }

// Read bounded MP3 text tags through Denver's native FAT reader.
void denver_read_mp3_tags(const char *path, lyra::media::Track &track);
void denver_read_flac_tags(const char *path, lyra::media::Track &track);
int16_t denver_read_flac_gain(const char *path);
bool denver_read_mp3_lyrics(const char *path, char *out, size_t capacity);

bool denver_mp3_jpeg(int file, uint32_t &offset, uint32_t &length);

uint32_t denver_mp3_artwork_key(int file, uint32_t offset, uint32_t length);
