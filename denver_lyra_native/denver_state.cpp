#include "denver_state.h"
#include "denver_snapshot.h"
#include "denver_sd.h"

#include <stddef.h>
#include <string.h>

namespace {
constexpr char slots[][13] = {"LYRAOPT0.DAT", "LYRAOPT1.DAT"};
constexpr char signature[8] = {'L', 'Y', 'R', 'A', 'O', 'P', 'T', '1'};
enum : uint8_t { volume_valid = 1, equalizer_valid = 2, gui_valid = 4 };

struct Record {
    char magic[8];
    uint32_t sequence;
    uint8_t flags, volume, limit, preset;
    int16_t bands[5];
    uint16_t reserved;
    uint32_t checksum;
};
static_assert(sizeof(Record) == 32 && offsetof(Record, checksum) == 28);

enum class Slot { Missing, Owned, Other };
Record current{};
Slot slot_state[2]{};
int active = -1;
bool enabled, loaded, dirty;

uint32_t checksum(const Record &record)
{
    return ~denver_state_crc32(UINT32_MAX, &record, offsetof(Record, checksum));
}

bool read_slot(unsigned slot, Record &record)
{
    const int file = denver_sd_open_metadata(slots[slot]);
    if (file < 0 || file > 3) {
        slot_state[slot] = Slot::Missing;
        return false;
    }
    const int size = denver_sd_size(file);
    const int bytes = denver_sd_read(file, &record, sizeof(record));
    const int closed = denver_sd_close(file);
    const bool owned = bytes >= static_cast<int>(sizeof(signature)) &&
                       !memcmp(record.magic, signature, sizeof(signature));
    slot_state[slot] = owned && size >= static_cast<int>(sizeof(signature)) &&
                       size <= static_cast<int>(sizeof(record)) ? Slot::Owned : Slot::Other;
    return closed == 0 && slot_state[slot] == Slot::Owned &&
           bytes == static_cast<int>(sizeof(record)) && size == bytes &&
           record.checksum == checksum(record);
}

bool prepare()
{
    if (!enabled)
        return false;
    if (!loaded) {
        loaded = true;
        for (unsigned i = 0; i < 2; ++i) {
            Record candidate{};
            if (read_slot(i, candidate) &&
                (active < 0 || (candidate.sequence != current.sequence &&
                                candidate.sequence - current.sequence < 0x80000000u))) {
                current = candidate;
                active = static_cast<int>(i);
            }
        }
    }
    return true;
}
}

extern "C" void denver_state_enable() { enabled = true; }

bool denver_state_enabled() { return enabled; }

uint32_t denver_state_crc32(uint32_t crc, const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return crc;
}

extern "C" uint32_t denver_state_status()
{
    prepare();
    return active < 0 ? 0 : 1u | (static_cast<uint32_t>(active) << 1);
}

bool denver_state_load_volume(uint8_t &volume, uint8_t &limit)
{
    if (!prepare() || !(current.flags & volume_valid) ||
        !current.limit || current.limit > 100 || current.volume > current.limit)
        return false;
    volume = current.volume;
    limit = current.limit;
    return true;
}

void denver_state_save_volume(uint8_t volume, uint8_t limit)
{
    if (prepare() && (!(current.flags & volume_valid) ||
        current.volume != volume || current.limit != limit)) {
        current.flags |= volume_valid;
        current.volume = volume;
        current.limit = limit;
        dirty = true;
    }
}

bool denver_state_load_equalizer(uint8_t &preset, int16_t (&bands)[5], uint8_t preset_count)
{
    if (!prepare() || !(current.flags & equalizer_valid) || current.preset >= preset_count)
        return false;
    for (const int16_t gain : current.bands) {
        if (gain < -60 || gain > 60)
            return false;
    }
    preset = current.preset;
    memcpy(bands, current.bands, sizeof(bands));
    return true;
}

void denver_state_save_equalizer(uint8_t preset, const int16_t (&bands)[5])
{
    if (prepare() && (!(current.flags & equalizer_valid) ||
        current.preset != preset || memcmp(current.bands, bands, sizeof(bands)))) {
        current.flags |= equalizer_valid;
        current.preset = preset;
        memcpy(current.bands, bands, sizeof(bands));
        dirty = true;
    }
}

bool denver_state_load_gui(uint16_t &bits)
{
    if (!prepare() || !(current.flags & gui_valid))
        return false;
    bits = current.reserved;
    return true;
}

void denver_state_save_gui(uint16_t bits)
{
    if (prepare() && (!(current.flags & gui_valid) || current.reserved != bits)) {
        current.flags |= gui_valid;
        current.reserved = bits;
        dirty = true;
    }
}

esp_err_t denver_state_flush()
{
    if (!prepare() || !dirty)
        return ESP_OK;
    const unsigned target = active < 0 && slot_state[0] == Slot::Other ? 1 : active == 0 ? 1 : 0;
    // Update only the inactive record. Never replace another file that happens
    // to use the reserved name. CREATE_NEW also protects uninspected files.
    Record previous{};
    read_slot(target, previous);
    if (slot_state[target] == Slot::Other)
        return ESP_ERR_INVALID_STATE;
    Record record = current;
    memcpy(record.magic, signature, sizeof(signature));
    ++record.sequence;
    record.checksum = checksum(record);
    const int file = denver_sd_open_state(slots[target], slot_state[target] == Slot::Missing);
    if (file < 0 || file > 3)
        return ESP_FAIL;
    const int written = denver_sd_write(file, &record, sizeof(record));
    const int closed = denver_sd_close(file);
    Record verified{};
    if (written != static_cast<int>(sizeof(record)) || closed || !read_slot(target, verified) ||
        memcmp(&record, &verified, sizeof(record)))
        return ESP_FAIL;
    current = record;
    active = static_cast<int>(target);
    dirty = false;
    return ESP_OK;
}

namespace denver {
bool read_exact(int file, void *buffer, uint32_t size)
{
    return denver_sd_read(file, buffer, size) == static_cast<int>(size);
}

bool write_exact(int file, const void *buffer, uint32_t size)
{
    return denver_sd_write(file, buffer, size) == static_cast<int>(size);
}

bool Snapshot::read_header(int file, SnapshotHeader &header, Slot &state) const
{
    const int size = denver_sd_size(file);
    const int bytes = denver_sd_read(file, &header, sizeof(header));
    state = size >= static_cast<int>(sizeof(magic_)) &&
            size <= static_cast<int>(sizeof(SnapshotHeader) + maximum_payload_) &&
            bytes >= static_cast<int>(sizeof(magic_)) &&
            !memcmp(header.signature, magic_, sizeof(magic_)) ? Slot::Owned : Slot::Other;
    return state == Slot::Owned && bytes == static_cast<int>(sizeof(header)) &&
           size >= bytes && header.payload <= static_cast<uint32_t>(size - bytes) &&
           header.payload <= maximum_payload_ && (!validate_ || validate_(header));
}

bool Snapshot::inspect(unsigned slot, SnapshotHeader &header, Slot &state) const
{
    const int file = denver_sd_open_metadata(paths_[slot]);
    if (file < 0 || file > 3) {
        state = Slot::Missing;
        return false;
    }
    bool valid = read_header(file, header, state);
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(SnapshotHeader, checksum));
    uint8_t buffer[256];
    for (uint32_t remaining = header.payload; valid && remaining;) {
        const uint32_t size = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        valid = read_exact(file, buffer, size);
        if (valid)
            crc = denver_state_crc32(crc, buffer, size);
        remaining -= size;
    }
    const int closed = denver_sd_close(file);
    return valid && !closed && ~crc == header.checksum;
}

bool Snapshot::find()
{
    if (!denver_state_enabled())
        return false;
    if (!inspected_) {
        inspected_ = true;
        for (unsigned slot = 0; slot < 3; ++slot) {
            SnapshotHeader candidate{};
            Slot state;
            if (inspect(slot, candidate, state) &&
                (active_ < 0 || (candidate.sequence != header_.sequence &&
                                candidate.sequence - header_.sequence < 0x80000000u))) {
                header_ = candidate;
                active_ = static_cast<int>(slot);
            }
        }
    }
    return active_ >= 0;
}

void Snapshot::initialize(SnapshotHeader &header)
{
    find();
    memcpy(header.signature, magic_, sizeof(magic_));
    header.sequence = header_.sequence + 1;
}

int Snapshot::open_read() const
{
    if (active_ < 0)
        return -1;
    const int file = denver_sd_open_metadata(paths_[active_]);
    if (file < 0 || file > 3)
        return -1;
    SnapshotHeader header{};
    Slot state;
    if (read_header(file, header, state) && !memcmp(&header, &header_, sizeof(header)))
        return file;
    denver_sd_close(file);
    return -1;
}

esp_err_t Snapshot::begin_write(const SnapshotHeader &header, unsigned &target, int &file)
{
    target = static_cast<unsigned>(active_ + 1) % 3;
    Slot state = Slot::Other;
    // Preserve reserved-name files whose ownership could not be verified.
    for (unsigned i = 0; i < 3 && static_cast<int>(target) != active_; ++i) {
        SnapshotHeader previous{};
        inspect(target, previous, state);
        if (state != Slot::Other)
            break;
        target = (target + 1) % 3;
    }
    if (state == Slot::Other)
        return ESP_ERR_INVALID_STATE;
    file = denver_sd_open_state(paths_[target], state == Slot::Missing);
    if (file < 0 || file > 3)
        return ESP_FAIL;
    if (!write_exact(file, &header, sizeof(header))) {
        denver_sd_close(file);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t Snapshot::finish_write(const SnapshotHeader &header, unsigned target, int file, bool written)
{
    const int closed = denver_sd_close(file);
    SnapshotHeader verified{};
    Slot state;
    if (!written || closed || !inspect(target, verified, state) ||
        memcmp(&header, &verified, sizeof(header)))
        return ESP_FAIL;
    header_ = header;
    active_ = static_cast<int>(target);
    return ESP_OK;
}
} // namespace denver
