/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "lyra_media.h"

#include <cctype>
#include <cstring>

namespace lyra::media::playlist_reader {
// Normalise a local playlist entry without allowing .. to escape the card.
inline bool playlist_entry_path(const char *playlist, const char *entry, char *out)
{
    if (!entry[0] || std::strchr(entry, ':')) return false;
    char joined[kMaxPath * 2];
    size_t prefix = 0;
    if (!std::strncmp(entry, "/sdcard/", 8)) {
        prefix = 0;
    } else if (entry[0] == '/') {
        std::memcpy(joined, "/sdcard", 7);
        prefix = 7;
    } else {
        const char *slash = std::strrchr(playlist, '/');
        if (!slash) return false;
        prefix = static_cast<size_t>(slash - playlist) + 1;
        if (prefix >= sizeof(joined)) return false;
        std::memcpy(joined, playlist, prefix);
    }
    const size_t length = std::strlen(entry);
    if (length >= sizeof(joined) - prefix) return false;
    std::memcpy(joined + prefix, entry, length + 1);
    std::strcpy(out, "/sdcard");
    size_t used = 7;
    char *part = joined + 8;
    while (*part) {
        while (*part == '/') ++part;
        if (!*part) break;
        char *end = std::strchr(part, '/');
        if (end) *end = '\0';
        if (!std::strcmp(part, "..")) {
            if (used == 7) return false;
            while (used > 7 && out[used - 1] != '/') --used;
            --used;
            out[used] = '\0';
        } else if (std::strcmp(part, ".")) {
            const size_t count = std::strlen(part);
            if (used + count + 2 > kMaxPath) return false;
            out[used++] = '/';
            std::memcpy(out + used, part, count + 1);
            used += count;
        }
        if (!end) break;
        part = end + 1;
    }
    return used > 7;
}

// Both platforms keep their own file handles and track-ID policy.
template <typename Read, typename Resolve>
esp_err_t read_entries(const char *path, size_t *indices, size_t capacity, size_t *count,
                       Read read, Resolve resolve)
{
    char line[kMaxPath + 4], chunk[1024];
    size_t used = 0;
    bool overlong = false;
    esp_err_t result = ESP_OK;
    const auto consume_line = [&]() {
        if (overlong) return;
        line[used] = '\0';
        char *entry = line;
        if (used >= 3 && uint8_t(entry[0]) == 0xEF && uint8_t(entry[1]) == 0xBB && uint8_t(entry[2]) == 0xBF) entry += 3;
        while (*entry && std::isspace(static_cast<unsigned char>(*entry))) ++entry;
        size_t length = std::strlen(entry);
        while (length && std::isspace(static_cast<unsigned char>(entry[length - 1]))) entry[--length] = '\0';
        if (!length || entry[0] == '#') return;
        for (char *p = entry; *p; ++p) if (*p == '\\') *p = '/';
        char absolute[kMaxPath];
        size_t index;
        if (!playlist_entry_path(path, entry, absolute)) return;
        bool found = resolve(absolute, &index);
        // Lyra's generated portable playlists use card-root relative paths.
        // Prefer standard playlist-directory relative paths, then try the root.
        if (!found && entry[0] != '/' && std::strncmp(entry, "../", 3)) {
            if (playlist_entry_path("/sdcard/root.m3u", entry, absolute))
                found = resolve(absolute, &index);
        }
        if (!found) return;
        if (*count == capacity) { result = ESP_ERR_INVALID_SIZE; return; }
        indices[(*count)++] = index;
    };
    while (result == ESP_OK) {
        const int bytes = read(chunk, sizeof(chunk));
        if (bytes <= 0) {
            if (bytes < 0) result = ESP_FAIL;
            else if (used || overlong) consume_line();
            break;
        }
        if (static_cast<size_t>(bytes) > sizeof(chunk)) {
            result = ESP_FAIL;
            break;
        }
        for (int i = 0; i < bytes && result == ESP_OK; ++i) {
            if (chunk[i] == '\n') { consume_line(); used = 0; overlong = false; }
            else if (chunk[i] == '\0' || used + 1 >= sizeof(line)) overlong = true;
            else if (!overlong) line[used++] = chunk[i];
        }
    }
    if (result != ESP_OK) *count = 0;
    return result;
}
} // namespace lyra::media::playlist_reader
