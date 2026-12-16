#include "lyra_media.h"
#include "denver_sd.h"
#include "denver_snapshot.h"
#include "lyra_denver_catalog.h"

#include <string.h>

extern "C" {
volatile struct {
    uint32_t tracks, selected, position_ms;
} denver_queue_snapshot_report;
}

namespace lyra::media {
namespace {
constexpr char files[][13] = {"LYRAQUE0.DAT", "LYRAQUE1.DAT", "LYRAQUE2.DAT"};
constexpr char magic[8] = {'L', 'Y', 'R', 'A', 'Q', 'U', 'E', '1'};
using Header = denver::SnapshotHeader;
bool validate(const Header &header)
{
    return header.tracks <= kMaxTracks &&
           (header.tracks ? header.current < header.tracks : !header.current && !header.payload);
}

denver::Snapshot store(files, magic, kMaxTracks * kMaxPath, validate);

void report(const Header &header)
{
    denver_queue_snapshot_report.tracks = header.tracks;
    denver_queue_snapshot_report.selected = header.current;
    denver_queue_snapshot_report.position_ms = header.position_ms;
}

esp_err_t save(const size_t *indices, size_t count, size_t current, uint32_t position)
{
    if (!denver_state_enabled())
        return ESP_OK;
    Header header{};
    store.initialize(header);
    header.tracks = static_cast<uint16_t>(count);
    header.current = static_cast<uint16_t>(current);
    header.position_ms = position;
    for (size_t i = 0; i < count; ++i) {
        const char *path = denver_track_path(indices[i]);
        if (!path || strncmp(path, "/sdcard/", 8) || strlen(path) >= kMaxPath)
            return ESP_ERR_INVALID_ARG;
        header.payload += 1 + static_cast<uint32_t>(strlen(path));
    }
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(Header, checksum));
    for (size_t i = 0; i < count; ++i) {
        const char *path = denver_track_path(indices[i]);
        if (!path)
            return ESP_ERR_INVALID_ARG;
        const uint8_t len = static_cast<uint8_t>(strlen(path));
        crc = denver_state_crc32(crc, &len, 1);
        crc = denver_state_crc32(crc, path, len);
    }
    header.checksum = ~crc;
    unsigned target;
    int file;
    const esp_err_t opened = store.begin_write(header, target, file);
    if (opened != ESP_OK)
        return opened;
    bool written = true;
    for (size_t i = 0; written && i < count; ++i) {
        const char *path = denver_track_path(indices[i]);
        const uint8_t len = path ? static_cast<uint8_t>(strlen(path)) : 0;
        written = path != nullptr &&
                  denver::write_exact(file, &len, 1) &&
                  denver::write_exact(file, path, len);
    }
    const esp_err_t result = store.finish_write(header, target, file, written);
    if (result == ESP_OK)
        report(header);
    return result;
}
} // namespace

bool queue_snapshot_exists()
{
    if (!store.find())
        return false;
    report(store.header());
    return store.header().tracks;
}

esp_err_t save_queue_snapshot(const size_t *indices, size_t count, size_t current, uint32_t position_ms)
{
    if (!indices || !count || count > kMaxTracks || current >= count)
        return ESP_ERR_INVALID_ARG;
    return save(indices, count, current, position_ms);
}

esp_err_t clear_queue_snapshot()
{
    return queue_snapshot_exists() ? save(nullptr, 0, 0, 0) : ESP_OK;
}

size_t load_queue_snapshot(size_t *indices, size_t capacity, size_t *current, uint32_t *position_ms)
{
    if (current) *current = 0;
    if (position_ms) *position_ms = 0;
    if (!indices || !capacity || !queue_snapshot_exists())
        return 0;
    const int file = store.open_read();
    if (file < 0)
        return 0;
    const Header &header = store.header();
    bool valid = true;
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(Header, checksum));
    uint32_t remaining = header.payload;
    size_t written = 0, selected = 0;
    bool retained = false;
    for (unsigned i = 0; valid && i < header.tracks; ++i) {
        uint8_t length;
        char path[kMaxPath];
        valid = remaining > 1 && denver::read_exact(file, &length, 1) && length > 8 &&
                length < remaining && denver::read_exact(file, path, length);
        if (!valid)
            break;
        crc = denver_state_crc32(crc, &length, 1);
        crc = denver_state_crc32(crc, path, length);
        remaining -= 1 + length;
        path[length] = '\0';
        if (i == header.current)
            selected = written;
        size_t index;
        if (!memchr(path, 0, length) && resolve_audio_path(path, &index) && written < capacity) {
            indices[written++] = index;
            if (i == header.current)
                retained = true;
        }
    }
    const int closed = denver_sd_close(file);
    if (!valid || remaining || ~crc != header.checksum || closed || !written)
        return 0;
    if (current) *current = selected < written ? selected : written - 1;
    if (position_ms && retained) *position_ms = header.position_ms;
    return written;
}
} // namespace lyra::media
