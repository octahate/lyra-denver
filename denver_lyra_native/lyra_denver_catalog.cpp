#include "lyra_media.h"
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
constexpr size_t name_budget = 12 * 1024;
constexpr size_t folder_limit = 128;
constexpr size_t playlist_file_limit = 32;
constexpr size_t direct_name_budget = 4096;
constexpr unsigned group_kinds = 4;
constexpr unsigned group_limit = 64;
constexpr char mount[] = "/sdcard";

struct Entry {
    uint32_t artwork_key;
    uint32_t bytes;
    uint32_t plays;
    uint16_t path_offset;
    uint16_t title_offset;
    bool favorite;
    int8_t replay_gain_tenths_db;
    uint16_t recent_rank;
    uint8_t groups[group_kinds];
};

struct GroupEntry {
    uint16_t name_offset;
    uint8_t artist;
    uint8_t representative;
};

struct CatalogStorage {
    Entry entries[kMaxTracks];
    uint16_t sorted[kMaxTracks];
    uint16_t folders[folder_limit];
    uint16_t playlist_files[playlist_file_limit];
    GroupEntry groups[group_kinds][group_limit];
    uint8_t group_order[group_kinds][group_limit];
    char names[name_budget];
};

struct Catalog {
    CatalogStorage *storage;
    size_t count;
    size_t name_bytes;
    size_t folder_count;
    size_t playlist_file_count;
    uint8_t group_counts[group_kinds];
};

struct Directory {
    denver_directory stock;
    size_t path_length;
};

Catalog active{};
Catalog pending{};
Directory directories[depth_limit]{};
char path[kMaxPath]{};
unsigned depth;
size_t tag_cursor;
Status state{};
struct SessionPlaylist {
    char name[kMaxName];
    uint16_t indices[kMaxTracks];
    size_t count;
};
SessionPlaylist *playlists[4]{};
size_t playlist_used;
SearchStatus search_state{};
SearchCategory search_category;
uint16_t search_indices[kMaxTracks];
struct DirectTracks {
    uint32_t sizes[kMaxTracks];
    uint16_t paths[kMaxTracks];
    char names[direct_name_budget];
};
DirectTracks *direct_tracks;
size_t direct_count, direct_bytes;
bool catalog_dirty;
bool library_dirty;
bool library_restored;
bool library_save_attempted;

struct LibraryHeader {
    uint16_t names, folders, playlists;
    uint8_t groups[group_kinds];
};
static_assert(sizeof(LibraryHeader) == 10);
constexpr char library_files[][13] = {"LYRAIDX0.DAT", "LYRAIDX1.DAT", "LYRAIDX2.DAT"};
constexpr char library_magic[8] = {'L', 'Y', 'R', 'A', 'I', 'D', 'X', '1'};
constexpr uint32_t library_payload = sizeof(LibraryHeader) + sizeof(CatalogStorage);
constexpr uint32_t library_format = 1;

bool validate_library(const denver::SnapshotHeader &header)
{
    return header.payload == library_payload && header.tracks <= kMaxTracks &&
           header.current <= 1 && header.position_ms == library_format;
}

denver::Snapshot library_store(library_files, library_magic, library_payload, validate_library);

constexpr char catalog_files[][13] = {"LYRAPLS0.DAT", "LYRAPLS1.DAT", "LYRAPLS2.DAT"};
constexpr char catalog_magic[8] = {'L', 'Y', 'R', 'A', 'P', 'L', 'S', '1'};
constexpr uint32_t max_catalog_payload =
    kMaxTracks * (kMaxPath + 8) + 4 * (kMaxName + 4 + kMaxTracks * kMaxPath);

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

bool find_catalog_path(const Catalog &catalog, const char *name, size_t *track_index)
{
    if (!name || !track_index || !catalog.storage)
        return false;
    for (size_t i = 0; i < catalog.count; ++i) {
        if (compare_text(name, catalog.storage->names + catalog.storage->entries[i].path_offset) == 0) {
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

void discard(Catalog &catalog)
{
    free(catalog.storage);
    catalog = {};
}

void transfer_session_state()
{
    if (!active.storage || !pending.storage)
        return;
    for (size_t i = 0; i < pending.count; ++i) {
        Entry &target = pending.storage->entries[i];
        size_t old_index;
        if (find_catalog_path(active, pending.storage->names + target.path_offset, &old_index)) {
            const Entry &source = active.storage->entries[old_index];
            target.favorite = source.favorite;
            target.plays = source.plays;
            target.recent_rank = source.recent_rank;
        }
    }
    for (size_t list_index = 0; list_index < playlist_used; ++list_index) {
        SessionPlaylist &list = *playlists[list_index];
        size_t mapped = 0;
        for (size_t i = 0; i < list.count; ++i) {
            const size_t old_track = list.indices[i];
            if (old_track >= active.count)
                continue;
            const char *track_path = active.storage->names + active.storage->entries[old_track].path_offset;
            size_t new_track;
            if (find_catalog_path(pending, track_path, &new_track))
                list.indices[mapped++] = static_cast<uint16_t>(new_track);
        }
        list.count = mapped;
    }
    reset_search();
}

void load_catalog_state()
{
    if (!active.storage || !catalog_store.find())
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
            Entry &entry = active.storage->entries[index];
            entry.favorite = record.favorite != 0;
            entry.recent_rank = record.recent_rank <= kMaxTracks ? record.recent_rank : 0;
            entry.plays = record.plays;
        }
    }
    for (unsigned i = 0; valid && i < header.current; ++i) {
        SavedPlaylistHeader list_header{};
        char list_name[kMaxName];
        valid = remaining >= sizeof(list_header) &&
                denver::read_exact(file, &list_header, sizeof(list_header)) &&
                list_header.name_length > 0 && list_header.name_length < kMaxName &&
                list_header.count <= kMaxTracks &&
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
            if (created && created->count < kMaxTracks &&
                !memchr(track_path, 0, path_length) &&
                find_catalog_path(active, track_path, &index)) {
                created->indices[created->count++] = static_cast<uint16_t>(index);
            }
        }
    }
    denver_sd_close(file);
}

bool restore_library()
{
    if (!library_store.find()) return false;
    const auto &header = library_store.header();
    const int file = library_store.open_read();
    if (file < 0) return false;
    LibraryHeader info{};
    Catalog loaded{};
    bool valid = denver::read_exact(file, &info, sizeof(info)) &&
                 info.names <= name_budget && info.folders <= folder_limit &&
                 info.playlists <= playlist_file_limit;
    if (valid) loaded.storage = static_cast<CatalogStorage *>(malloc(sizeof(CatalogStorage)));
    valid = loaded.storage && denver::read_exact(file, loaded.storage, sizeof(CatalogStorage));
    const int closed = denver_sd_close(file);
    if (!valid || closed) {
        discard(loaded);
        return false;
    }
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(denver::SnapshotHeader, checksum));
    crc = denver_state_crc32(crc, &info, sizeof(info));
    crc = denver_state_crc32(crc, loaded.storage, sizeof(CatalogStorage));
    if (~crc != header.checksum) {
        discard(loaded);
        return false;
    }
    loaded.count = header.tracks;
    loaded.name_bytes = info.names;
    loaded.folder_count = info.folders;
    loaded.playlist_file_count = info.playlists;
    memcpy(loaded.group_counts, info.groups, sizeof(info.groups));
    auto &data = *loaded.storage;
    const auto valid_string = [&](uint16_t offset, size_t capacity) {
        if (offset >= info.names) return false;
        const size_t available = info.names - offset;
        return memchr(data.names + offset, 0, available < capacity ? available : capacity) != nullptr;
    };
    const auto valid_path = [&](uint16_t offset) {
        return valid_string(offset, kMaxPath) && !strncmp(data.names + offset, "/sdcard/", 8);
    };
    const auto valid_browser_path = [&](uint16_t offset) {
        return valid_path(offset) &&
               valid_string(offset + strlen(data.names + offset) + 1, kMaxName);
    };
    for (size_t i = 0; valid && i < loaded.count; ++i) {
        auto &entry = data.entries[i];
        valid = valid_browser_path(entry.path_offset) && valid_string(entry.title_offset, kMaxName) &&
                data.sorted[i] < loaded.count;
        for (unsigned k = 0; k < group_kinds; ++k)
            valid = valid && entry.groups[k] <= info.groups[k];
        entry.favorite = false;
        entry.plays = 0;
        entry.recent_rank = 0;
    }
    for (unsigned k = 0; valid && k < group_kinds; ++k) {
        valid = info.groups[k] <= group_limit;
        for (unsigned i = 0; valid && i < info.groups[k]; ++i) {
            const auto &group = data.groups[k][i];
            valid = valid_string(group.name_offset, k == static_cast<unsigned>(GroupKind::Year) ? 8 : kMaxName) &&
                    group.representative < loaded.count &&
                    group.artist <= info.groups[static_cast<unsigned>(GroupKind::Artist)] &&
                    data.group_order[k][i] < info.groups[k];
        }
    }
    for (size_t i = 0; valid && i < loaded.folder_count; ++i)
        valid = valid_browser_path(data.folders[i]);
    for (size_t i = 0; valid && i < loaded.playlist_file_count; ++i)
        valid = valid_browser_path(data.playlist_files[i]);
    if (!valid) {
        discard(loaded);
        return false;
    }

    active = loaded;
    state.mounted = true;
    state.capacity_reached = header.current != 0;
    state.scan_found = state.track_count = active.count;
    ++state.catalog_generation;
    ++state.sorting_generation;
    library_restored = true;
    load_catalog_state();
    return true;
}

void end_scan(esp_err_t error)
{
    while (depth)
        denver_directory_close(&directories[--depth].stock);
    state.scanning = false;
    state.last_error = error;
    if (error != ESP_OK) {
        discard(pending);
        return;
    }
    const bool had_active = active.storage != nullptr;
    if (had_active)
        transfer_session_state();
    discard(active);
    active = pending;
    pending = {};
    library_dirty = true;
    library_save_attempted = false;
    if (!had_active)
        load_catalog_state();
    state.track_count = active.count;
    ++state.catalog_generation;
    ++state.sorting_generation;
}

bool store_tag(const char *text, uint16_t &offset)
{
    const size_t bytes = strlen(text) + 1;
    if (bytes > name_budget - pending.name_bytes)
        return false;
    offset = static_cast<uint16_t>(pending.name_bytes);
    memcpy(pending.storage->names + offset, text, bytes);
    pending.name_bytes += bytes;
    return true;
}

uint8_t add_group(unsigned kind, const char *name, uint8_t artist)
{
    if (!*name)
        return 0;
    auto *groups = pending.storage->groups[kind];
    auto &count = pending.group_counts[kind];
    for (unsigned i = 0; i < count; ++i) {
        if (groups[i].artist == artist &&
            !compare_text(pending.storage->names + groups[i].name_offset, name))
            return static_cast<uint8_t>(i + 1);
    }
    uint16_t offset;
    if (count == group_limit || !store_tag(name, offset))
        return 0;
    groups[count++] = {offset, artist, static_cast<uint8_t>(tag_cursor)};
    return count;
}

void read_track_tags()
{
    auto &entry = pending.storage->entries[tag_cursor];
    Track tags{};
    const char *full_path = pending.storage->names + entry.path_offset;
    const char *format = denver_pcm_format(full_path);
    if (!format) {
        denver_read_mp3_tags(full_path + sizeof(mount), tags);
    } else if (!strcmp(format, "FLAC")) {
        denver_read_flac_tags(full_path + sizeof(mount), tags);
    }
    entry.replay_gain_tenths_db = tags.replay_gain_tenths_db;
    entry.artwork_key = tags.artwork_key;
    const auto artist = static_cast<unsigned>(GroupKind::Artist);
    const auto album = static_cast<unsigned>(GroupKind::Album);
    entry.groups[artist] = add_group(artist, tags.artist, 0);
    entry.groups[album] = add_group(album, tags.album, entry.groups[artist]);
    if (entry.artwork_key && entry.groups[album]) {
        auto &group = pending.storage->groups[album][entry.groups[album] - 1];
        if (!pending.storage->entries[group.representative].artwork_key)
            group.representative = static_cast<uint8_t>(tag_cursor);
    }
    entry.groups[static_cast<unsigned>(GroupKind::Genre)] =
        add_group(static_cast<unsigned>(GroupKind::Genre), tags.genre, 0);
    if (strlen(tags.year) >= 4 && strspn(tags.year, "0123456789") >= 4) {
        tags.year[4] = '\0';
        entry.groups[static_cast<unsigned>(GroupKind::Year)] =
            add_group(static_cast<unsigned>(GroupKind::Year), tags.year, 0);
    }
    if (tags.title[0])
        store_tag(tags.title, entry.title_offset);
    ++tag_cursor;
}

int compare_index(const void *left, const void *right)
{
    const CatalogStorage &storage = *pending.storage;
    const Entry &a = storage.entries[*static_cast<const uint16_t *>(left)];
    const Entry &b = storage.entries[*static_cast<const uint16_t *>(right)];
    const int order = compare_text(storage.names + a.title_offset, storage.names + b.title_offset);
    return order ? order : compare_text(storage.names + a.path_offset, storage.names + b.path_offset);
}

void finish_sort()
{
    if (!pending.count)
        return;
    auto *sorted = pending.storage->sorted;
    for (size_t i = 0; i < pending.count; ++i)
        sorted[i] = static_cast<uint16_t>(i);
    qsort(sorted, pending.count, sizeof(*sorted), compare_index);
    for (unsigned kind = 0; kind < group_kinds; ++kind) {
        auto *order = pending.storage->group_order[kind];
        const auto *groups = pending.storage->groups[kind];
        const auto *names = pending.storage->names;
        for (unsigned i = 0; i < pending.group_counts[kind]; ++i) {
            unsigned at = i;
            while (at && compare_text(names + groups[i].name_offset,
                                      names + groups[order[at - 1]].name_offset) < 0) {
                order[at] = order[at - 1];
                --at;
            }
            order[at] = static_cast<uint8_t>(i);
        }
    }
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

void add_browser_path(const denver_dir_entry &entry, uint16_t *paths, size_t &count, size_t limit)
{
    const size_t path_bytes = strlen(path) + 1;
    const size_t available = name_budget - pending.name_bytes;
    if (count == limit || path_bytes >= available) {
        state.capacity_reached = true;
        return;
    }
    char name[kMaxName];
    denver_directory_display_name(&entry, name, sizeof(name));
    if (!strcmp(name, entry.short_name) || strlen(name) >= available - path_bytes)
        name[0] = '\0';
    char *saved = pending.storage->names + pending.name_bytes;
    paths[count++] = static_cast<uint16_t>(pending.name_bytes);
    memcpy(saved, path, path_bytes);
    strcpy(saved + path_bytes, name);
    pending.name_bytes += path_bytes + strlen(name) + 1;
}

void add_entry(const denver_dir_entry &file, const char *full_path)
{
    char title[kMaxName];
    denver_directory_display_name(&file, title, sizeof(title));
    size_t length = strlen(title);
    if (mp3_name(title) || denver_pcm_format(title))
        length = strrchr(title, '.') - title;
    const size_t path_bytes = strlen(full_path) + 1;
    const size_t bytes = path_bytes + length + 1;
    if (pending.count == kMaxTracks || bytes > name_budget - pending.name_bytes) {
        state.capacity_reached = true;
        return;
    }
    char *saved_path = pending.storage->names + pending.name_bytes;
    char *saved_title = saved_path + path_bytes;
    memcpy(saved_path, full_path, path_bytes);
    memcpy(saved_title, title, length);
    saved_title[length] = '\0';
    pending.storage->entries[pending.count++] = {0, file.size, 0,
        static_cast<uint16_t>(pending.name_bytes),
        static_cast<uint16_t>(pending.name_bytes + path_bytes), false, 0, 0, {}};
    pending.name_bytes += bytes;
    state.scan_found = pending.count;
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
        if (depth == depth_limit) {
            state.capacity_reached = true;
            return;
        }
        Directory &child = directories[depth];
        if (denver_directory_open(&child.stock, path + sizeof(mount)) != 0) {
            end_scan(ESP_FAIL);
            return;
        }
        child.path_length = base + 1 + length;
        add_browser_path(file, pending.storage->folders, pending.folder_count, folder_limit);
        ++depth;
        return;
    }
    if ((mp3_name(file.short_name) || denver_pcm_format(file.short_name)) && file.size >= 4096)
        add_entry(file, path);
    else if (playlist_name(file.name) || playlist_name(file.short_name))
        add_browser_path(file, pending.storage->playlist_files, pending.playlist_file_count, playlist_file_limit);
}
}  // namespace

esp_err_t init()
{
    state.artwork_size = kDefaultArtworkSize;
    if (restore_library()) return ESP_OK;
    const esp_err_t result = start_scan();
    // A missing card is a usable GUI state. The user can rescan after inserting it.
    return result == ESP_ERR_NOT_FOUND ? ESP_OK : result;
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
    // Reserve the catalog in one block before LVGL builds its first screen.
    // Small per-file allocations leave too little contiguous room for MP3.
    pending.storage = static_cast<CatalogStorage *>(calloc(1, sizeof(CatalogStorage)));
    if (!pending.storage) {
        denver_directory_close(&directories[0].stock);
        state.last_error = ESP_ERR_NO_MEM;
        return state.last_error;
    }
    memcpy(path, mount, sizeof(mount));
    directories[0].path_length = sizeof(mount) - 1;
    depth = 1;
    tag_cursor = 0;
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
        for (unsigned i = 0; depth && i < steps_per_poll; ++i)
            scan_step();
        return;
    }
    if (tag_cursor < pending.count) {
        read_track_tags();
        return;
    }
    if (tag_cursor == pending.count) {
        finish_sort();
        state.scan_indexing = false;
        end_scan(ESP_OK);
    }
}

esp_err_t shutdown(uint32_t)
{
    end_scan(ESP_ERR_INVALID_STATE);
    clear_session_playlists();
    discard(active);
    free(direct_tracks);
    direct_tracks = nullptr;
    direct_count = direct_bytes = 0;
    catalog_dirty = false;
    library_dirty = library_restored = library_save_attempted = false;
    state = {};
    return ESP_OK;
}

Status status() { return state; }
size_t track_count() { return active.count; }

const char *denver_track_path(size_t index)
{
    if (index < active.count)
        return active.storage->names + active.storage->entries[index].path_offset;
    if (index >= kMaxTracks && index - kMaxTracks < direct_count)
        return direct_tracks->names + direct_tracks->paths[index - kMaxTracks];
    return nullptr;
}

const char *denver_track_filename_stem(size_t index)
{
    // The scan stores the original filename stem directly after the openable path.
    // The tag pass may redirect title_offset to the metadata title.
    if (index >= active.count) return nullptr;
    const char *file_path = denver_track_path(index);
    return file_path + strlen(file_path) + 1;
}

const char *denver_browser_name(const char *path, bool directory)
{
    if (active.storage) {
        const auto &storage = *active.storage;
        const uint16_t *paths = directory ? storage.folders : storage.playlist_files;
        const size_t count = directory ? active.folder_count : active.playlist_file_count;
        for (size_t i = 0; i < count; ++i) {
            const char *saved = storage.names + paths[i];
            if (strcmp(path, saved)) continue;
            const char *label = saved + strlen(saved) + 1;
            if (*label) return label;
            break;
        }
    }
    const char *basename = strrchr(path, '/');
    return basename ? basename + 1 : path;
}

bool track_at(size_t index, Track *track)
{
    if (track && index >= kMaxTracks && index - kMaxTracks < direct_count) {
        const size_t direct = index - kMaxTracks;
        *track = {};
        strcpy(track->path, direct_tracks->names + direct_tracks->paths[direct]);
        const char *filename = strrchr(track->path, '/') + 1;
        const char *suffix = strrchr(filename, '.');
        if (suffix) memcpy(track->title, filename, suffix - filename);
        const char *format = denver_pcm_format(filename);
        strcpy(track->format, format ? format : "MP3");
        track->size_bytes = direct_tracks->sizes[direct];
        return true;
    }
    if (!track || index >= active.count)
        return false;
    const Entry &entry = active.storage->entries[index];
    *track = {};
    strcpy(track->path, active.storage->names + entry.path_offset);
    strcpy(track->title, active.storage->names + entry.title_offset);
    char *fields[] = {track->artist, track->album, track->genre, track->year};
    for (unsigned kind = 0; kind < group_kinds; ++kind) {
        if (entry.groups[kind]) {
            const auto &group = active.storage->groups[kind][entry.groups[kind] - 1];
            strcpy(fields[kind], active.storage->names + group.name_offset);
        }
    }
    const char *format = denver_pcm_format(track->path);
    strcpy(track->format, format ? format : "MP3");
    track->size_bytes = entry.bytes;
    track->replay_gain_tenths_db = entry.replay_gain_tenths_db;
    track->artwork_key = entry.artwork_key;
    const auto album_kind = static_cast<unsigned>(GroupKind::Album);
    const unsigned album = entry.groups[album_kind];
    if (!track->artwork_key && album) {
        const auto &group = active.storage->groups[album_kind][album - 1];
        track->artwork_key = active.storage->entries[group.representative].artwork_key;
    }
    return true;
}

size_t group_count(GroupKind kind)
{
    const unsigned key = static_cast<unsigned>(kind);
    return key < group_kinds ? active.group_counts[key] : 0;
}

bool group_at(GroupKind kind, size_t index, Group *group)
{
    if (!group || index >= group_count(kind))
        return false;
    const unsigned key = static_cast<unsigned>(kind);
    const auto &entry = active.storage->groups[key][index];
    *group = {};
    strcpy(group->name, active.storage->names + entry.name_offset);
    group->representative_track = entry.representative;
    for (size_t i = 0; i < active.count; ++i)
        group->track_count += active.storage->entries[i].groups[key] == index + 1;
    return true;
}

bool sorted_group_index_at(SortSection section, size_t index, size_t *group_index)
{
    if (!group_index || (section != SortSection::Artists && section != SortSection::Albums))
        return false;
    const GroupKind kind = section == SortSection::Artists ? GroupKind::Artist : GroupKind::Album;
    if (index >= group_count(kind))
        return false;
    *group_index = active.storage->group_order[static_cast<unsigned>(kind)][index];
    return true;
}

size_t group_tracks(GroupKind kind, size_t index, size_t offset, size_t *indices, size_t capacity)
{
    if (!indices || index >= group_count(kind))
        return 0;
    const unsigned key = static_cast<unsigned>(kind);
    size_t written = 0;
    for (size_t i = 0; i < active.count && written < capacity; ++i) {
        const size_t track = active.storage->sorted[i];
        if (active.storage->entries[track].groups[key] == index + 1) {
            if (offset) --offset;
            else indices[written++] = track;
        }
    }
    return written;
}

static size_t artist_albums(size_t artist, size_t offset, size_t *result)
{
    if (artist >= group_count(GroupKind::Artist))
        return 0;
    const unsigned key = static_cast<unsigned>(GroupKind::Album);
    size_t count = 0;
    for (size_t i = 0; i < active.group_counts[key]; ++i) {
        const size_t album = active.storage->group_order[key][i];
        if (active.storage->groups[key][album].artist == artist + 1) {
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
    if (!track_index || index >= active.count)
        return false;
    *track_index = active.storage->sorted[index];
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
        if (!*alias || strlen(folder) + strlen(alias) + 1 >= sizeof(path)) continue;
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

uint32_t track_play_count(size_t index)
{
    return index < active.count ? active.storage->entries[index].plays : 0;
}

esp_err_t record_track_play(size_t index)
{
    if (index >= active.count)
        return ESP_ERR_NOT_FOUND;
    Entry &played = active.storage->entries[index];
    const unsigned old_rank = played.recent_rank ? played.recent_rank : kMaxTracks + 1;
    for (size_t i = 0; i < active.count; ++i) {
        Entry &entry = active.storage->entries[i];
        if (entry.recent_rank && entry.recent_rank < old_rank)
            ++entry.recent_rank;
    }
    played.recent_rank = 1;
    if (played.plays != UINT32_MAX)
        ++played.plays;
    catalog_dirty = true;
    return ESP_OK;
}

namespace {
bool smart_match(SmartPlaylistKind kind, const Entry &entry)
{
    switch (kind) {
        case SmartPlaylistKind::RecentlyAdded: return true;
        case SmartPlaylistKind::RecentlyPlayed:
        case SmartPlaylistKind::MostPlayed: return entry.plays != 0;
        case SmartPlaylistKind::NeverPlayed: return entry.plays == 0;
        default: return false;
    }
}

int compare_recent(const void *left, const void *right)
{
    const Entry *entries = active.storage->entries;
    return int(entries[*static_cast<const uint16_t *>(left)].recent_rank) -
           int(entries[*static_cast<const uint16_t *>(right)].recent_rank);
}

int compare_plays(const void *left, const void *right)
{
    const Entry *entries = active.storage->entries;
    const uint32_t a = entries[*static_cast<const uint16_t *>(left)].plays;
    const uint32_t b = entries[*static_cast<const uint16_t *>(right)].plays;
    if (a == b)
        return compare_recent(left, right);
    return a > b ? -1 : 1;
}
}

size_t smart_playlist_track_count(SmartPlaylistKind kind)
{
    size_t count = 0;
    for (size_t i = 0; i < active.count; ++i)
        count += smart_match(kind, active.storage->entries[i]);
    return count;
}

size_t smart_playlist_tracks(SmartPlaylistKind kind, size_t offset,
                             size_t *indices, size_t capacity)
{
    if (!indices || !capacity)
        return 0;
    uint16_t matches[kMaxTracks];
    size_t count = 0;
    for (size_t i = active.count; i > 0; --i) {
        if (smart_match(kind, active.storage->entries[i - 1]))
            matches[count++] = static_cast<uint16_t>(i - 1);
    }
    if (kind == SmartPlaylistKind::RecentlyPlayed || kind == SmartPlaylistKind::MostPlayed)
        qsort(matches, count, sizeof(matches[0]),
              kind == SmartPlaylistKind::RecentlyPlayed ? compare_recent : compare_plays);
    size_t written = 0;
    while (offset < count && written < capacity)
        indices[written++] = matches[offset++];
    return written;
}

size_t smart_playlist_count() { return static_cast<size_t>(SmartPlaylistKind::Count); }

bool smart_playlist_at(size_t index, SmartPlaylist *playlist)
{
    if (!playlist || index >= smart_playlist_count())
        return false;
    const auto kind = static_cast<SmartPlaylistKind>(index);
    *playlist = {kind, smart_playlist_track_count(kind)};
    return true;
}

namespace {
bool indexed_path(const char *name, size_t *track_index)
{
    if (!name || !track_index)
        return false;
    for (size_t i = 0; i < active.count; ++i) {
        if (compare_text(name, active.storage->names + active.storage->entries[i].path_offset) == 0) {
            *track_index = i;
            return true;
        }
    }
    return false;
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
    if (direct_count == kMaxTracks || path_bytes > direct_name_budget - direct_bytes)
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
    if (!folder || strncmp(folder, mount, sizeof(mount) - 1) ||
        (folder[sizeof(mount) - 1] != '/' && folder[sizeof(mount) - 1] != '\0'))
        return 0;
    size_t found = 0;
    size_t written = 0;
    for (size_t i = 0; i < active.folder_count; ++i) {
        const char *child = child_path(folder, active.storage->names + active.storage->folders[i]);
        if (child && !strchr(child, '/') && found++ >= offset && names && written < capacity)
            strcpy(names[written++], child);
    }
    if (total) *total = found;
    return written;
}

size_t folder_tracks(const char *folder, size_t offset, size_t *indices,
                     size_t capacity, size_t *total)
{
    size_t found = 0;
    size_t written = 0;
    for (size_t i = 0; i < active.count; ++i) {
        const char *child = child_path(folder, active.storage->names + active.storage->entries[i].path_offset);
        if (child && !strchr(child, '/') && found++ >= offset && indices && written < capacity)
            indices[written++] = i;
    }
    if (total) *total = found;
    return written;
}

size_t folder_files(const char *folder, size_t offset, FolderFile *files,
                    size_t capacity, size_t *total)
{
    size_t found = 0;
    size_t written = 0;
    for (size_t i = 0; i < active.count; ++i) {
        const char *filename = active.storage->names + active.storage->entries[i].path_offset;
        const char *child = child_path(folder, filename);
        if (child && !strchr(child, '/') && found++ >= offset && files && written < capacity) {
            strcpy(files[written].path, filename);
            files[written++].kind = FileKind::Audio;
        }
    }
    for (size_t i = 0; i < active.playlist_file_count; ++i) {
        const char *filename = active.storage->names + active.storage->playlist_files[i];
        const char *child = child_path(folder, filename);
        if (child && !strchr(child, '/') && found++ >= offset && files && written < capacity) {
            strcpy(files[written].path, filename);
            files[written++].kind = FileKind::Playlist;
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
    for (size_t i = 0; i < active.count; ++i) {
        if (!child_path(folder, active.storage->names + active.storage->entries[i].path_offset))
            continue;
        if (*count == capacity)
            return false;
        indices[(*count)++] = i;
    }
    return true;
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
    const size_t root_len = strlen(root);
    if ((*sub && *sub != '/') || root_len >= sizeof(current_path))
        return false;
    ++denver_app_scan_report[0];
    denver_app_scan_report[2] = 0;
    denver_app_scan_report[3] = 0;
    denver_app_scan_report[4] = 0;
    const int root_result = denver_directory_open(&dirs[0].stock, sub[0] && sub[1] ? sub + 1 : "/");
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
    memcpy(current_path, root, root_len + 1);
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
    return index < active.count && active.storage->entries[index].favorite;
}

esp_err_t set_favorite(size_t index, bool favorite)
{
    if (index >= active.count)
        return ESP_ERR_NOT_FOUND;
    if (active.storage->entries[index].favorite != favorite) {
        active.storage->entries[index].favorite = favorite;
        catalog_dirty = true;
        save_catalog_state();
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
    if (list.count == kMaxTracks)
        return ESP_ERR_INVALID_SIZE;
    list.indices[list.count++] = static_cast<uint16_t>(index);
    catalog_dirty = true;
    save_catalog_state();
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
            save_catalog_state();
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
        save_catalog_state();
        return ESP_OK;
    }
    for (size_t i = 0; i < active.count; ++i) {
        if (active.storage->entries[i].favorite) {
            active.storage->entries[i].favorite = false;
            catalog_dirty = true;
        }
    }
    save_catalog_state();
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
    save_catalog_state();
    if (created_index)
        *created_index = playlist_used;
    return ESP_OK;
}

esp_err_t clear_playlists()
{
    clear_session_playlists();
    if (active.storage) {
        for (size_t i = 0; i < active.count; ++i) {
            active.storage->entries[i].favorite = false;
        }
    }
    catalog_dirty = true;
    save_catalog_state();
    return ESP_OK;
}

esp_err_t save_catalog_state()
{
    if (!denver_state_enabled() || !catalog_dirty || !active.storage)
        return ESP_OK;
    denver::SnapshotHeader header{};
    catalog_store.initialize(header);
    header.current = static_cast<uint16_t>(playlist_used);
    for (size_t i = 0; i < active.count; ++i) {
        const Entry &entry = active.storage->entries[i];
        if (!entry.favorite && !entry.plays && !entry.recent_rank)
            continue;
        const char *track_path = active.storage->names + entry.path_offset;
        const size_t length = strlen(track_path);
        if (length <= 8 || length >= kMaxPath)
            return ESP_ERR_INVALID_ARG;
        ++header.tracks;
        header.payload += static_cast<uint32_t>(sizeof(SavedTrackState) + length);
    }
    for (size_t list_index = 0; list_index < playlist_used; ++list_index) {
        const SessionPlaylist &list = *playlists[list_index];
        const size_t name_length = strlen(list.name);
        if (!name_length || name_length >= kMaxName || list.count > kMaxTracks)
            return ESP_ERR_INVALID_ARG;
        header.payload += static_cast<uint32_t>(sizeof(SavedPlaylistHeader) + name_length);
        for (size_t i = 0; i < list.count; ++i) {
            if (list.indices[i] >= active.count)
                return ESP_ERR_INVALID_ARG;
            const char *track_path =
                active.storage->names + active.storage->entries[list.indices[i]].path_offset;
            const size_t length = strlen(track_path);
            if (length <= 8 || length >= kMaxPath)
                return ESP_ERR_INVALID_ARG;
            header.payload += static_cast<uint32_t>(1 + length);
        }
    }
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(denver::SnapshotHeader, checksum));
    for (size_t i = 0; i < active.count; ++i) {
        const Entry &entry = active.storage->entries[i];
        if (!entry.favorite && !entry.plays && !entry.recent_rank)
            continue;
        const char *track_path = active.storage->names + entry.path_offset;
        const SavedTrackState record{
            static_cast<uint8_t>(strlen(track_path)),
            static_cast<uint8_t>(entry.favorite ? 1 : 0),
            entry.recent_rank,
            entry.plays,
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
            const char *track_path =
                active.storage->names + active.storage->entries[list.indices[i]].path_offset;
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
        const Entry &entry = active.storage->entries[i];
        if (!entry.favorite && !entry.plays && !entry.recent_rank)
            continue;
        const char *track_path = active.storage->names + entry.path_offset;
        const SavedTrackState record{
            static_cast<uint8_t>(strlen(track_path)),
            static_cast<uint8_t>(entry.favorite ? 1 : 0),
            entry.recent_rank,
            entry.plays,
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
            const char *track_path =
                active.storage->names + active.storage->entries[list.indices[i]].path_offset;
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
    size_t written = 0;
    for (size_t playlist = 0; playlist < playlist_count() && written < capacity; ++playlist) {
        const SessionPlaylist *list = playlist ? playlists[playlist - 1] : nullptr;
        const size_t count = list ? list->count : active.count;
        for (size_t i = 0; i < count && written < capacity; ++i) {
            const size_t index = list ? list->indices[i] : i;
            if (!search_indices[index] || (!list && !is_favorite(index)))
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
    search_state.total = songs ? active.count : group_count(kind);
    for (size_t i = 0; i < search_state.total; ++i) {
        const size_t index = songs ? active.storage->sorted[i] : active.storage->group_order[key][i];
        const uint16_t name_offset = songs ? active.storage->entries[index].title_offset
                                           : active.storage->groups[key][index].name_offset;
        const char *name = active.storage->names + name_offset;
        const bool matches = contains_folded(name, query);
        if (playlist)
            search_indices[index] = matches;
        else if (matches)
            search_indices[search_state.result_count++] = static_cast<uint16_t>(index);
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
    if (!results)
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
    return lyra::media::library_dirty && !lyra::media::library_save_attempted;
}

esp_err_t lyra_denver_save_library()
{
    using namespace lyra::media;
    if (!denver_state_enabled() || !library_dirty || !active.storage)
        return ESP_OK;

    library_save_attempted = true;
    const auto &data = *active.storage;
    LibraryHeader info{static_cast<uint16_t>(active.name_bytes),
                       static_cast<uint16_t>(active.folder_count),
                       static_cast<uint16_t>(active.playlist_file_count), {}};
    memcpy(info.groups, active.group_counts, sizeof(info.groups));
    denver::SnapshotHeader header{};
    library_store.initialize(header);
    header.payload = library_payload;
    header.tracks = static_cast<uint16_t>(active.count);
    header.current = state.capacity_reached ? 1 : 0;
    header.position_ms = library_format;
    uint32_t crc = denver_state_crc32(UINT32_MAX, &header, offsetof(denver::SnapshotHeader, checksum));
    crc = denver_state_crc32(crc, &info, sizeof(info));
    header.checksum = ~denver_state_crc32(crc, &data, sizeof(data));

    unsigned target;
    int file;
    const esp_err_t opened = library_store.begin_write(header, target, file);
    if (opened != ESP_OK) return opened;
    const bool written = denver::write_exact(file, &info, sizeof(info)) &&
                         denver::write_exact(file, &data, sizeof(data));
    const auto result = library_store.finish_write(header, target, file, written);
    if (result == ESP_OK) library_dirty = false;
    return result;
}

void lyra_denver_catalog_poll()
{
    lyra::media::poll_denver();
}
