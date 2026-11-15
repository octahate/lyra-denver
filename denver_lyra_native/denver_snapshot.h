#pragma once

#include "denver_state.h"

namespace denver {
struct SnapshotHeader {
    char signature[8];
    uint32_t sequence, payload, position_ms;
    uint16_t tracks, current;
    uint32_t checksum;
};
static_assert(sizeof(SnapshotHeader) == 28 && offsetof(SnapshotHeader, checksum) == 24);

bool read_exact(int file, void *buffer, uint32_t size);
bool write_exact(int file, const void *buffer, uint32_t size);

class Snapshot {
public:
    using Validate = bool (*)(const SnapshotHeader &);
    constexpr Snapshot(const char (&paths)[3][13], const char (&magic)[8],
                       uint32_t maximum_payload, Validate validate = nullptr)
        : paths_(paths), magic_(magic), maximum_payload_(maximum_payload), validate_(validate) {}
    bool find();
    const SnapshotHeader &header() const { return header_; }
    void initialize(SnapshotHeader &header);
    int open_read() const;
    esp_err_t begin_write(const SnapshotHeader &header, unsigned &target, int &file);
    esp_err_t finish_write(const SnapshotHeader &header, unsigned target, int file, bool written);

private:
    enum class Slot { Missing, Owned, Other };
    bool read_header(int file, SnapshotHeader &header, Slot &state) const;
    bool inspect(unsigned slot, SnapshotHeader &header, Slot &state) const;

    const char (&paths_)[3][13];
    const char (&magic_)[8];
    uint32_t maximum_payload_;
    Validate validate_;
    SnapshotHeader header_{};
    int active_ = -1;
    bool inspected_ = false;
};
} // namespace denver
