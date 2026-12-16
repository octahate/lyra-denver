#include "lyra_media.h"
#include "lyra_audio.h"
#include "lyra_denver_catalog.h"
#include "lyra_denver_audio.h"
#include "lyra_denver_tags.h"
#include "media/lyra_playlist_reader.h"
#include "denver_board.h"
#include "denver_sd.h"
#include "denver_snapshot.h"
#include "denver_wav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
volatile int32_t denver_app_scan_report[5];
}

namespace lyra::media {
namespace {
constexpr unsigned depth_limit = 16;
constexpr unsigned steps_per_poll = 6;
constexpr size_t kBankTracks = 2;
constexpr size_t kTrackBankSlots = 1;
constexpr size_t kGroupBankSize = 8;
constexpr size_t kFolderLimit = 48;
constexpr size_t kPlaylistFileLimit = 16;
constexpr size_t kMaxDirectTracks = 128;
constexpr size_t kMaxPlaylistTracks = 256;
constexpr size_t direct_name_budget = 2048;
constexpr unsigned group_kinds = 4;
constexpr unsigned group_limit = 255;
constexpr size_t kTotalGroupPool = 255;
constexpr char mount[] = "/sdcard";
constexpr char db_files[2][13] = {"LYRADB0.DAT", "LYRADB1.DAT"};
constexpr char db_magic[8] = {'L', 'Y', 'R', 'A', 'D', 'B', '0', '1'};
constexpr uint32_t db_version = 3;

struct DiskTrack {
    char path[192];
    char title[84];
    char stem[64];
    char artist[56];
    char album[56];
    char genre[32];
    char year[8];
    uint32_t bytes;
    uint32_t artwork_key;
    uint16_t groups[group_kinds];
    int8_t replay_gain_tenths_db;
    uint8_t reserved[3];
};
static_assert(sizeof(DiskTrack) == 512);

struct DiskGroup {
    char name[36];
    uint16_t artist;
    uint16_t representative;
    uint16_t track_count;
    uint16_t reserved;
    uint32_t artwork_key;
};
static_assert(sizeof(DiskGroup) == 48);

struct DiskPath {
    char path[64];
    char display[32];
};
static_assert(sizeof(DiskPath) == 96);

struct DbHeader {
    char magic[8];
    uint32_t version;
    uint32_t generation;
    uint32_t track_count;
    uint16_t group_counts[group_kinds];
    uint16_t folder_count;
    uint16_t playlist_file_count;
    uint8_t capacity_reached;
    uint8_t reserved0[3];
    uint32_t tracks_offset;
    uint32_t sorted_offset;
    uint32_t groups_offset;
    uint32_t group_order_offset;
    uint32_t folders_offset;
    uint32_t playlist_files_offset;
    uint32_t checksum;
    uint32_t sd_fp_magic;
    uint32_t sd_fp_xor;
    uint32_t sd_fp_sum;
    uint32_t sd_fp_count;
    uint8_t pad[512 - 80];
};
static_assert(sizeof(DbHeader) == 512);
static_assert(offsetof(DbHeader, checksum) == 60);
constexpr uint32_t kSdFpMagic = 0x53444650u; /* "SDFP" */

struct TrackMeta {
    uint8_t groups[group_kinds];
    uint16_t path_hash;
    uint8_t favorite;
    int8_t replay_gain_tenths_db;
};
static_assert(sizeof(TrackMeta) == 8);

struct TrackBankSlot {
    uint32_t bank_id;
    uint32_t lru;
    bool valid;
    DiskTrack items[kBankTracks];
};

struct GroupBankCache {
    uint32_t bank_id;
    bool valid;
    DiskGroup items[kGroupBankSize];
};

struct SortKey {
    char prefix[6];
    uint16_t index;
};
static_assert(sizeof(SortKey) == 8);

struct ActiveCatalog {
    bool valid;
    unsigned slot;
    DbHeader hdr;
    size_t count;
    void *blob;
    TrackMeta *meta;
    uint16_t *sorted;
    uint16_t *group_order;
    uint16_t *album_artist;
    TrackBankSlot *track_banks;
    GroupBankCache *group_bank;
    uint32_t lru_clock;
};

// Single contiguous arena for scanning (~35 KiB, 1 stock OS heap descriptor total, 0 reallocs).
struct ScanArena {
    DiskTrack write_buf[kBankTracks];
    DiskTrack scratch_rec;
    Track scratch_tags;
    SortKey keys[kMaxTracks];
    DiskGroup groups[kTotalGroupPool];
    uint8_t group_kind[kTotalGroupPool];
    uint16_t group_local_id[kTotalGroupPool];
    DiskPath folders[kFolderLimit];
    DiskPath playlist_files[kPlaylistFileLimit];
};

struct ScanBuilder {
    bool open;
    unsigned slot;
    int file;
    size_t count;
    size_t write_buf_used;
    size_t total_groups;
    size_t group_counts[group_kinds];
    size_t folder_count;
    size_t playlist_file_count;
    ScanArena *arena;
};

struct Directory {
    denver_directory stock;
    size_t path_length;
};

ActiveCatalog active{};
ScanBuilder scan{};
Directory directories[depth_limit]{};
char path[kMaxPath]{};
unsigned depth;
Status state{};
struct SessionPlaylist {
    char name[kMaxName];
    uint16_t indices[kMaxPlaylistTracks];
    size_t count;
};
SessionPlaylist *playlists[4]{};
size_t playlist_used;
SearchStatus search_state{};
SearchCategory search_category;
uint16_t *search_indices;
size_t search_indices_cap;
struct DirectTracks {
    uint32_t sizes[kMaxDirectTracks];
    uint16_t paths[kMaxDirectTracks];
    char names[direct_name_budget];
};
DirectTracks *direct_tracks;
size_t direct_count, direct_bytes;
bool catalog_dirty;
bool library_restored;
bool sd_changed_on_boot;

constexpr char catalog_files[][13] = {"LYRAPLS0.DAT", "LYRAPLS1.DAT", "LYRAPLS2.DAT"};
constexpr char catalog_magic[8] = {'L', 'Y', 'R', 'A', 'P', 'L', 'S', '1'};
constexpr uint32_t max_catalog_payload =
    kMaxTracks * (kMaxPath + 8) + 4 * (kMaxName + 4 + kMaxPlaylistTracks * kMaxPath);

struct SavedTrackState {
    uint8_t path_length;
    uint8_t favorite;
    uint16_t recent_rank;
    uint32_t plays;
};
static_assert(sizeof(SavedTrackState) == 8);

struct SavedPlaylistHeader {
    uint8_t name_length;
    uint8_t reserved;
    uint16_t count;
};
static_assert(sizeof(SavedPlaylistHeader) == 4);

bool validate_catalog(const denver::SnapshotHeader &header)
{
    return header.tracks <= kMaxTracks && header.current <= 4 && !header.position_ms &&
           ((header.tracks || header.current) ? header.payload > 0 : header.payload == 0);
}

denver::Snapshot catalog_store(catalog_files, catalog_magic, max_catalog_payload, validate_catalog);

char fold(char character)
{
    return character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character;
}

uint16_t path_hash16(const char *text)
{
    uint32_t h = 2166136261u;
    if (text) {
        for (; *text; ++text)
            h = (h ^ static_cast<uint8_t>(fold(*text))) * 16777619u;
    }
    return static_cast<uint16_t>((h ^ (h >> 16)) & 0xFFFFu);
}

void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (!dst_size) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    while (i + 1 < dst_size && src[i]) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

uint32_t db_header_crc(const DbHeader &hdr)
{
    return ~denver_state_crc32(UINT32_MAX, &hdr, offsetof(DbHeader, checksum));
}

size_t total_group_count(const uint16_t counts[group_kinds])
{
    return static_cast<size_t>(counts[0]) + counts[1] + counts[2] + counts[3];
}

size_t group_base_offset(const uint16_t counts[group_kinds], unsigned kind)
{
    size_t base = 0;
    for (unsigned k = 0; k < kind; ++k) base += counts[k];
    return base;
}

const DiskTrack *load_track_record(ActiveCatalog &cat, size_t index)
{
    if (!cat.valid || !cat.track_banks || index >= cat.count)
        return nullptr;
    const uint32_t bank_id = static_cast<uint32_t>(index / kBankTracks);
    for (size_t s = 0; s < kTrackBankSlots; ++s) {
        if (cat.track_banks[s].valid && cat.track_banks[s].bank_id == bank_id) {
            cat.track_banks[s].lru = ++cat.lru_clock;
            return &cat.track_banks[s].items[index % kBankTracks];
        }
    }
    size_t victim = 0;
    for (size_t s = 1; s < kTrackBankSlots; ++s) {
        if (!cat.track_banks[s].valid ||
            (cat.track_banks[victim].valid && cat.track_banks[s].lru < cat.track_banks[victim].lru)) {
            victim = s;
        }
    }
    TrackBankSlot &slot = cat.track_banks[victim];
    slot.valid = false;
    const int file = denver_sd_open_metadata(db_files[cat.slot]);
    if (file < 0 || file > 3)
        return nullptr;
    const uint32_t first = bank_id * kBankTracks;
    const uint32_t count = (cat.count - first < kBankTracks)
        ? static_cast<uint32_t>(cat.count - first)
        : static_cast<uint32_t>(kBankTracks);
    const uint32_t offset = cat.hdr.tracks_offset + first * sizeof(DiskTrack);
    const bool ok = denver_sd_seek(file, static_cast<int32_t>(offset)) == static_cast<int32_t>(offset) &&
                    denver::read_exact(file, slot.items, count * sizeof(DiskTrack));
    denver_sd_close(file);
    if (!ok)
        return nullptr;
    slot.bank_id = bank_id;
    slot.lru = ++cat.lru_clock;
    slot.valid = true;
    return &slot.items[index % kBankTracks];
}

const DiskGroup *load_group_record(ActiveCatalog &cat, unsigned kind, size_t index)
{
    if (!cat.valid || !cat.group_bank || kind >= group_kinds || index >= cat.hdr.group_counts[kind])
        return nullptr;
    const size_t flat = group_base_offset(cat.hdr.group_counts, kind) + index;
    const uint32_t bank_id = static_cast<uint32_t>(flat / kGroupBankSize);
    if (cat.group_bank->valid && cat.group_bank->bank_id == bank_id)
        return &cat.group_bank->items[flat % kGroupBankSize];
    cat.group_bank->valid = false;
    const int file = denver_sd_open_metadata(db_files[cat.slot]);
    if (file < 0 || file > 3)
        return nullptr;
    const size_t total = total_group_count(cat.hdr.group_counts);
    const uint32_t first = bank_id * kGroupBankSize;
    const uint32_t count = (total - first < kGroupBankSize)
        ? static_cast<uint32_t>(total - first)
        : static_cast<uint32_t>(kGroupBankSize);
    const uint32_t offset = cat.hdr.groups_offset + first * sizeof(DiskGroup);
    const bool ok = denver_sd_seek(file, static_cast<int32_t>(offset)) == static_cast<int32_t>(offset) &&
                    denver::read_exact(file, cat.group_bank->items, count * sizeof(DiskGroup));
    denver_sd_close(file);
    if (!ok)
        return nullptr;
    cat.group_bank->bank_id = bank_id;
    cat.group_bank->valid = true;
    return &cat.group_bank->items[flat % kGroupBankSize];
}

int compare_text(const char *left, const char *right)
{
    while (*left && fold(*left) == fold(*right)) {
        ++left;
        ++right;
    }
    return static_cast<unsigned char>(fold(*left)) - static_cast<unsigned char>(fold(*right));
}

static bool contains_folded(const char *text, const char *query)
{
    if (!text || !query) return false;
    if (!*query) return true;
    for (; *text; ++text) {
        const char *left = text;
        const char *right = query;
        while (*right && *left && fold(*left) == fold(*right)) {
            ++left;
            ++right;
        }
        if (!*right)
            return true;
    }
    return false;
}

bool find_catalog_path(ActiveCatalog &catalog, const char *name, size_t *track_index)
{
    if (!name || !track_index || !catalog.valid || !catalog.meta)
        return false;
    const uint16_t h = path_hash16(name);
    for (size_t i = 0; i < catalog.count; ++i) {
        if (catalog.meta[i].path_hash != h)
            continue;
        const DiskTrack *rec = load_track_record(catalog, i);
        if (rec && compare_text(name, rec->path) == 0) {
            *track_index = i;
            return true;
        }
    }
    return false;
}

void reset_search()
{
    const uint32_t generation = search_state.generation + 1;
    search_state = {};
    search_state.generation = generation;
}

void clear_session_playlists()
{
    while (playlist_used)
        free(playlists[--playlist_used]);
    reset_search();
}

void discard_active(ActiveCatalog &cat)
{
    free(cat.blob);
    cat = {};
}

void discard_scan()
{
    if (scan.open && scan.file >= 0)
        denver_sd_close(scan.file);
    free(scan.arena);
    scan = {};
    scan.file = -1;
}

bool open_db_write(unsigned slot, int &file)
{
    file = denver_sd_open_state(db_files[slot], 0);
    if (file < 0 || file > 3)
        file = denver_sd_open_state(db_files[slot], 1);
    return file >= 0 && file <= 3;
}

static size_t align8(size_t n) { return (n + 7u) & ~size_t(7); }

bool load_active_from_slot(unsigned slot, const DbHeader &hdr, ActiveCatalog &out)
{
    ActiveCatalog cat{};
    cat.slot = slot;
    cat.hdr = hdr;
    cat.count = hdr.track_count;
    const size_t tg = total_group_count(hdr.group_counts);
    const size_t albums = hdr.group_counts[static_cast<unsigned>(GroupKind::Album)];

    // Pack every ActiveCatalog buffer into ONE contiguous OS heap allocation
    // so Denver's 32-descriptor stock heap pool is never exhausted.
    const size_t sz_meta = cat.count ? align8(cat.count * sizeof(TrackMeta)) : 0;
    const size_t sz_sorted = cat.count ? align8(cat.count * sizeof(uint16_t)) : 0;
    const size_t sz_tbanks = cat.count ? align8(kTrackBankSlots * sizeof(TrackBankSlot)) : 0;
    const size_t sz_gorder = tg ? align8(tg * sizeof(uint16_t)) : 0;
    const size_t sz_gbank = tg ? align8(sizeof(GroupBankCache)) : 0;
    const size_t sz_aart = albums ? align8(albums * sizeof(uint16_t)) : 0;
    const size_t total_blob = sz_meta + sz_sorted + sz_tbanks + sz_gorder + sz_gbank + sz_aart;
    if (total_blob) {
        cat.blob = calloc(1, total_blob);
        if (!cat.blob)
            return false;
        uint8_t *p = static_cast<uint8_t *>(cat.blob);
        if (sz_meta) { cat.meta = reinterpret_cast<TrackMeta *>(p); p += sz_meta; }
        if (sz_sorted) { cat.sorted = reinterpret_cast<uint16_t *>(p); p += sz_sorted; }
        if (sz_tbanks) { cat.track_banks = reinterpret_cast<TrackBankSlot *>(p); p += sz_tbanks; }
        if (sz_gorder) { cat.group_order = reinterpret_cast<uint16_t *>(p); p += sz_gorder; }
        if (sz_gbank) { cat.group_bank = reinterpret_cast<GroupBankCache *>(p); p += sz_gbank; }
        if (sz_aart) { cat.album_artist = reinterpret_cast<uint16_t *>(p); p += sz_aart; }
    }

    const int file = denver_sd_open_metadata(db_files[slot]);
    if (file < 0 || file > 3) {
        discard_active(cat);
        return false;
    }

    bool ok = true;
    // Stream tracks bank by bank to populate compact TrackMeta in RAM.
    if (cat.count) {
        ok = denver_sd_seek(file, static_cast<int32_t>(hdr.tracks_offset)) == static_cast<int32_t>(hdr.tracks_offset);
        for (size_t base = 0; ok && base < cat.count; base += kBankTracks) {
            const size_t n = (cat.count - base < kBankTracks) ? (cat.count - base) : kBankTracks;
            ok = denver::read_exact(file, cat.track_banks[0].items, n * sizeof(DiskTrack));
            if (!ok) break;
            for (size_t i = 0; i < n; ++i) {
                const DiskTrack &rec = cat.track_banks[0].items[i];
                TrackMeta &m = cat.meta[base + i];
                m.path_hash = path_hash16(rec.path);
                m.replay_gain_tenths_db = rec.replay_gain_tenths_db;
                for (unsigned k = 0; k < group_kinds; ++k)
                    m.groups[k] = static_cast<uint8_t>(
                        rec.groups[k] <= hdr.group_counts[k] && rec.groups[k] <= group_limit ?
                        rec.groups[k] : 0);
            }
        }
        cat.track_banks[0].valid = false;
        if (ok) {
            ok = denver_sd_seek(file, static_cast<int32_t>(hdr.sorted_offset)) == static_cast<int32_t>(hdr.sorted_offset) &&
                 denver::read_exact(file, cat.sorted, cat.count * sizeof(uint16_t));
            for (size_t i = 0; ok && i < cat.count; ++i)
                if (cat.sorted[i] >= cat.count) ok = false;
        }
    }
    if (ok && tg) {
        ok = denver_sd_seek(file, static_cast<int32_t>(hdr.group_order_offset)) == static_cast<int32_t>(hdr.group_order_offset) &&
             denver::read_exact(file, cat.group_order, tg * sizeof(uint16_t));
        for (unsigned k = 0; ok && k < group_kinds; ++k) {
            const size_t base = group_base_offset(hdr.group_counts, k);
            for (size_t i = 0; i < hdr.group_counts[k]; ++i)
                if (cat.group_order[base + i] >= hdr.group_counts[k]) ok = false;
        }
    }
    if (ok && albums) {
        const size_t album_base = group_base_offset(hdr.group_counts, static_cast<unsigned>(GroupKind::Album));
        const uint32_t album_off = hdr.groups_offset + static_cast<uint32_t>(album_base * sizeof(DiskGroup));
        ok = denver_sd_seek(file, static_cast<int32_t>(album_off)) == static_cast<int32_t>(album_off);
        for (size_t base = 0; ok && base < albums; base += kGroupBankSize) {
            const size_t n = (albums - base < kGroupBankSize) ? (albums - base) : kGroupBankSize;
            ok = denver::read_exact(file, cat.group_bank->items, n * sizeof(DiskGroup));
            if (!ok) break;
            for (size_t i = 0; i < n; ++i)
                cat.album_artist[base + i] = cat.group_bank->items[i].artist;
        }
        cat.group_bank->valid = false;
    }
    denver_sd_close(file);
    if (!ok) {
        discard_active(cat);
        return false;
    }
    cat.valid = true;
    out = cat;
    return true;
}

void transfer_session_state(ActiveCatalog &old_cat, ActiveCatalog &new_cat)
{
    if (!old_cat.valid || !new_cat.valid)
        return;
    for (size_t i = 0; i < old_cat.count; ++i) {
        const TrackMeta &src = old_cat.meta[i];
        if (!src.favorite)
            continue;
        const DiskTrack *rec = load_track_record(old_cat, i);
        if (!rec) continue;
        size_t new_index;
        if (find_catalog_path(new_cat, rec->path, &new_index)) {
            TrackMeta &dst = new_cat.meta[new_index];
            dst.favorite = src.favorite;
        }
    }
    for (size_t list_index = 0; list_index < playlist_used; ++list_index) {
        SessionPlaylist &list = *playlists[list_index];
        size_t mapped = 0;
        for (size_t i = 0; i < list.count; ++i) {
            const size_t old_track = list.indices[i];
            if (old_track >= old_cat.count)
                continue;
            const DiskTrack *rec = load_track_record(old_cat, old_track);
            size_t new_track;
            if (rec && find_catalog_path(new_cat, rec->path, &new_track))
                list.indices[mapped++] = static_cast<uint16_t>(new_track);
        }
        list.count = mapped;
    }
    reset_search();
}

void load_catalog_state()
{
    if (!active.valid || !catalog_store.find())
        return;
    const int file = catalog_store.open_read();
    if (file < 0)
        return;
    const denver::SnapshotHeader &header = catalog_store.header();
    uint32_t remaining = header.payload;
    bool valid = true;
    for (unsigned i = 0; valid && i < header.tracks; ++i) {
        SavedTrackState record{};
        char track_path[kMaxPath];
        valid = remaining > sizeof(record) &&
                denver::read_exact(file, &record, sizeof(record)) &&
                record.path_length > 8 && record.path_length < kMaxPath &&
                remaining - sizeof(record) >= record.path_length &&
                denver::read_exact(file, track_path, record.path_length);
        if (!valid)
            break;
        remaining -= sizeof(record) + record.path_length;
        track_path[record.path_length] = '\0';
        size_t index;
        if (!memchr(track_path, 0, record.path_length) &&
            find_catalog_path(active, track_path, &index)) {
            TrackMeta &entry = active.meta[index];
            entry.favorite = record.favorite != 0 ? 1 : 0;
        }
    }
    for (unsigned i = 0; valid && i < header.current; ++i) {
        SavedPlaylistHeader list_header{};
        char list_name[kMaxName];
        valid = remaining >= sizeof(list_header) &&
                denver::read_exact(file, &list_header, sizeof(list_header)) &&
                list_header.name_length > 0 && list_header.name_length < kMaxName &&
                list_header.count <= kMaxPlaylistTracks &&
                remaining - sizeof(list_header) >= list_header.name_length &&
                denver::read_exact(file, list_name, list_header.name_length);
        if (!valid)
            break;
        remaining -= sizeof(list_header) + list_header.name_length;
        list_name[list_header.name_length] = '\0';
        SessionPlaylist *created = nullptr;
        if (!memchr(list_name, 0, list_header.name_length) &&
            playlist_used < sizeof(playlists) / sizeof(playlists[0]) &&
            compare_text(list_name, "Favorites") != 0) {
            created = static_cast<SessionPlaylist *>(malloc(sizeof(SessionPlaylist)));
            if (created) {
                strcpy(created->name, list_name);
                created->count = 0;
                playlists[playlist_used++] = created;
            }
        }
        for (unsigned track_item = 0; valid && track_item < list_header.count; ++track_item) {
            uint8_t path_length = 0;
            char track_path[kMaxPath];
            valid = remaining > 1 && denver::read_exact(file, &path_length, 1) &&
                    path_length > 8 && path_length < kMaxPath &&
                    remaining - 1 >= path_length &&
                    denver::read_exact(file, track_path, path_length);
            if (!valid)
                break;
            remaining -= 1 + path_length;
            track_path[path_length] = '\0';
            size_t index;
            if (created && created->count < kMaxPlaylistTracks &&
                !memchr(track_path, 0, path_length) &&
                find_catalog_path(active, track_path, &index)) {
                created->indices[created->count++] = static_cast<uint16_t>(index);
            }
        }
    }
    denver_sd_close(file);
}

bool probe_db_slot(unsigned slot, DbHeader &out)
{
    const int file = denver_sd_open_metadata(db_files[slot]);
    if (file < 0 || file > 3)
        return false;
    const int size = denver_sd_size(file);
    DbHeader hdr{};
    const bool ok = size >= static_cast<int>(sizeof(DbHeader)) &&
                    denver::read_exact(file, &hdr, sizeof(hdr));
    denver_sd_close(file);
    if (!ok || memcmp(hdr.magic, db_magic, sizeof(db_magic)) != 0 ||
        hdr.version != db_version || hdr.track_count > kMaxTracks ||
        hdr.folder_count > kFolderLimit || hdr.playlist_file_count > kPlaylistFileLimit ||
        hdr.checksum != db_header_crc(hdr))
        return false;
    for (unsigned k = 0; k < group_kinds; ++k)
        if (hdr.group_counts[k] > group_limit) return false;
    const uint32_t expected_end = hdr.playlist_files_offset +
        static_cast<uint32_t>(hdr.playlist_file_count) * sizeof(DiskPath);
    if (static_cast<uint32_t>(size) < expected_end)
        return false;
    out = hdr;
    return true;
}

bool mp3_name(const char *name);
bool playlist_name(const char *name);

uint32_t fp_mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x85ebca6bu;
    x ^= x >> 13;
    x *= 0xc2b2ae35u;
    x ^= x >> 16;
    return x;
}

bool compute_sd_fingerprint(uint32_t &out_xor, uint32_t &out_sum, uint32_t &out_count)
{
    out_xor = 0;
    out_sum = 0;
    out_count = 0;
    if (denver_directory_open(&directories[0].stock, "/") != 0)
        return false;
    memcpy(path, mount, sizeof(mount));
    directories[0].path_length = sizeof(mount) - 1;
    unsigned fp_depth = 1;
    uint32_t x_acc = 0x9e3779b9u;
    uint32_t s_acc = 0x85ebca6bu;
    uint32_t count = 0;
    denver_dir_entry file;

    while (fp_depth) {
        Directory &directory = directories[fp_depth - 1];
        const size_t base = directory.path_length;
        const int result = denver_directory_next(&directory.stock, &file);
        if (result < 0) {
            while (fp_depth) denver_directory_close(&directories[--fp_depth].stock);
            return false;
        }
        if (!result) {
            denver_directory_close(&directory.stock);
            --fp_depth;
            continue;
        }
        if (file.name[0] == '.' || file.short_name[0] == '.' || !file.short_name[0] ||
            (file.attributes & 0x0Eu) ||
            !memcmp(file.name, "._", 2) || !memcmp(file.short_name, "._", 2))
            continue;
        const size_t length = strlen(file.short_name);
        if (base + 1 + length >= sizeof(path) ||
            strpbrk(file.short_name, "/\\:") != nullptr)
            continue;
        path[base] = '/';
        memcpy(path + base + 1, file.short_name, length + 1);
        const bool is_dir = (file.attributes & DENVER_SD_DIRECTORY) != 0;
        if (is_dir) {
            if (fp_depth == 1 && !compare_text(file.short_name, "LYRA"))
                continue;
            uint32_t h = 2166136261u;
            for (const char *p = path; *p; ++p)
                h = (h ^ static_cast<uint8_t>(fold(*p))) * 16777619u;
            h = fp_mix32(h ^ 0xD1D1D1D1u);
            x_acc ^= h;
            s_acc += h;
            ++count;
            if (fp_depth < depth_limit &&
                denver_directory_open(&directories[fp_depth].stock, path + sizeof(mount)) == 0) {
                directories[fp_depth].path_length = base + 1 + length;
                ++fp_depth;
            }
            continue;
        }
        if (((mp3_name(file.short_name) || denver_pcm_format(file.short_name)) && file.size >= 4096) ||
            playlist_name(file.name) || playlist_name(file.short_name)) {
            uint32_t h = 2166136261u;
            for (const char *p = path; *p; ++p)
                h = (h ^ static_cast<uint8_t>(fold(*p))) * 16777619u;
            h = (h ^ file.size) * 16777619u;
            h = (h ^ ((static_cast<uint32_t>(file.date) << 16) | file.time)) * 16777619u;
            h = fp_mix32(h);
            x_acc ^= h;
            s_acc += h;
            ++count;
        }
    }
    out_xor = x_acc;
    out_sum = s_acc;
    out_count = count;
    return true;
}

bool restore_library()
{
    int best_slot = -1;
    DbHeader best_hdr{};
    for (unsigned s = 0; s < 2; ++s) {
        DbHeader candidate{};
        if (probe_db_slot(s, candidate) &&
            (best_slot < 0 || candidate.generation > best_hdr.generation)) {
            best_slot = static_cast<int>(s);
            best_hdr = candidate;
        }
    }
    if (best_slot < 0)
        return false;
    ActiveCatalog loaded{};
    if (!load_active_from_slot(static_cast<unsigned>(best_slot), best_hdr, loaded))
        return false;
    active = loaded;
    state.mounted = true;
    state.capacity_reached = best_hdr.capacity_reached != 0;
    state.scan_found = state.track_count = active.count;
    ++state.catalog_generation;
    ++state.sorting_generation;
    library_restored = true;
    load_catalog_state();

    // Fast metadata-only directory walk to detect any files/folders added,
    // removed, renamed, or modified while powered off or over USB.
    uint32_t cur_xor = 0, cur_sum = 0, cur_count = 0;
    if (compute_sd_fingerprint(cur_xor, cur_sum, cur_count)) {
        if (best_hdr.sd_fp_magic != kSdFpMagic ||
            best_hdr.sd_fp_xor != cur_xor ||
            best_hdr.sd_fp_sum != cur_sum ||
            best_hdr.sd_fp_count != cur_count) {
            sd_changed_on_boot = true;
        }
    }
    return true;
}

bool flush_scan_tracks()
{
    if (!scan.write_buf_used)
        return true;
    const size_t bytes = scan.write_buf_used * sizeof(DiskTrack);
    const bool ok = denver::write_exact(scan.file, scan.arena->write_buf, bytes);
    scan.write_buf_used = 0;
    return ok;
}

int compare_sort_keys(const void *left, const void *right)
{
    const auto &a = *static_cast<const SortKey *>(left);
    const auto &b = *static_cast<const SortKey *>(right);
    const int cmp = memcmp(a.prefix, b.prefix, sizeof(a.prefix));
    if (cmp) return cmp;
    return a.index < b.index ? -1 : (a.index > b.index ? 1 : 0);
}

static const DiskGroup *g_sort_groups;
static const uint16_t *g_sort_pool_idx;
int compare_group_pool_index(const void *left, const void *right)
{
    const uint16_t a = *static_cast<const uint16_t *>(left);
    const uint16_t b = *static_cast<const uint16_t *>(right);
    return compare_text(g_sort_groups[g_sort_pool_idx[a]].name,
                        g_sort_groups[g_sort_pool_idx[b]].name);
}

bool finalize_scan_db(DbHeader &out_hdr)
{
    if (!scan.arena || !flush_scan_tracks())
        return false;

    ScanArena &arena = *scan.arena;
    DbHeader hdr{};
    memcpy(hdr.magic, db_magic, sizeof(db_magic));
    hdr.version = db_version;
    hdr.generation = active.valid ? active.hdr.generation + 1 : 1;
    hdr.track_count = static_cast<uint32_t>(scan.count);
    for (unsigned k = 0; k < group_kinds; ++k)
        hdr.group_counts[k] = static_cast<uint16_t>(scan.group_counts[k]);
    hdr.folder_count = static_cast<uint16_t>(scan.folder_count);
    hdr.playlist_file_count = static_cast<uint16_t>(scan.playlist_file_count);
    hdr.capacity_reached = state.capacity_reached ? 1 : 0;
    hdr.tracks_offset = sizeof(DbHeader);

    // Reuse arena.write_buf (4 KiB = 2048 uint16_t) for chunked index writes (0 extra mallocs!).
    uint16_t *scratch16 = reinterpret_cast<uint16_t *>(arena.write_buf);
    constexpr size_t scratch16_cap = sizeof(arena.write_buf) / (sizeof(uint16_t));

    uint32_t cursor = hdr.tracks_offset + static_cast<uint32_t>(scan.count * sizeof(DiskTrack));
    hdr.sorted_offset = cursor;
    if (scan.count) {
        qsort(arena.keys, scan.count, sizeof(SortKey), compare_sort_keys);
        for (size_t base = 0; base < scan.count; base += scratch16_cap) {
            const size_t n = (scan.count - base < scratch16_cap) ? (scan.count - base) : scratch16_cap;
            for (size_t i = 0; i < n; ++i)
                scratch16[i] = arena.keys[base + i].index;
            if (!denver::write_exact(scan.file, scratch16, n * sizeof(uint16_t)))
                return false;
        }
        cursor += static_cast<uint32_t>(scan.count * sizeof(uint16_t));
    }

    // Write DiskGroups grouped sequentially by kind (Artist, Album, Genre, Year).
    hdr.groups_offset = cursor;
    for (unsigned k = 0; k < group_kinds; ++k) {
        for (size_t p = 0; p < scan.total_groups; ++p) {
            if (arena.group_kind[p] != k) continue;
            if (!denver::write_exact(scan.file, &arena.groups[p], sizeof(DiskGroup)))
                return false;
            cursor += sizeof(DiskGroup);
        }
    }

    // Write sorted group_order per kind using scratch16 (first half = pool_idx, second half = order).
    hdr.group_order_offset = cursor;
    uint16_t *pool_idx = scratch16;
    uint16_t *order = scratch16 + kTotalGroupPool;
    for (unsigned k = 0; k < group_kinds; ++k) {
        size_t n = 0;
        for (size_t p = 0; p < scan.total_groups; ++p) {
            if (arena.group_kind[p] == k) {
                pool_idx[n] = static_cast<uint16_t>(p);
                order[n] = static_cast<uint16_t>(n);
                ++n;
            }
        }
        if (!n) continue;
        g_sort_groups = arena.groups;
        g_sort_pool_idx = pool_idx;
        qsort(order, n, sizeof(uint16_t), compare_group_pool_index);
        if (!denver::write_exact(scan.file, order, n * sizeof(uint16_t)))
            return false;
        cursor += static_cast<uint32_t>(n * sizeof(uint16_t));
    }

    hdr.folders_offset = cursor;
    if (scan.folder_count) {
        const size_t bytes = scan.folder_count * sizeof(DiskPath);
        if (!denver::write_exact(scan.file, arena.folders, bytes))
            return false;
        cursor += static_cast<uint32_t>(bytes);
    }

    hdr.playlist_files_offset = cursor;
    if (scan.playlist_file_count) {
        const size_t bytes = scan.playlist_file_count * sizeof(DiskPath);
        if (!denver::write_exact(scan.file, arena.playlist_files, bytes))
            return false;
        cursor += static_cast<uint32_t>(bytes);
    }

    // Close the sequential write stream first, then reopen at offset 0 (no write-seek)
    // to stamp the finalized DbHeader.
    if (denver_sd_close(scan.file) != 0) {
        scan.file = -1;
        scan.open = false;
        return false;
    }
    scan.file = -1;
    scan.open = false;

    if (compute_sd_fingerprint(hdr.sd_fp_xor, hdr.sd_fp_sum, hdr.sd_fp_count))
        hdr.sd_fp_magic = kSdFpMagic;
    hdr.checksum = db_header_crc(hdr);
    const int hdr_file = denver_sd_open_state(db_files[scan.slot], 0);
    if (hdr_file < 0 || hdr_file > 3)
        return false;
    const bool hdr_written = denver::write_exact(hdr_file, &hdr, sizeof(hdr));
    const int hdr_closed = denver_sd_close(hdr_file);
    if (!hdr_written || hdr_closed != 0)
        return false;
    out_hdr = hdr;
    return true;
}

void end_scan(esp_err_t error)
{
    while (depth)
        denver_directory_close(&directories[--depth].stock);
    state.scanning = false;
    state.scan_indexing = false;
    state.last_error = error;
    if (error != ESP_OK) {
        discard_scan();
        return;
    }
    const unsigned target_slot = scan.slot;
    DbHeader hdr{};
    if (!finalize_scan_db(hdr)) {
        discard_scan();
        state.last_error = ESP_FAIL;
        return;
    }
    discard_scan();
    ActiveCatalog loaded{};
    bool had_active = active.valid;
    if (!load_active_from_slot(target_slot, hdr, loaded)) {
        if (had_active) {
            save_catalog_state();
            discard_active(active);
            had_active = false;
            if (!load_active_from_slot(target_slot, hdr, loaded)) {
                state.track_count = 0;
                ++state.catalog_generation;
                state.last_error = ESP_ERR_NO_MEM;
                return;
            }
        } else {
            state.last_error = ESP_ERR_NO_MEM;
            return;
        }
    }
    if (had_active)
        transfer_session_state(active, loaded);
    discard_active(active);
    active = loaded;
    library_restored = false;
    if (!had_active)
        load_catalog_state();
    state.track_count = active.count;
    ++state.catalog_generation;
    ++state.sorting_generation;
}

uint16_t scan_add_group(unsigned kind, const char *name, uint16_t artist, uint16_t track_idx, uint32_t artwork_key)
{
    if (!scan.arena || !name || !*name)
        return 0;
    ScanArena &arena = *scan.arena;
    for (size_t p = 0; p < scan.total_groups; ++p) {
        if (arena.group_kind[p] == kind && arena.groups[p].artist == artist &&
            !compare_text(arena.groups[p].name, name)) {
            ++arena.groups[p].track_count;
            if (artwork_key && !arena.groups[p].artwork_key) {
                arena.groups[p].representative = track_idx;
                arena.groups[p].artwork_key = artwork_key;
            }
            return arena.group_local_id[p];
        }
    }
    if (scan.total_groups >= kTotalGroupPool || scan.group_counts[kind] >= group_limit)
        return 0;
    const size_t p = scan.total_groups++;
    const uint16_t local_id = static_cast<uint16_t>(++scan.group_counts[kind]);
    arena.group_kind[p] = static_cast<uint8_t>(kind);
    arena.group_local_id[p] = local_id;
    DiskGroup &g = arena.groups[p];
    g = {};
    copy_str(g.name, sizeof(g.name), name);
    g.artist = artist;
    g.representative = track_idx;
    g.track_count = 1;
    g.artwork_key = artwork_key;
    return local_id;
}

bool mp3_name(const char *name)
{
    const size_t length = strlen(name);
    return length > 4 && compare_text(name + length - 4, ".mp3") == 0;
}

bool playlist_name(const char *name)
{
    const char *suffix = strrchr(name, '.');
    return suffix && (!compare_text(suffix, ".m3u") || !compare_text(suffix, ".m3u8"));
}

bool image_name(const char *name)
{
    const char *suffix = strrchr(name, '.');
    return suffix && (!compare_text(suffix, ".bmp") || !compare_text(suffix, ".png") ||
                      !compare_text(suffix, ".jpg") || !compare_text(suffix, ".jpeg") ||
                      !compare_text(suffix, ".gif") || !compare_text(suffix, ".webp"));
}

bool text_name(const char *name)
{
    const char *suffix = strrchr(name, '.');
    return suffix && (!compare_text(suffix, ".txt") || !compare_text(suffix, ".md") ||
                      !compare_text(suffix, ".lrc") || !compare_text(suffix, ".log") ||
                      !compare_text(suffix, ".csv") || !compare_text(suffix, ".ini") ||
                      !compare_text(suffix, ".json") || !compare_text(suffix, ".cfg"));
}

void scan_add_browser_path(const denver_dir_entry &entry, DiskPath *list, size_t &count, size_t limit)
{
    if (count >= limit) {
        state.capacity_reached = true;
        return;
    }
    DiskPath &item = list[count++];
    item = {};
    copy_str(item.path, sizeof(item.path), path);
    char name[kMaxName];
    denver_directory_display_name(&entry, name, sizeof(name));
    if (strcmp(name, entry.short_name) != 0)
        copy_str(item.display, sizeof(item.display), name);
}

void scan_add_entry(const denver_dir_entry &file, const char *full_path)
{
    if (!scan.arena || scan.count >= kMaxTracks) {
        state.capacity_reached = true;
        return;
    }
    ScanArena &arena = *scan.arena;

    char stem[kMaxName];
    denver_directory_display_name(&file, stem, sizeof(stem));
    size_t stem_len = strlen(stem);
    if (mp3_name(stem) || denver_pcm_format(stem))
        stem_len = static_cast<size_t>(strrchr(stem, '.') - stem);
    stem[stem_len] = '\0';

    DiskTrack &rec = arena.scratch_rec;
    Track &tags = arena.scratch_tags;
    rec = {};
    tags = {};
    copy_str(rec.path, sizeof(rec.path), full_path);
    copy_str(rec.stem, sizeof(rec.stem), stem);
    copy_str(rec.title, sizeof(rec.title), stem);
    rec.bytes = file.size;

    // Read tags immediately in the single pass so DiskTrack is written once.
    const char *format = denver_pcm_format(full_path);
    if (!format || !strcmp(format, "AAC")) {
        denver_read_mp3_tags(full_path + sizeof(mount), tags);
    } else if (!strcmp(format, "FLAC")) {
        denver_read_flac_tags(full_path + sizeof(mount), tags);
    }
    if (tags.title[0]) copy_str(rec.title, sizeof(rec.title), tags.title);
    if (tags.artist[0]) copy_str(rec.artist, sizeof(rec.artist), tags.artist);
    if (tags.album[0]) copy_str(rec.album, sizeof(rec.album), tags.album);
    if (tags.genre[0]) copy_str(rec.genre, sizeof(rec.genre), tags.genre);
    if (strlen(tags.year) >= 4 && strspn(tags.year, "0123456789") >= 4) {
        tags.year[4] = '\0';
        copy_str(rec.year, sizeof(rec.year), tags.year);
    }
    rec.artwork_key = tags.artwork_key;
    rec.replay_gain_tenths_db = tags.replay_gain_tenths_db;

    const uint16_t track_idx = static_cast<uint16_t>(scan.count);
    const unsigned kArtist = static_cast<unsigned>(GroupKind::Artist);
    const unsigned kAlbum = static_cast<unsigned>(GroupKind::Album);
    const unsigned kGenre = static_cast<unsigned>(GroupKind::Genre);
    const unsigned kYear = static_cast<unsigned>(GroupKind::Year);
    rec.groups[kArtist] = scan_add_group(kArtist, rec.artist, 0, track_idx, rec.artwork_key);
    rec.groups[kAlbum] = scan_add_group(kAlbum, rec.album, rec.groups[kArtist], track_idx, rec.artwork_key);
    rec.groups[kGenre] = scan_add_group(kGenre, rec.genre, 0, track_idx, rec.artwork_key);
    rec.groups[kYear] = scan_add_group(kYear, rec.year, 0, track_idx, rec.artwork_key);

    SortKey &sk = arena.keys[scan.count];
    memset(sk.prefix, 0, sizeof(sk.prefix));
    for (size_t i = 0; i < sizeof(sk.prefix) && rec.title[i]; ++i)
        sk.prefix[i] = fold(rec.title[i]);
    sk.index = track_idx;

    arena.write_buf[scan.write_buf_used++] = rec;
    ++scan.count;
    state.scan_found = scan.count;
    if (scan.write_buf_used == kBankTracks) {
        if (!flush_scan_tracks()) {
            end_scan(ESP_FAIL);
            return;
        }
    }
}

void scan_step()
{
    Directory &directory = directories[depth - 1];
    const size_t base = directory.path_length;
    denver_dir_entry file;
    const int result = denver_directory_next(&directory.stock, &file);
    if (result < 0) {
        end_scan(ESP_FAIL);
        return;
    }
    if (!result) {
        denver_directory_close(&directory.stock);
        if (--depth == 0)
            state.scan_indexing = true;
        return;
    }
    if (file.name[0] == '.' || file.short_name[0] == '.' || !file.short_name[0] ||
        (file.attributes & 0x0Eu) ||
        !memcmp(file.name, "._", 2) || !memcmp(file.short_name, "._", 2))
        return;
    const size_t length = strlen(file.short_name);
    if (base + 1 + length >= sizeof(path) ||
        strpbrk(file.short_name, "/\\:") != nullptr)
        return;
    path[base] = '/';
    memcpy(path + base + 1, file.short_name, length + 1);
    if (file.attributes & DENVER_SD_DIRECTORY) {
        if (depth == 1 && !compare_text(file.short_name, "LYRA"))
            return;
        if (depth == depth_limit) {
            state.capacity_reached = true;
            return;
        }
        Directory &child = directories[depth];
        if (denver_directory_open(&child.stock, path + sizeof(mount)) != 0)
            return;
        child.path_length = base + 1 + length;
        scan_add_browser_path(file, scan.arena->folders, scan.folder_count, kFolderLimit);
        ++depth;
        return;
    }
    if ((mp3_name(file.short_name) || denver_pcm_format(file.short_name)) && file.size >= 4096)
        scan_add_entry(file, path);
    else if (playlist_name(file.name) || playlist_name(file.short_name))
        scan_add_browser_path(file, scan.arena->playlist_files, scan.playlist_file_count, kPlaylistFileLimit);
}
}  // namespace

esp_err_t init()
{
    state.artwork_size = kDefaultArtworkSize;
    sd_changed_on_boot = false;
    if (restore_library()) {
        if (sd_changed_on_boot)
            start_scan();
        return ESP_OK;
    }
    start_scan();
    // Always let the GUI start even if the card is missing or scan failed.
    return ESP_OK;
}

esp_err_t start_scan()
{
    if (state.scanning)
        return ESP_ERR_INVALID_STATE;
    if (denver_directory_open(&directories[0].stock, "/") != 0) {
        state.mounted = false;
        state.last_error = ESP_ERR_NOT_FOUND;
        return state.last_error;
    }
    discard_scan();
    scan.slot = (active.valid && active.slot == 0) ? 1 : 0;
    scan.arena = static_cast<ScanArena *>(calloc(1, sizeof(ScanArena)));
    bool discarded_active = false;
    if (!scan.arena && active.valid) {
        // Free the existing catalog first if the OS heap is tight during a manual rescan.
        save_catalog_state();
        discard_active(active);
        discarded_active = true;
        scan.arena = static_cast<ScanArena *>(calloc(1, sizeof(ScanArena)));
    }
    if (!scan.arena || !open_db_write(scan.slot, scan.file)) {
        const esp_err_t err = !scan.arena ? ESP_ERR_NO_MEM : ESP_FAIL;
        discard_scan();
        denver_directory_close(&directories[0].stock);
        if (discarded_active) {
            state.track_count = 0;
            ++state.catalog_generation;
        }
        state.last_error = err;
        return state.last_error;
    }
    scan.open = true;
    DbHeader blank{};
    if (!denver::write_exact(scan.file, &blank, sizeof(blank))) {
        discard_scan();
        denver_directory_close(&directories[0].stock);
        state.last_error = ESP_FAIL;
        return state.last_error;
    }
    memcpy(path, mount, sizeof(mount));
    directories[0].path_length = sizeof(mount) - 1;
    depth = 1;
    state.mounted = true;
    state.scanning = true;
    state.scan_indexing = false;
    state.scan_found = 0;
    state.capacity_reached = false;
    state.last_error = ESP_OK;
    return ESP_OK;
}

void poll_denver()
{
    if (!state.scanning)
        return;
    const uint32_t now = denver_ticks();
    static uint32_t last_step_ms;
    if (now - denver_touch_last_interaction_ms() < 600)
        return;
    if (now - last_step_ms < 40)
        return;
    last_step_ms = now;

    if (depth) {
        for (unsigned i = 0; depth && state.scanning && i < steps_per_poll; ++i)
            scan_step();
        return;
    }
    if (state.scanning)
        end_scan(ESP_OK);
}

esp_err_t shutdown(uint32_t)
{
    end_scan(ESP_ERR_INVALID_STATE);
    clear_session_playlists();
    discard_active(active);
    free(search_indices);
    search_indices = nullptr;
    search_indices_cap = 0;
    free(direct_tracks);
    direct_tracks = nullptr;
    direct_count = direct_bytes = 0;
    catalog_dirty = false;
    library_restored = false;
    state = {};
    return ESP_OK;
}

Status status() { return state; }
size_t track_count() { return active.count; }

const char *denver_track_path(size_t index)
{
    if (index < active.count) {
        const DiskTrack *rec = load_track_record(active, index);
        return rec ? rec->path : nullptr;
    }
    if (index >= kMaxTracks && index - kMaxTracks < direct_count)
        return direct_tracks->names + direct_tracks->paths[index - kMaxTracks];
    return nullptr;
}

const char *denver_track_filename_stem(size_t index)
{
    if (index >= active.count) return nullptr;
    const DiskTrack *rec = load_track_record(active, index);
    return rec && rec->stem[0] ? rec->stem : nullptr;
}

const char *denver_browser_name(const char *target_path, bool directory)
{
    static char cached_name[kMaxName];
    if (active.valid) {
        const size_t count = directory ? active.hdr.folder_count : active.hdr.playlist_file_count;
        const uint32_t offset = directory ? active.hdr.folders_offset : active.hdr.playlist_files_offset;
        if (count) {
            const int file = denver_sd_open_metadata(db_files[active.slot]);
            if (file >= 0 && file <= 3) {
                bool found = false;
                if (denver_sd_seek(file, static_cast<int32_t>(offset)) == static_cast<int32_t>(offset)) {
                    for (size_t i = 0; i < count; ++i) {
                        DiskPath item{};
                        if (!denver::read_exact(file, &item, sizeof(item))) break;
                        if (strcmp(target_path, item.path) == 0) {
                            if (item.display[0]) {
                                copy_str(cached_name, sizeof(cached_name), item.display);
                                found = true;
                            }
                            break;
                        }
                    }
                }
                denver_sd_close(file);
                if (found) return cached_name;
            }
        }
    }
    const char *basename = strrchr(target_path, '/');
    return basename ? basename + 1 : target_path;
}

bool track_at(size_t index, Track *track)
{
    if (track && index >= kMaxTracks && index - kMaxTracks < direct_count) {
        const size_t direct = index - kMaxTracks;
        *track = {};
        strcpy(track->path, direct_tracks->names + direct_tracks->paths[direct]);
        const char *filename = strrchr(track->path, '/') + 1;
        const char *suffix = strrchr(filename, '.');
        if (suffix) memcpy(track->title, filename, static_cast<size_t>(suffix - filename));
        const char *format = denver_pcm_format(filename);
        strcpy(track->format, format ? format : "MP3");
        track->size_bytes = direct_tracks->sizes[direct];
        return true;
    }
    if (!track || index >= active.count)
        return false;
    const DiskTrack *rec = load_track_record(active, index);
    if (!rec)
        return false;
    *track = {};
    copy_str(track->path, sizeof(track->path), rec->path);
    copy_str(track->title, sizeof(track->title), rec->title);
    copy_str(track->artist, sizeof(track->artist), rec->artist);
    copy_str(track->album, sizeof(track->album), rec->album);
    copy_str(track->genre, sizeof(track->genre), rec->genre);
    copy_str(track->year, sizeof(track->year), rec->year);
    const char *format = denver_pcm_format(track->path);
    strcpy(track->format, format ? format : "MP3");
    track->size_bytes = rec->bytes;
    track->replay_gain_tenths_db = rec->replay_gain_tenths_db;
    track->artwork_key = rec->artwork_key;
    const unsigned album = rec->groups[static_cast<unsigned>(GroupKind::Album)];
    if (!track->artwork_key && album) {
        const DiskGroup *g = load_group_record(active, static_cast<unsigned>(GroupKind::Album), album - 1);
        if (g) track->artwork_key = g->artwork_key;
    }
    return true;
}

size_t group_count(GroupKind kind)
{
    const unsigned key = static_cast<unsigned>(kind);
    return (active.valid && key < group_kinds) ? active.hdr.group_counts[key] : 0;
}

bool group_at(GroupKind kind, size_t index, Group *group)
{
    if (!group || index >= group_count(kind))
        return false;
    const unsigned key = static_cast<unsigned>(kind);
    const DiskGroup *entry = load_group_record(active, key, index);
    if (!entry)
        return false;
    *group = {};
    copy_str(group->name, sizeof(group->name), entry->name);
    group->representative_track = entry->representative;
    group->track_count = entry->track_count;
    return true;
}

bool sorted_group_index_at(SortSection section, size_t index, size_t *group_index)
{
    if (!group_index || !active.group_order ||
        (section != SortSection::Artists && section != SortSection::Albums))
        return false;
    const GroupKind kind = section == SortSection::Artists ? GroupKind::Artist : GroupKind::Album;
    if (index >= group_count(kind))
        return false;
    const unsigned key = static_cast<unsigned>(kind);
    *group_index = active.group_order[group_base_offset(active.hdr.group_counts, key) + index];
    return true;
}

size_t group_tracks(GroupKind kind, size_t index, size_t offset, size_t *indices, size_t capacity)
{
    if (!indices || !active.valid || index >= group_count(kind))
        return 0;
    const unsigned key = static_cast<unsigned>(kind);
    size_t written = 0;
    for (size_t i = 0; i < active.count && written < capacity; ++i) {
        const size_t track = active.sorted[i];
        if (active.meta[track].groups[key] == index + 1) {
            if (offset) --offset;
            else indices[written++] = track;
        }
    }
    return written;
}

static size_t artist_albums(size_t artist, size_t offset, size_t *result)
{
    if (!active.valid || !active.album_artist || artist >= group_count(GroupKind::Artist))
        return 0;
    const unsigned key = static_cast<unsigned>(GroupKind::Album);
    const size_t base = group_base_offset(active.hdr.group_counts, key);
    size_t count = 0;
    for (size_t i = 0; i < active.hdr.group_counts[key]; ++i) {
        const size_t album = active.group_order[base + i];
        if (active.album_artist[album] == artist + 1) {
            if (result && count == offset)
                *result = album;
            ++count;
        }
    }
    return count;
}

size_t artist_album_count(size_t artist) { return artist_albums(artist, 0, nullptr); }

bool artist_album_at(size_t artist, size_t offset, size_t *album)
{
    return album && offset < artist_albums(artist, offset, album);
}

bool sorted_track_at(size_t index, size_t *track_index)
{
    if (!track_index || !active.sorted || index >= active.count)
        return false;
    *track_index = active.sorted[index];
    return true;
}

static int open_denver_file(const char *path)
{
    if (!path || !*path) return -1;
    int slot = denver_sd_open(path);
    if ((slot < 0 || slot > 3) && path[0] != '/') {
        char slash_buf[kMaxPath];
        snprintf(slash_buf, sizeof(slash_buf), "/%s", path);
        slot = denver_sd_open(slash_buf);
    }
    if ((slot < 0 || slot > 3) && path[0] == '/') {
        slot = denver_sd_open(path + 1);
    }
    return slot;
}

static bool read_lyrics_file(const char *rel_path, char *out, size_t capacity, LyricsSource *source, LyricsSource s_type)
{
    if (!rel_path || !*rel_path || !out || capacity < 2)
        return false;
    const int slot = open_denver_file(rel_path);
    if (slot < 0 || slot > 3)
        return false;
    const uint32_t limit = capacity > 4097 ? 4096 : static_cast<uint32_t>(capacity - 1);
    size_t used = 0;
    bool failed = false;
    while (used < limit) {
        const unsigned chunk = limit - used > 512 ? 512 : limit - used;
        const int length = denver_sd_read(slot, out + used, chunk);
        if (length < 0 || static_cast<unsigned>(length) > chunk) {
            failed = true;
            break;
        }
        used += length;
        if (static_cast<unsigned>(length) < chunk) break;
        lyra_denver_audio_poll();
    }
    const bool truncated = used == limit && denver_sd_size(slot) > static_cast<int>(used);
    denver_sd_close(slot);
    if (failed || !used) return false;
    if (truncated && capacity > 128) {
        while (used && out[used - 1] != '\n' && out[used - 1] != '\r') --used;
        if (!used) return false;
    }
    out[used] = '\0';
    if (used >= 3 && !memcmp(out, "\xef\xbb\xbf", 3))
        memmove(out, out + 3, used - 2);
    if (!*out)
        return false;
    if (source) *source = s_type;
    return true;
}

static bool find_lyrics_sidecar(const char *relative, char *out, size_t capacity, LyricsSource *source)
{
    char folder[kMaxPath]{};
    const char *slash = strrchr(relative, '/');
    if (slash) memcpy(folder, relative, slash - relative);
    const char *filename = slash ? slash + 1 : relative;
    denver_directory dir{};
    denver_dir_entry entry{};
    char stem[kMaxPath]{};
    if (denver_directory_open(&dir, *folder ? folder : "/")) return false;
    unsigned scanned = 0;
    while (denver_directory_next(&dir, &entry) > 0) {
        if (!(++scanned & 3u)) lyra_denver_audio_poll();
        if (!(entry.attributes & DENVER_SD_DIRECTORY) &&
            (!compare_text(filename, entry.short_name) || !compare_text(filename, entry.name))) {
            strcpy(stem, entry.name[0] ? entry.name : entry.short_name);
            break;
        }
    }
    denver_directory_close(&dir);
    char *ext = strrchr(stem, '.');
    if (!ext || denver_directory_open(&dir, *folder ? folder : "/")) return false;
    *ext = 0;
    const size_t stem_length = ext - stem;
    char text_alias[13]{};
    char lrc_alias[13]{};
    while (denver_directory_next(&dir, &entry) > 0) {
        if (!(++scanned & 3u)) lyra_denver_audio_poll();
        if (entry.attributes & DENVER_SD_DIRECTORY || entry.name[0] == '.') continue;
        ext = strrchr(entry.name, '.');
        if (!ext || static_cast<size_t>(ext - entry.name) != stem_length) continue;
        const bool timed = !compare_text(ext, ".lrc");
        if (!timed && compare_text(ext, ".txt")) continue;
        *ext = 0;
        if (compare_text(stem, entry.name)) continue;
        strcpy(timed ? lrc_alias : text_alias, entry.short_name);
        if (timed) break;
    }
    denver_directory_close(&dir);
    char path[kMaxPath];
    const char *aliases[] = {lrc_alias, text_alias};
    for (const char *alias : aliases) {
        if (!*alias || strlen(folder) + (*folder ? 1u : 0u) + strlen(alias) >= sizeof(path)) continue;
        snprintf(path, sizeof(path), "%s%s%s", folder, *folder ? "/" : "", alias);
        if (read_lyrics_file(path, out, capacity, source,
                             alias == lrc_alias ? LyricsSource::Lrc : LyricsSource::Text)) return true;
    }
    return false;
}

static bool load_lyrics_uncached(const Track &track, char *out, size_t capacity, LyricsSource *source)
{
    if (source) *source = LyricsSource::None;
    if (!out || capacity < 2)
        return false;
    out[0] = '\0';
    if (strncmp(track.path, "/sdcard/", 8))
        return false;

    char path[kMaxPath];
    strcpy(path, track.path + 8);
    char *stem = strrchr(path, '/');
    stem = stem ? stem + 1 : path;
    char *dot = strrchr(stem, '.');
    if (!dot) return false;
    const size_t remaining = sizeof(path) - (dot - path);
    const bool has_fat_alias = strchr(stem, '~') != nullptr;
    // FatFs assigns the numeric suffix independently for each extension.
    if (has_fat_alias && find_lyrics_sidecar(track.path + sizeof(mount), out, capacity, source))
        return true;
    if (!has_fat_alias && remaining >= 5) {
        strcpy(dot, ".lrc");
        if (read_lyrics_file(path, out, capacity, source, LyricsSource::Lrc)) return true;
        lyra_denver_audio_poll();
        strcpy(dot, ".txt");
        if (read_lyrics_file(path, out, capacity, source, LyricsSource::Text)) return true;
    }
    const char *title = track.title;
    if (*title && !strchr(title, '/') && !strchr(title, '\\') &&
        static_cast<size_t>(stem - path) + strlen(title) + 5 <= sizeof(path)) {
        strcpy(stem, title);
        dot = stem + strlen(stem);
        strcpy(dot, ".lrc");
        lyra_denver_audio_poll();
        if (read_lyrics_file(path, out, capacity, source, LyricsSource::Lrc)) return true;
        strcpy(dot, ".txt");
        lyra_denver_audio_poll();
        if (read_lyrics_file(path, out, capacity, source, LyricsSource::Text)) return true;
    }

    if (!has_fat_alias && find_lyrics_sidecar(track.path + sizeof(mount), out, capacity, source))
        return true;

    // Embedded ID3 lyrics fallback
    if (mp3_name(track.path) && denver_read_mp3_lyrics(track.path + sizeof(mount), out, capacity)) {
        if (source) *source = LyricsSource::Embedded;
        return true;
    }

    out[0] = '\0';
    return false;
}

bool load_lyrics(const Track &track, char *out, size_t capacity, LyricsSource *source)
{
    return load_lyrics_uncached(track, out, capacity, source);
}

uint32_t track_play_count(size_t)
{
    return 0;
}

esp_err_t record_track_play(size_t index)
{
    return (active.meta && index < active.count) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

size_t smart_playlist_track_count(SmartPlaylistKind)
{
    return 0;
}

size_t smart_playlist_tracks(SmartPlaylistKind, size_t, size_t *, size_t)
{
    return 0;
}

size_t smart_playlist_count() { return 0; }

bool smart_playlist_at(size_t, SmartPlaylist *)
{
    return false;
}

namespace {
bool indexed_path(const char *name, size_t *track_index)
{
    return find_catalog_path(active, name, track_index);
}

bool short_fat_path(const char *name, char *absolute, uint32_t *bytes)
{
    strcpy(absolute, mount);
    size_t used = sizeof(mount) - 1;
    for (const char *part = name + sizeof(mount); *part;) {
        const char *slash = strchr(part, '/');
        const size_t length = slash ? static_cast<size_t>(slash - part) : strlen(part);
        char component[kMaxPath];
        memcpy(component, part, length);
        component[length] = '\0';
        if (!length || !strcmp(component, ".") || !strcmp(component, ".."))
            return false;
        denver_directory directory;
        if (denver_directory_open(&directory, used == sizeof(mount) - 1 ? "/" : absolute + sizeof(mount)))
            return false;
        denver_dir_entry entry;
        unsigned inspected = 0;
        int result;
        do {
            if (inspected++ % 16 == 0)
                lyra_denver_audio_poll();
            result = denver_directory_next(&directory, &entry);
        } while (result > 0 && ((entry.attributes & 8u) ||
                 (compare_text(component, entry.short_name) && compare_text(component, entry.name))));
        denver_directory_close(&directory);
        if (result <= 0 || !entry.short_name[0] || strpbrk(entry.short_name, "/\\:") ||
            bool(entry.attributes & DENVER_SD_DIRECTORY) != bool(slash))
            return false;
        const size_t alias = strlen(entry.short_name);
        if (used + alias + 2 > kMaxPath)
            return false;
        absolute[used++] = '/';
        memcpy(absolute + used, entry.short_name, alias + 1);
        used += alias;
        if (!slash) {
            *bytes = entry.size;
            return true;
        }
        part = slash + 1;
    }
    return false;
}

const char *child_path(const char *folder, const char *filename)
{
    if (!folder || !*folder)
        return nullptr;
    while (*folder && *filename && fold(*folder) == fold(*filename)) {
        ++folder;
        ++filename;
    }
    return !*folder && *filename == '/' ? filename + 1 : nullptr;
}
}

bool resolve_audio_path(const char *name, size_t *track_index)
{
    if (!name || !track_index || strncmp(name, "/sdcard/", 8) || strlen(name) >= kMaxPath ||
        (!mp3_name(name) && !denver_pcm_format(name)))
        return false;
    if (indexed_path(name, track_index))
        return true;
    char alias[kMaxPath];
    uint32_t size;
    if (!short_fat_path(name, alias, &size))
        return false;
    if (indexed_path(alias, track_index))
        return true;
    if (!mp3_name(alias) && !denver_pcm_format(alias))
        return false;
    for (size_t i = 0; i < direct_count; ++i) {
        if (!compare_text(alias, direct_tracks->names + direct_tracks->paths[i])) {
            *track_index = kMaxTracks + i;
            return true;
        }
    }
    const size_t path_bytes = strlen(alias) + 1;
    if (direct_count == kMaxDirectTracks || path_bytes > direct_name_budget - direct_bytes)
        return false;
    if (!direct_tracks)
        direct_tracks = static_cast<DirectTracks *>(malloc(sizeof(DirectTracks)));
    if (!direct_tracks)
        return false;
    direct_tracks->paths[direct_count] = static_cast<uint16_t>(direct_bytes);
    direct_tracks->sizes[direct_count] = size;
    memcpy(direct_tracks->names + direct_bytes, alias, path_bytes);
    direct_bytes += path_bytes;
    *track_index = kMaxTracks + direct_count++;
    return true;
}

esp_err_t load_playlist_file(const char *name, size_t *indices, size_t capacity, size_t *count)
{
    if (!count)
        return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (!name || !indices || !capacity || strncmp(name, "/sdcard/", 8) || strlen(name) >= kMaxPath)
        return ESP_ERR_INVALID_ARG;
    const int file = denver_sd_open(name + sizeof(mount));
    if (file < 0 || file > 3)
        return ESP_ERR_NOT_FOUND;
    const esp_err_t result = playlist_reader::read_entries(name, indices, capacity, count,
        [file](char *chunk, size_t size) {
            lyra_denver_audio_poll();
            return denver_sd_read(file, chunk, static_cast<uint32_t>(size));
        }, resolve_audio_path);
    denver_sd_close(file);
    return result;
}

size_t child_folders(const char *folder, size_t offset, char names[][kMaxName],
                     size_t capacity, size_t *total)
{
    if (total) *total = 0;
    if (!active.valid || !folder || strncmp(folder, mount, sizeof(mount) - 1) ||
        (folder[sizeof(mount) - 1] != '/' && folder[sizeof(mount) - 1] != '\0'))
        return 0;
    size_t found = 0;
    size_t written = 0;
    if (active.hdr.folder_count) {
        const int file = denver_sd_open_metadata(db_files[active.slot]);
        if (file >= 0 && file <= 3) {
            if (denver_sd_seek(file, static_cast<int32_t>(active.hdr.folders_offset)) ==
                static_cast<int32_t>(active.hdr.folders_offset)) {
                for (size_t i = 0; i < active.hdr.folder_count; ++i) {
                    if (i % 16 == 0) lyra_denver_audio_poll();
                    DiskPath item{};
                    if (!denver::read_exact(file, &item, sizeof(item))) break;
                    const char *child = child_path(folder, item.path);
                    if (child && !strchr(child, '/') && found++ >= offset && names && written < capacity)
                        copy_str(names[written++], kMaxName, child);
                }
            }
            denver_sd_close(file);
        }
    }
    if (total) *total = found;
    return written;
}

size_t folder_tracks(const char *folder, size_t offset, size_t *indices,
                     size_t capacity, size_t *total)
{
    size_t found = 0;
    size_t written = 0;
    if (active.valid && active.count && active.track_banks) {
        const int file = denver_sd_open_metadata(db_files[active.slot]);
        if (file >= 0 && file <= 3) {
            if (denver_sd_seek(file, static_cast<int32_t>(active.hdr.tracks_offset)) ==
                static_cast<int32_t>(active.hdr.tracks_offset)) {
                active.track_banks[0].valid = false;
                for (size_t base = 0; base < active.count; base += kBankTracks) {
                    lyra_denver_audio_poll();
                    const size_t n = (active.count - base < kBankTracks) ? (active.count - base) : kBankTracks;
                    if (!denver::read_exact(file, active.track_banks[0].items, n * sizeof(DiskTrack)))
                        break;
                    for (size_t i = 0; i < n; ++i) {
                        const char *child = child_path(folder, active.track_banks[0].items[i].path);
                        if (child && !strchr(child, '/') && found++ >= offset && indices && written < capacity)
                            indices[written++] = base + i;
                    }
                }
            }
            denver_sd_close(file);
        }
    }
    if (total) *total = found;
    return written;
}

size_t folder_files(const char *folder, size_t offset, FolderFile *files,
                    size_t capacity, size_t *total)
{
    size_t found = 0;
    size_t written = 0;
    if (active.valid && active.count && active.track_banks) {
        const int file = denver_sd_open_metadata(db_files[active.slot]);
        if (file >= 0 && file <= 3) {
            if (denver_sd_seek(file, static_cast<int32_t>(active.hdr.tracks_offset)) ==
                static_cast<int32_t>(active.hdr.tracks_offset)) {
                active.track_banks[0].valid = false;
                for (size_t base = 0; base < active.count; base += kBankTracks) {
                    lyra_denver_audio_poll();
                    const size_t n = (active.count - base < kBankTracks) ? (active.count - base) : kBankTracks;
                    if (!denver::read_exact(file, active.track_banks[0].items, n * sizeof(DiskTrack)))
                        break;
                    for (size_t i = 0; i < n; ++i) {
                        const char *filename = active.track_banks[0].items[i].path;
                        const char *child = child_path(folder, filename);
                        if (child && !strchr(child, '/') && found++ >= offset && files && written < capacity) {
                            copy_str(files[written].path, sizeof(files[written].path), filename);
                            files[written++].kind = FileKind::Audio;
                        }
                    }
                }
            }
            if (active.hdr.playlist_file_count &&
                denver_sd_seek(file, static_cast<int32_t>(active.hdr.playlist_files_offset)) ==
                    static_cast<int32_t>(active.hdr.playlist_files_offset)) {
                for (size_t i = 0; i < active.hdr.playlist_file_count; ++i) {
                    if (i % 16 == 0) lyra_denver_audio_poll();
                    DiskPath item{};
                    if (!denver::read_exact(file, &item, sizeof(item))) break;
                    const char *child = child_path(folder, item.path);
                    if (child && !strchr(child, '/') && found++ >= offset && files && written < capacity) {
                        copy_str(files[written].path, sizeof(files[written].path), item.path);
                        files[written++].kind = FileKind::Playlist;
                    }
                }
            }
            denver_sd_close(file);
        }
    }
    if (total) *total = found;
    return written;
}

bool folder_tree_tracks(const char *folder, size_t *indices, size_t capacity, size_t *count)
{
    if (!folder || !indices || !count)
        return false;
    *count = 0;
    if (!active.valid || !active.count || !active.track_banks)
        return true;
    const int file = denver_sd_open_metadata(db_files[active.slot]);
    if (file < 0 || file > 3)
        return true;
    bool overflow = false;
    if (denver_sd_seek(file, static_cast<int32_t>(active.hdr.tracks_offset)) ==
        static_cast<int32_t>(active.hdr.tracks_offset)) {
        active.track_banks[0].valid = false;
        for (size_t base = 0; !overflow && base < active.count; base += kBankTracks) {
            lyra_denver_audio_poll();
            const size_t n = (active.count - base < kBankTracks) ? (active.count - base) : kBankTracks;
            if (!denver::read_exact(file, active.track_banks[0].items, n * sizeof(DiskTrack)))
                break;
            for (size_t i = 0; i < n; ++i) {
                if (!child_path(folder, active.track_banks[0].items[i].path))
                    continue;
                if (*count == capacity) {
                    overflow = true;
                    break;
                }
                indices[(*count)++] = base + i;
            }
        }
    }
    denver_sd_close(file);
    return !overflow;
}

static esp_err_t app_file_scan_error;

esp_err_t denver_app_file_scan_error()
{
    return app_file_scan_error;
}

bool folder_tree_files(const char *root, FileKind kind, FolderFile **files,
                       size_t *count, void (*progress)(void *context, size_t found),
                       void *context, bool)
{
    app_file_scan_error = ESP_ERR_INVALID_ARG;
    if (!files || !count)
        return false;
    *files = nullptr;
    *count = 0;
    if (!root || strncmp(root, mount, sizeof(mount) - 1) != 0)
        return false;
    constexpr size_t kMaxAppFiles = 128;
    constexpr unsigned kMaxScanDepth = 6;
    Directory dirs[kMaxScanDepth]{};
    char current_path[kMaxPath]{};
    const char *sub = root + sizeof(mount) - 1;
    size_t root_len = strlen(root);
    if ((*sub && *sub != '/') || root_len >= sizeof(current_path))
        return false;
    while (root_len >= sizeof(mount) && root[root_len - 1] == '/')
        --root_len;
    ++denver_app_scan_report[0];
    denver_app_scan_report[2] = 0;
    denver_app_scan_report[3] = 0;
    denver_app_scan_report[4] = 0;
    memcpy(current_path, root, root_len);
    current_path[root_len] = '\0';
    const char *open_sub = root_len > sizeof(mount) - 1 ? current_path + sizeof(mount) : "/";
    const int root_result = denver_directory_open(&dirs[0].stock, open_sub);
    denver_app_scan_report[1] = root_result;
    if (root_result != 0) {
        // FatFs FR_NOT_READY and FR_NOT_ENABLED.
        app_file_scan_error = (root_result == -3 || root_result == -12)
            ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        return false;
    }
    app_file_scan_error = ESP_OK;
    FolderFile *out = nullptr;
    size_t capacity = 0;
    dirs[0].path_length = root_len;
    unsigned scan_depth = 1;
    size_t matched = 0;
    unsigned steps = 0;
    while (scan_depth > 0) {
        if ((++steps & 7u) == 0)
            lyra_denver_audio_poll();
        Directory &dir = dirs[scan_depth - 1];
        const size_t base = dir.path_length;
        denver_dir_entry entry;
        const int res = denver_directory_next(&dir.stock, &entry);
        if (res < 0) {
            denver_app_scan_report[2] = res;
            app_file_scan_error = ESP_FAIL;
            break;
        }
        if (res == 0) {
            denver_directory_close(&dir.stock);
            --scan_depth;
            continue;
        }
        if (entry.name[0] == '.' || entry.short_name[0] == '.' || !entry.short_name[0] ||
            (entry.attributes & 0x0Eu) ||
            !memcmp(entry.name, "._", 2) || !memcmp(entry.short_name, "._", 2))
            continue;
        const size_t len = strlen(entry.short_name);
        if (base + 1 + len >= sizeof(current_path) ||
            strpbrk(entry.short_name, "/\\:") != nullptr)
            continue;
        current_path[base] = '/';
        memcpy(current_path + base + 1, entry.short_name, len + 1);
        if (entry.attributes & DENVER_SD_DIRECTORY) {
            if (scan_depth == 1 && !compare_text(entry.short_name, "LYRA"))
                continue;
            if (scan_depth < kMaxScanDepth) {
                Directory &child = dirs[scan_depth];
                if (denver_directory_open(&child.stock, current_path + sizeof(mount)) == 0) {
                    child.path_length = base + 1 + len;
                    ++scan_depth;
                }
            }
            continue;
        }
        const bool is_match = (kind == FileKind::Image)
            ? (image_name(entry.name) || image_name(entry.short_name))
            : (text_name(entry.name) || text_name(entry.short_name));
        if (is_match) {
            if (matched == capacity) {
                size_t next_capacity = capacity ? capacity * 2 : 1;
                if (next_capacity > kMaxAppFiles) next_capacity = kMaxAppFiles;
                auto *expanded = static_cast<FolderFile *>(realloc(out, next_capacity * sizeof(FolderFile)));
                if (!expanded) {
                    denver_app_scan_report[3] = 1;
                    if (!matched) app_file_scan_error = ESP_ERR_NO_MEM;
                    break;
                }
                out = expanded;
                capacity = next_capacity;
            }
            strcpy(out[matched].path, current_path);
            out[matched].kind = kind;
            ++matched;
            if (progress)
                progress(context, matched);
            if (matched == kMaxAppFiles)
                break;
        }
    }
    while (scan_depth > 0)
        denver_directory_close(&dirs[--scan_depth].stock);
    denver_app_scan_report[4] = matched;
    if (app_file_scan_error == ESP_OK) {
        *files = out;
        *count = matched;
    } else {
        free(out);
    }
    return app_file_scan_error == ESP_OK;
}

void free_folder_tree_files(FolderFile *files)
{
    free(files);
}

bool is_favorite(size_t index)
{
    return active.meta && index < active.count && active.meta[index].favorite != 0;
}

namespace {
void save_catalog_state_if_idle()
{
    const auto st = lyra::audio::status();
    if (!st.playing || st.paused)
        save_catalog_state();
}
}

esp_err_t set_favorite(size_t index, bool favorite)
{
    if (!active.meta || index >= active.count)
        return ESP_ERR_NOT_FOUND;
    const uint8_t val = favorite ? 1 : 0;
    if (active.meta[index].favorite != val) {
        active.meta[index].favorite = val;
        catalog_dirty = true;
        save_catalog_state_if_idle();
    }
    return ESP_OK;
}

size_t playlist_count() { return playlist_used + 1; }

size_t playlist_tracks(size_t playlist, size_t offset, size_t *indices, size_t capacity)
{
    if (playlist >= playlist_count() || !indices)
        return 0;
    if (playlist) {
        const auto &list = *playlists[playlist - 1];
        size_t written = 0;
        while (offset < list.count && written < capacity)
            indices[written++] = list.indices[offset++];
        return written;
    }
    size_t count = 0;
    for (size_t i = 0; i < active.count && count < capacity; ++i) {
        if (is_favorite(i)) {
            if (offset) --offset;
            else indices[count++] = i;
        }
    }
    return count;
}

bool playlist_at(size_t index, Playlist *playlist)
{
    if (index >= playlist_count() || !playlist)
        return false;
    *playlist = {};
    if (index) {
        const auto &list = *playlists[index - 1];
        strcpy(playlist->name, list.name);
        playlist->track_count = list.count;
        return true;
    }
    strcpy(playlist->name, "Favorites");
    for (size_t i = 0; i < active.count; ++i)
        playlist->track_count += is_favorite(i);
    return true;
}

esp_err_t add_to_playlist(size_t playlist, size_t index)
{
    if (!playlist)
        return set_favorite(index, true);
    if (playlist >= playlist_count() || index >= active.count)
        return ESP_ERR_NOT_FOUND;
    auto &list = *playlists[playlist - 1];
    for (size_t i = 0; i < list.count; ++i) {
        if (list.indices[i] == index)
            return ESP_OK;
    }
    if (list.count == kMaxPlaylistTracks)
        return ESP_ERR_INVALID_SIZE;
    list.indices[list.count++] = static_cast<uint16_t>(index);
    catalog_dirty = true;
    save_catalog_state_if_idle();
    return ESP_OK;
}

esp_err_t remove_from_playlist(size_t playlist, size_t index)
{
    if (!playlist)
        return set_favorite(index, false);
    if (playlist >= playlist_count())
        return ESP_ERR_NOT_FOUND;
    auto &list = *playlists[playlist - 1];
    for (size_t i = 0; i < list.count; ++i) {
        if (list.indices[i] == index) {
            --list.count;
            memmove(list.indices + i, list.indices + i + 1,
                    (list.count - i) * sizeof(list.indices[0]));
            catalog_dirty = true;
            save_catalog_state_if_idle();
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t delete_playlist(size_t playlist)
{
    if (playlist >= playlist_count())
        return ESP_ERR_NOT_FOUND;
    if (playlist) {
        const size_t index = playlist - 1;
        free(playlists[index]);
        --playlist_used;
        memmove(playlists + index, playlists + index + 1,
                (playlist_used - index) * sizeof(playlists[0]));
        catalog_dirty = true;
        save_catalog_state_if_idle();
        return ESP_OK;
    }
    if (active.meta) {
        for (size_t i = 0; i < active.count; ++i) {
            if (active.meta[i].favorite) {
                active.meta[i].favorite = 0;
                catalog_dirty = true;
            }
        }
    }
    save_catalog_state_if_idle();
    return ESP_OK;
}

esp_err_t create_playlist(const char *name, size_t *created_index)
{
    if (!name || !*name || strlen(name) >= kMaxName || name[strspn(name, " \t")] == '\0')
        return ESP_ERR_INVALID_ARG;
    if (playlist_used == sizeof(playlists) / sizeof(playlists[0]))
        return ESP_ERR_NO_MEM;
    if (!compare_text(name, "Favorites"))
        return ESP_ERR_INVALID_STATE;
    for (size_t i = 0; i < playlist_used; ++i) {
        if (!compare_text(name, playlists[i]->name))
            return ESP_ERR_INVALID_STATE;
    }
    auto *list = static_cast<SessionPlaylist *>(malloc(sizeof(SessionPlaylist)));
    if (!list)
        return ESP_ERR_NO_MEM;
    strcpy(list->name, name);
    list->count = 0;
    playlists[playlist_used++] = list;
    catalog_dirty = true;
    save_catalog_state_if_idle();
    if (created_index)
        *created_index = playlist_used;
    return ESP_OK;
}

esp_err_t clear_playlists()
{
    clear_session_playlists();
    if (active.meta) {
        for (size_t i = 0; i < active.count; ++i) {
            active.meta[i].favorite = 0;
        }
    }
    catalog_dirty = true;
    save_catalog_state_if_idle();
    return ESP_OK;
}

esp_err_t save_catalog_state()
{
    if (!denver_state_enabled() || !catalog_dirty || !active.valid)
        return ESP_OK;
    denver::SnapshotHeader header{};
    catalog_store.initialize(header);
    header.current = static_cast<uint16_t>(playlist_used);
    for (size_t i = 0; i < active.count; ++i) {
        const TrackMeta &entry = active.meta[i];
        if (!entry.favorite)
            continue;
        const char *track_path = denver_track_path(i);
        if (!track_path) return ESP_ERR_INVALID_ARG;
        const size_t length = strlen(track_path);
        if (length <= 8 || length >= kMaxPath)
            return ESP_ERR_INVALID_ARG;
        ++header.tracks;
        header.payload += static_cast<uint32_t>(sizeof(SavedTrackState) + length);
    }
    for (size_t list_index = 0; list_index < playlist_used; ++list_index) {
        const SessionPlaylist &list = *playlists[list_index];
        const size_t name_length = strlen(list.name);
        if (!name_length || name_length >= kMaxName || list.count > kMaxPlaylistTracks)
            return ESP_ERR_INVALID_ARG;
        header.payload += static_cast<uint32_t>(sizeof(SavedPlaylistHeader) + name_length);
        for (size_t i = 0; i < list.count; ++i) {
            if (list.indices[i] >= active.count)
                return ESP_ERR_INVALID_ARG;
            const char *track_path = denver_track_path(list.indices[i]);
            if (!track_path) return ESP_ERR_INVALID_ARG;
            const size_t length = strlen(track_path);
            if (length <= 8 || length >= kMaxPath)
                return ESP_ERR_INVALID_ARG;
            header.payload += static_cast<uint32_t>(1 + length);
        }
    }
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(denver::SnapshotHeader, checksum));
    for (size_t i = 0; i < active.count; ++i) {
        const TrackMeta &entry = active.meta[i];
        if (!entry.favorite)
            continue;
        const char *track_path = denver_track_path(i);
        if (!track_path) return ESP_FAIL;
        const SavedTrackState record{
            static_cast<uint8_t>(strlen(track_path)),
            static_cast<uint8_t>(entry.favorite ? 1 : 0),
            0,
            0,
        };
        crc = denver_state_crc32(crc, &record, sizeof(record));
        crc = denver_state_crc32(crc, track_path, record.path_length);
    }
    for (size_t list_index = 0; list_index < playlist_used; ++list_index) {
        const SessionPlaylist &list = *playlists[list_index];
        const SavedPlaylistHeader list_header{
            static_cast<uint8_t>(strlen(list.name)),
            0,
            static_cast<uint16_t>(list.count),
        };
        crc = denver_state_crc32(crc, &list_header, sizeof(list_header));
        crc = denver_state_crc32(crc, list.name, list_header.name_length);
        for (size_t i = 0; i < list.count; ++i) {
            const char *track_path = denver_track_path(list.indices[i]);
            if (!track_path) return ESP_FAIL;
            const uint8_t length = static_cast<uint8_t>(strlen(track_path));
            crc = denver_state_crc32(crc, &length, 1);
            crc = denver_state_crc32(crc, track_path, length);
        }
    }
    header.checksum = ~crc;
    unsigned target;
    int file;
    const esp_err_t opened = catalog_store.begin_write(header, target, file);
    if (opened != ESP_OK)
        return opened;
    bool written = true;
    for (size_t i = 0; written && i < active.count; ++i) {
        const TrackMeta &entry = active.meta[i];
        if (!entry.favorite)
            continue;
        const char *track_path = denver_track_path(i);
        if (!track_path) { written = false; break; }
        const SavedTrackState record{
            static_cast<uint8_t>(strlen(track_path)),
            static_cast<uint8_t>(entry.favorite ? 1 : 0),
            0,
            0,
        };
        written = denver::write_exact(file, &record, sizeof(record)) &&
                  denver::write_exact(file, track_path, record.path_length);
    }
    for (size_t list_index = 0; written && list_index < playlist_used; ++list_index) {
        const SessionPlaylist &list = *playlists[list_index];
        const SavedPlaylistHeader list_header{
            static_cast<uint8_t>(strlen(list.name)),
            0,
            static_cast<uint16_t>(list.count),
        };
        written = denver::write_exact(file, &list_header, sizeof(list_header)) &&
                  denver::write_exact(file, list.name, list_header.name_length);
        for (size_t i = 0; written && i < list.count; ++i) {
            const char *track_path = denver_track_path(list.indices[i]);
            if (!track_path) { written = false; break; }
            const uint8_t length = static_cast<uint8_t>(strlen(track_path));
            written = denver::write_exact(file, &length, 1) &&
                      denver::write_exact(file, track_path, length);
        }
    }
    const esp_err_t result = catalog_store.finish_write(header, target, file, written);
    if (result == ESP_OK)
        catalog_dirty = false;
    return result;
}


static size_t playlist_search_results(size_t offset, SearchResult *results, size_t capacity)
{
    if (!search_indices) return 0;
    size_t written = 0;
    for (size_t playlist = 0; playlist < playlist_count() && written < capacity; ++playlist) {
        const SessionPlaylist *list = playlist ? playlists[playlist - 1] : nullptr;
        const size_t count = list ? list->count : active.count;
        for (size_t i = 0; i < count && written < capacity; ++i) {
            const size_t index = list ? list->indices[i] : i;
            if (index >= search_indices_cap || !search_indices[index] || (!list && !is_favorite(index)))
                continue;
            if (offset) {
                --offset;
                continue;
            }
            if (results)
                results[written] = {static_cast<uint32_t>(index), 0, static_cast<uint32_t>(playlist)};
            ++written;
        }
    }
    return written;
}

esp_err_t start_search(SearchCategory category, const char *query)
{
    if (!query || !*query)
        return ESP_ERR_INVALID_ARG;
    reset_search();
    search_category = category;
    const bool playlist = category == SearchCategory::Playlists;
    const bool songs = category == SearchCategory::Songs || playlist;
    const GroupKind kind = category == SearchCategory::Artists ? GroupKind::Artist : GroupKind::Album;
    const unsigned key = static_cast<unsigned>(kind);
    const size_t total = songs ? active.count : group_count(kind);
    search_state.total = total;
    if (total > search_indices_cap) {
        auto *buf = static_cast<uint16_t *>(realloc(search_indices, total * sizeof(uint16_t)));
        if (!buf) {
            search_state.result = ESP_ERR_NO_MEM;
            search_state.ready = true;
            return ESP_ERR_NO_MEM;
        }
        search_indices = buf;
        search_indices_cap = total;
    }
    if (playlist && search_indices && total)
        memset(search_indices, 0, total * sizeof(uint16_t));

    if (songs && active.valid && active.count && active.track_banks) {
        // Stream tracks bank-by-bank (1 open, sequential 8 KiB reads) so search
        // across 4,096 tracks is fast and never starves audio.
        const int file = denver_sd_open_metadata(db_files[active.slot]);
        if (file >= 0 && file <= 3) {
            if (denver_sd_seek(file, static_cast<int32_t>(active.hdr.tracks_offset)) ==
                static_cast<int32_t>(active.hdr.tracks_offset)) {
                active.track_banks[0].valid = false;
                for (size_t base = 0; base < active.count; base += kBankTracks) {
                    lyra_denver_audio_poll();
                    const size_t n = (active.count - base < kBankTracks) ? (active.count - base) : kBankTracks;
                    if (!denver::read_exact(file, active.track_banks[0].items, n * sizeof(DiskTrack)))
                        break;
                    for (size_t i = 0; i < n; ++i) {
                        const size_t idx = base + i;
                        const bool matches = contains_folded(active.track_banks[0].items[i].title, query);
                        if (playlist)
                            search_indices[idx] = matches ? 1 : 0;
                        else if (matches)
                            search_indices[search_state.result_count++] = static_cast<uint16_t>(idx);
                    }
                }
            }
            denver_sd_close(file);
        }
    } else if (!songs && active.valid && total) {
        const size_t base = group_base_offset(active.hdr.group_counts, key);
        for (size_t i = 0; i < total; ++i) {
            if (i % 16 == 0) lyra_denver_audio_poll();
            const size_t index = active.group_order[base + i];
            const DiskGroup *g = load_group_record(active, key, index);
            if (g && contains_folded(g->name, query))
                search_indices[search_state.result_count++] = static_cast<uint16_t>(index);
        }
    }
    if (playlist)
        search_state.result_count = playlist_search_results(0, nullptr, SIZE_MAX);
    search_state.processed = search_state.total;
    search_state.ready = true;
    search_state.result = ESP_OK;
    return ESP_OK;
}

SearchStatus search_status() { return search_state; }

size_t search_results(size_t offset, SearchResult *results, size_t capacity, size_t *total)
{
    if (search_state.ready && search_category == SearchCategory::Playlists) {
        if (total)
            *total = playlist_search_results(0, nullptr, SIZE_MAX);
        return results ? playlist_search_results(offset, results, capacity) : 0;
    }
    if (total)
        *total = search_state.result_count;
    if (!results || !search_indices)
        return 0;
    size_t written = 0;
    while (offset < search_state.result_count && written < capacity) {
        const uint16_t index = search_indices[offset++];
        SearchResult &entry = results[written++];
        entry = search_category == SearchCategory::Songs ? SearchResult{index, 0, 0}
                                                         : SearchResult{0, index, 0};
    }
    return written;
}
}  // namespace lyra::media

bool lyra_denver_library_restored()
{
    return lyra::media::library_restored;
}

bool lyra_denver_library_needs_save()
{
    // Banked SD catalog (LYRADB0/1.DAT) is committed atomically at end of scan.
    return false;
}

esp_err_t lyra_denver_save_library()
{
    return ESP_OK;
}

void lyra_denver_catalog_poll()
{
    lyra::media::poll_denver();
}
