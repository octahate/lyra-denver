#include "lyra_denver_tags.h"
#include "denver_sd.h"
#include "lyra_media.h"
#include "lyra_denver_audio.h"

#include <cstdio>
#include <cstring>

namespace {
uint32_t number(const uint8_t *data, unsigned bytes, unsigned bits)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        if (bits == 7 && (data[i] & 0x80))
            return 0;
        value = (value << bits) | data[i];
    }
    return value;
}

void text(char *out, size_t capacity, const uint8_t *data, size_t size, unsigned encoding, bool lyrics = false)
{
    size_t used = 0;
    const bool wide = encoding == 1 || encoding == 2 || encoding == 4;
    const bool bom_le = encoding == 1 && size >= 2 && data[0] == 0xff && data[1] == 0xfe;
    const bool little = encoding == 4 || bom_le;
    if (encoding == 1 && size >= 2 &&
        ((data[0] == 0xfe && data[1] == 0xff) || bom_le)) {
        data += 2;
        size -= 2;
    }
    for (size_t i = 0; i < size;) {
        unsigned ch = data[i++];
        if (wide) {
            if (i == size)
                break;
            const unsigned next = data[i++];
            ch = little ? (next << 8) | ch : (ch << 8) | next;
        }
        if (!ch)
            break;
        if (ch < 32 && !(lyrics && (ch == '\n' || ch == '\r' || ch == '\t')))
            continue;
        if (encoding == 3 && ch >= 128) {
            const unsigned extra = ch < 0xc2 ? 0 : ch < 0xe0 ? 1 : ch < 0xf0 ? 2 : ch <= 0xf4 ? 3 : 0;
            if (!extra || size - i < extra || capacity - used <= extra + 1)
                break;
            bool valid = true;
            for (unsigned j = 0; j < extra; ++j)
                valid &= (data[i + j] & 0xc0) == 0x80;
            if (!valid)
                break;
            out[used++] = static_cast<char>(ch);
            std::memcpy(out + used, data + i, extra);
            used += extra;
            i += extra;
        } else if (ch < 128) {
            if (used + 1 >= capacity) break;
            out[used++] = static_cast<char>(ch);
        } else if (ch < 0x800) {
            if (used + 2 >= capacity) break;
            out[used++] = static_cast<char>(0xc0 | (ch >> 6));
            out[used++] = static_cast<char>(0x80 | (ch & 63));
        } else if (ch < 0xd800 || ch > 0xdfff) {
            if (used + 3 >= capacity) break;
            out[used++] = static_cast<char>(0xe0 | (ch >> 12));
            out[used++] = static_cast<char>(0x80 | ((ch >> 6) & 63));
            out[used++] = static_cast<char>(0x80 | (ch & 63));
        }
    }
    while (used && out[used - 1] == ' ')
        --used;
    out[used] = '\0';
}

bool read_at(int file, uint32_t at, void *buffer, size_t size)
{
    return denver_sd_seek(file, static_cast<int32_t>(at)) >= 0 &&
        denver_sd_read(file, buffer, size) == static_cast<int>(size);
}

bool key_equals(const char *value, const char *expected)
{
    while (*expected) {
        const unsigned char c = *value++;
        if ((c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c) != *expected++)
            return false;
    }
    return *value == 0;
}

int16_t track_gain(const char *value)
{
    while (*value == ' ' || *value == '\t') ++value;
    const bool negative = *value == '-';
    if (*value == '+' || negative) ++value;
    unsigned db = 0;
    bool digit = false;
    while (*value >= '0' && *value <= '9') {
        if (db < 120) db = db * 10 + (*value - '0');
        ++value;
        digit = true;
    }
    unsigned tenths = db * 10;
    if (*value == '.') {
        ++value;
        if (*value >= '0' && *value <= '9') {
            tenths += *value++ - '0';
            digit = true;
            if (*value >= '5' && *value <= '9') ++tenths;
            while (*value >= '0' && *value <= '9') ++value;
        }
    }
    while (*value == ' ' || *value == '\t') ++value;
    if (!digit || (*value && !key_equals(value, "DB"))) return 0;
    if (tenths > 120) tenths = 120;
    return negative ? -static_cast<int>(tenths) : static_cast<int>(tenths);
}

size_t terminator(const uint8_t *data, size_t size, unsigned encoding)
{
    const unsigned width = encoding == 1 || encoding == 2 ? 2 : 1;
    for (size_t at = 0; at + width <= size; at += width) {
        if (!data[at] && (width == 1 || !data[at + 1])) return at + width;
    }
    return 0;
}

bool apic_jpeg(int file, uint32_t at, uint32_t bytes, uint32_t &offset, uint32_t &length)
{
    uint8_t prefix[160];
    const unsigned count = bytes < sizeof(prefix) ? bytes : sizeof(prefix);
    if (count <= 14 || !read_at(file, at, prefix, count) ||
        std::memcmp(prefix + 1, "image/jpeg", sizeof("image/jpeg"))) return false;
    const unsigned description = 1 + sizeof("image/jpeg") + 1;
    const unsigned encoding = prefix[0];
    const size_t skip = encoding <= 3 ?
        terminator(prefix + description, count - description, encoding) : 0;
    const uint32_t start = description + skip;
    if (!skip || start + 2 > count || prefix[start] != 0xff || prefix[start + 1] != 0xd8)
        return false;
    offset = at + start;
    length = bytes - start;
    return true;
}

bool id3_frames(int file, const uint8_t *header, uint8_t *buffer, size_t buffer_size,
                lyra::media::Track *track, char *lyrics, size_t capacity)
{
    const unsigned version = header[3], flags = header[5];
    if ((version != 3 && version != 4) || (flags & 0x80)) return false;
    const uint32_t end = 10 + number(header + 6, 4, 7);
    const int file_size = denver_sd_size(file);
    if (file_size < 10 || end > static_cast<uint32_t>(file_size)) return false;
    uint32_t at = 10;
    uint8_t frame[10];
    if (flags & 0x40) {
        if (end - at < 4 || !read_at(file, at, frame, 4)) return false;
        const uint32_t length = number(frame, 4, version == 4 ? 7 : 8);
        const uint32_t total = length + (version == 3 ? 4u : 0u);
        if (length < 4 || total < length || total > end - at) return false;
        at += total;
    }
    for (unsigned i = 0; i < 96u && at + 10 <= end; ++i) {
        if (i && !(i & 7u)) lyra_denver_audio_poll();
        if (!read_at(file, at, frame, sizeof(frame)) || !frame[0]) break;
        const uint32_t length = number(frame + 4, 4, version == 4 ? 7 : 8);
        at += 10;
        if (!length || length > end - at) break;
        if (track && !track->artwork_key && frame[9] == 0 && !std::memcmp(frame, "APIC", 4)) {
            uint32_t offset, bytes;
            if (apic_jpeg(file, at, length, offset, bytes))
                track->artwork_key = denver_mp3_artwork_key(file, offset, bytes);
        }
        const bool selected = track ? frame[0] == 'T' : !std::memcmp(frame, "USLT", 4);
        const bool unsupported = version == 3 ? ((frame[9] & 0xC0u) != 0) : ((frame[9] & 0x0Eu) != 0);
        uint32_t prefix = 0;
        if (version == 3) {
            if (frame[9] & 0x20u) prefix += 1;
        } else {
            if (frame[9] & 0x40u) prefix += 1;
            if (frame[9] & 0x01u) prefix += 4;
        }
        if (selected && !unsupported && prefix < length) {
            const uint32_t payload = length - prefix;
            const size_t size = payload < buffer_size ? payload : buffer_size;
            if (!read_at(file, at + prefix, buffer, size)) break;
            const unsigned encoding = buffer[0];
            if (encoding <= 3 && size > 1) {
                const uint8_t *value = buffer + 1;
                const unsigned inherited = encoding == 1 && size >= 3 &&
                    value[0] == 0xff && value[1] == 0xfe ? 4 : encoding;
                if (track) {
                    const auto set = [&](auto &field) { text(field, sizeof(field), value, size - 1, encoding); };
                    if (!std::memcmp(frame, "TIT2", 4)) set(track->title);
                    else if (!std::memcmp(frame, "TPE1", 4)) set(track->artist);
                    else if (!std::memcmp(frame, "TALB", 4)) set(track->album);
                    else if (!std::memcmp(frame, "TCON", 4)) set(track->genre);
                    else if (!std::memcmp(frame, "TYER", 4) || !std::memcmp(frame, "TDRC", 4)) set(track->year);
                    else if (!std::memcmp(frame, "TXXX", 4)) {
                        const size_t skip = terminator(value, size - 1, encoding);
                        char field[32];
                        if (skip && skip < size - 1) {
                            text(field, sizeof(field), value, skip, encoding);
                            if (key_equals(field, "REPLAYGAIN_TRACK_GAIN")) {
                                const uint8_t *gain = value + skip;
                                const size_t bytes = size - 1 - skip;
                                const bool own_bom = encoding == 1 && bytes >= 2 &&
                                    ((gain[0] == 0xff && gain[1] == 0xfe) || (gain[0] == 0xfe && gain[1] == 0xff));
                                text(field, sizeof(field), gain, bytes, own_bom ? encoding : inherited);
                                track->replay_gain_tenths_db = track_gain(field);
                            }
                        }
                    }
                } else if (size > 4) {
                    const uint8_t *description = buffer + 4;
                    const size_t skip = terminator(description, size - 4, encoding);
                    if (skip && skip < size - 4) {
                        const uint8_t *body = description + skip;
                        const size_t bytes = size - 4 - skip;
                        unsigned body_encoding = encoding;
                        const bool own_bom = encoding == 1 && bytes >= 2 &&
                            ((body[0] == 0xff && body[1] == 0xfe) || (body[0] == 0xfe && body[1] == 0xff));
                        if (encoding == 1 && !own_bom && description[0] == 0xff && description[1] == 0xfe)
                            body_encoding = 4;
                        text(lyrics, capacity, body, bytes, body_encoding, true);
                        if (*lyrics) return true;
                    }
                }
            }
        }
        at += length;
    }
    return false;
}
}

void denver_read_mp3_tags(const char *path, lyra::media::Track &track)
{
    const int file = denver_sd_open(path);
    if (file < 0 || file > 3)
        return;
    uint8_t buffer[1024];
    uint8_t header[10];
    const bool has_id3v2 = denver_sd_read(file, header, sizeof(header)) == sizeof(header) &&
        !std::memcmp(header, "ID3", 3);
    if (has_id3v2)
        id3_frames(file, header, buffer, sizeof(buffer), &track, nullptr, 0);
    if (!track.artist[0] || !track.album[0] || !track.title[0]) {
        const int size = denver_sd_size(file);
        if (size >= 128 && size < (32 * 1024 * 1024) &&
            denver_sd_seek(file, size - 128) >= 0 &&
            denver_sd_read(file, buffer, 128) == 128 && !std::memcmp(buffer, "TAG", 3)) {
            if (!track.title[0]) text(track.title, sizeof(track.title), buffer + 3, 30, 0);
            if (!track.artist[0]) text(track.artist, sizeof(track.artist), buffer + 33, 30, 0);
            if (!track.album[0]) text(track.album, sizeof(track.album), buffer + 63, 30, 0);
            if (!track.year[0]) text(track.year, sizeof(track.year), buffer + 93, 4, 0);
        }
    }
    denver_sd_close(file);
}

bool denver_mp3_jpeg(int file, uint32_t &offset, uint32_t &length)
{
    uint8_t header[10], frame[10];
    if (!read_at(file, 0, header, sizeof(header)) || std::memcmp(header, "ID3", 3) ||
        (header[3] != 3 && header[3] != 4) || (header[5] & 0x80))
        return false;
    const unsigned version = header[3];
    const int size = denver_sd_size(file);
    const uint32_t end = 10 + number(header + 6, 4, 7);
    if (size < 10 || end > static_cast<uint32_t>(size)) return false;
    uint32_t at = 10;
    if (header[5] & 0x40) {
        if (end - at < 4 || !read_at(file, at, frame, 4)) return false;
        const uint32_t ext = number(frame, 4, version == 4 ? 7 : 8);
        const uint32_t total = ext + (version == 3 ? 4u : 0u);
        if (ext < 4 || total < ext || total > end - at) return false;
        at += total;
    }
    for (unsigned i = 0; i < 96 && at + 10 <= end; ++i) {
        if (i && !(i & 7u)) lyra_denver_audio_poll();
        if (!read_at(file, at, frame, sizeof(frame)) || !frame[0]) break;
        const uint32_t bytes = number(frame + 4, 4, version == 4 ? 7 : 8);
        at += 10;
        if (!bytes || bytes > end - at) break;
        if (frame[9] == 0 && !std::memcmp(frame, "APIC", 4) &&
            apic_jpeg(file, at, bytes, offset, length)) return true;
        at += bytes;
    }
    return false;
}

uint32_t denver_mp3_artwork_key(int file, uint32_t offset, uint32_t length)
{
    uint8_t prefix[512];
    const unsigned count = length < sizeof(prefix) ? length : sizeof(prefix);
    if (!count || !read_at(file, offset, prefix, count)) return 0;
    uint32_t fingerprint = 2166136261u ^ length;
    for (unsigned i = 0; i < count; ++i)
        fingerprint = (fingerprint ^ prefix[i]) * 16777619u;
    return fingerprint;
}

bool denver_read_mp3_lyrics(const char *path, char *out, size_t capacity)
{
    if (!path || !out || capacity < 2) return false;
    int file = denver_sd_open(path);
    if ((file < 0 || file > 3) && path[0] != '/') {
        char slash_path[256];
        snprintf(slash_path, sizeof(slash_path), "/%s", path);
        file = denver_sd_open(slash_path);
    }
    if ((file < 0 || file > 3) && path[0] == '/') {
        file = denver_sd_open(path + 1);
    }
    if (file < 0 || file > 3) return false;
    uint8_t header[10], buffer[2048];
    const bool loaded = denver_sd_read(file, header, sizeof(header)) == sizeof(header) &&
        !std::memcmp(header, "ID3", 3) &&
        id3_frames(file, header, buffer, sizeof(buffer), nullptr, out, capacity);
    denver_sd_close(file);
    return loaded;
}

struct FlacTagReader {
    int file;
    uint32_t file_pos;
    uint32_t buf_pos;
    uint32_t buf_len;
    uint8_t buffer[1024];

    bool read(void *dst, size_t len) {
        uint8_t *out = static_cast<uint8_t *>(dst);
        while (len > 0) {
            if (buf_pos >= buf_len) {
                const int n = denver_sd_read(file, buffer, sizeof(buffer));
                if (n <= 0) return false;
                buf_pos = 0;
                buf_len = static_cast<uint32_t>(n);
            }
            const size_t avail = buf_len - buf_pos;
            const size_t take = (len < avail) ? len : avail;
            std::memcpy(out, buffer + buf_pos, take);
            buf_pos += take;
            file_pos += take;
            out += take;
            len -= take;
        }
        return true;
    }

    bool skip(size_t len) {
        while (len > 0) {
            if (buf_pos < buf_len) {
                const size_t avail = buf_len - buf_pos;
                const size_t take = (len < avail) ? len : avail;
                buf_pos += take;
                file_pos += take;
                len -= take;
            } else {
                buf_pos = 0;
                buf_len = 0;
                file_pos += len;
                if (denver_sd_seek(file, static_cast<int32_t>(file_pos)) < 0) return false;
                return true;
            }
        }
        return true;
    }

    bool read_u32_le(uint32_t &val) {
        uint8_t b[4];
        if (!read(b, 4)) return false;
        val = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
              (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
        return true;
    }
};

void denver_read_flac_tags(const char *path, lyra::media::Track &track)
{
    const int file = denver_sd_open(path);
    if (file < 0 || file > 3) return;
    const int size = denver_sd_size(file);
    if (size < 8) { denver_sd_close(file); return; }

    FlacTagReader reader{};
    reader.file = file;
    uint8_t magic[4];
    if (!reader.read(magic, 4) || std::memcmp(magic, "fLaC", 4) != 0) {
        denver_sd_close(file);
        return;
    }
    bool is_last = false;
    while (!is_last && reader.file_pos + 4 <= static_cast<uint32_t>(size)) {
        uint8_t header[4];
        if (!reader.read(header, 4)) break;
        is_last = (header[0] & 0x80) != 0;
        const unsigned block_type = header[0] & 0x7F;
        const uint32_t block_length = (static_cast<uint32_t>(header[1]) << 16) |
                                      (static_cast<uint32_t>(header[2]) << 8) |
                                      header[3];
        if (block_length > static_cast<uint32_t>(size) - reader.file_pos) break;

        if (block_type == 4) { // VORBIS_COMMENT
            const uint32_t block_end = reader.file_pos + block_length;
            uint32_t vendor_len = 0;
            if (block_end - reader.file_pos < 4 || !reader.read_u32_le(vendor_len) ||
                vendor_len > block_end - reader.file_pos) break;
            if (!reader.skip(vendor_len)) break;
            uint32_t num_comments = 0;
            if (block_end - reader.file_pos < 4 || !reader.read_u32_le(num_comments)) break;
            if (num_comments > 256) num_comments = 256;

            for (uint32_t i = 0; i < num_comments && block_end - reader.file_pos >= 4; ++i) {
                if (i && !(i & 7u)) lyra_denver_audio_poll();
                uint32_t comment_len = 0;
                if (!reader.read_u32_le(comment_len) || comment_len > block_end - reader.file_pos) break;
                char comment_buf[128];
                const size_t to_read = (comment_len < sizeof(comment_buf) - 1) ? comment_len : sizeof(comment_buf) - 1;
                if (!reader.read(comment_buf, to_read)) break;
                comment_buf[to_read] = '\0';
                if (comment_len > to_read) {
                    if (!reader.skip(comment_len - to_read)) break;
                }
                char *eq = std::strchr(comment_buf, '=');
                if (eq) {
                    *eq = '\0';
                    const char *val = eq + 1;
                    const size_t val_len = std::strlen(val);
                    const auto set = [&](auto &field) {
                        text(field, sizeof(field), reinterpret_cast<const uint8_t *>(val), val_len, 3);
                    };
                    if (key_equals(comment_buf, "TITLE")) {
                        set(track.title);
                    } else if (key_equals(comment_buf, "ARTIST")) {
                        set(track.artist);
                    } else if (key_equals(comment_buf, "ALBUM")) {
                        set(track.album);
                    } else if (key_equals(comment_buf, "GENRE")) {
                        set(track.genre);
                    } else if (key_equals(comment_buf, "DATE") || key_equals(comment_buf, "YEAR")) {
                        set(track.year);
                    } else if (key_equals(comment_buf, "REPLAYGAIN_TRACK_GAIN")) {
                        track.replay_gain_tenths_db = track_gain(val);
                    }
                }
            }
            break;
        } else {
            if (!reader.skip(block_length)) break;
        }
    }
    denver_sd_close(file);
}

int16_t denver_read_flac_gain(const char *path)
{
    lyra::media::Track track{};
    denver_read_flac_tags(path, track);
    return track.replay_gain_tenths_db;
}
