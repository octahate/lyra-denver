/* SPDX-License-Identifier: Apache-2.0 */
#include "../lyra_gui_internal.h"
#if defined(LYRA_PLATFORM_DENVER)
#include "denver_board.h"
#include "denver_sd.h"
#include "denver_snapshot.h"
#include "lyra_denver_audio.h"
extern "C" {
volatile uint32_t denver_photo_report[7];
}
#else
#include "lyra_image_file.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <atomic>
#include <cerrno>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lyra::gui::internal {
#if defined(LYRA_PLATFORM_DENVER)
namespace {
constexpr size_t kTextPageBytes = 1024;
constexpr uint16_t kImageViewHeight = 408;
constexpr uint32_t kImagePixelWidth = denver_scale_x(kScreenWidth);
constexpr uint32_t kImagePixelHeight = denver_scale_y(kImageViewHeight);
constexpr uint32_t kNativeZoom = 65536;
char s_file_path[lyra::media::kMaxPath];
lyra::media::FileKind s_file_kind;
View s_file_back_view = View::Folders;

struct Bookmark {
    uint32_t offset{}, scroll{};
    uint8_t font{}, dark{}, used{};
    char path[lyra::media::kMaxPath]{};
};

Bookmark s_denver_bookmarks[4]{};
bool s_denver_bookmarks_loaded = false;
bool s_denver_bookmarks_dirty = false;
constexpr char kBookmarkSlots[3][13] = {"LYRABMK0.DAT", "LYRABMK1.DAT", "LYRABMK2.DAT"};
constexpr char kBookmarkMagic[8] = {'L', 'Y', 'R', 'A', 'B', 'M', 'K', '1'};
denver::Snapshot s_bookmark_store(
    kBookmarkSlots, kBookmarkMagic, sizeof(s_denver_bookmarks),
    [](const denver::SnapshotHeader &header) {
        return header.payload == sizeof(s_denver_bookmarks);
    });

void ensure_bookmarks_loaded()
{
    if (s_denver_bookmarks_loaded) return;
    s_denver_bookmarks_loaded = true;
    if (!denver_state_enabled() || !s_bookmark_store.find()) return;
    const int file = s_bookmark_store.open_read();
    if (file < 0 || file > 3) return;
    Bookmark loaded[4]{};
    const bool ok = denver::read_exact(file, loaded, sizeof(loaded));
    denver_sd_close(file);
    if (ok) {
        for (auto &entry : loaded) entry.path[sizeof(entry.path) - 1] = '\0';
        std::memcpy(s_denver_bookmarks, loaded, sizeof(s_denver_bookmarks));
    }
}

void persist_bookmarks()
{
    if (!denver_state_enabled()) return;
    denver::SnapshotHeader header{};
    s_bookmark_store.initialize(header);
    header.payload = sizeof(s_denver_bookmarks);
    const uint32_t header_crc = denver_state_crc32(
        UINT32_MAX, &header, offsetof(denver::SnapshotHeader, checksum));
    header.checksum = ~denver_state_crc32(
        header_crc, s_denver_bookmarks, sizeof(s_denver_bookmarks));
    unsigned target = 0;
    int file = -1;
    if (s_bookmark_store.begin_write(header, target, file) != ESP_OK) return;
    const bool written = denver::write_exact(file, s_denver_bookmarks, sizeof(s_denver_bookmarks));
    if (s_bookmark_store.finish_write(header, target, file, written) == ESP_OK) {
        s_denver_bookmarks_dirty = false;
    }
}

void persist_bookmarks_if_idle()
{
    if (!s_denver_bookmarks_dirty) return;
    const auto audio = lyra::audio::status();
    if (!audio.playing || audio.paused) {
        persist_bookmarks();
    }
}

struct Viewer {
    char path[lyra::media::kMaxPath];
    lv_obj_t *root, *body, *label, *image, *canvas, *status, *bookmark_menu;
    lv_point_t drag_point;
    bool dragging;
    uint16_t *pixels;
    lv_image_dsc_t descriptor;
    uint32_t img_width, img_height;
    uint32_t zoom, fit_zoom;
    uint16_t preview_width, preview_height;
    char text[kTextPageBytes + 1];
    uint32_t offset, next_offset, file_size;
    uint32_t previous_offsets[32];
    unsigned previous_count;
    uint8_t font_size;
    bool dark, is_text, loaded, changing_scale, bookmark_removed;
};

lv_obj_t *viewer_box(lv_obj_t *parent, int x, int y, int width, int height, lv_color_t color)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, width, height);
    lv_obj_set_style_bg_color(box, color, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

void release(Viewer *v)
{
    if (!v) return;
    if (v->pixels) denver_free(v->pixels);
    lv_free(v);
}

bool read_bookmark(Viewer *v, Bookmark *mark)
{
    ensure_bookmarks_loaded();
    for (const auto &entry : s_denver_bookmarks) {
        if (entry.used && std::strcmp(entry.path, v->path) == 0) {
            *mark = entry;
            return true;
        }
    }
    return false;
}

void store_bookmark(Viewer *v, bool update_status)
{
    ensure_bookmarks_loaded();
    Bookmark *slot = &s_denver_bookmarks[0];
    for (auto &entry : s_denver_bookmarks) {
        if (entry.used && std::strcmp(entry.path, v->path) == 0) {
            slot = &entry;
            break;
        }
        if (!entry.used) {
            slot = &entry;
        }
    }
    const uint32_t scroll = static_cast<uint32_t>(std::max<int32_t>(0, lv_obj_get_scroll_y(v->body)));
    const uint8_t dark = v->dark ? 1 : 0;
    const bool changed = !slot->used || slot->offset != v->offset || slot->scroll != scroll ||
                         slot->font != v->font_size || slot->dark != dark ||
                         std::strcmp(slot->path, v->path) != 0;
    slot->offset = v->offset;
    slot->scroll = scroll;
    slot->font = v->font_size;
    slot->dark = dark;
    slot->used = 1;
    copy_ui_text(slot->path, sizeof(slot->path), v->path);
    v->bookmark_removed = false;
    if (changed) {
        s_denver_bookmarks_dirty = true;
        persist_bookmarks_if_idle();
    }
    if (update_status && v->status) {
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::ReaderBookmarkSaved));
    }
}

void save_bookmark(Viewer *v)
{
    store_bookmark(v, true);
}

void remove_bookmark(Viewer *v)
{
    ensure_bookmarks_loaded();
    bool changed = false;
    for (auto &entry : s_denver_bookmarks) {
        if (entry.used && std::strcmp(entry.path, v->path) == 0) {
            entry.used = 0;
            entry.path[0] = '\0';
            changed = true;
        }
    }
    if (changed) {
        s_denver_bookmarks_dirty = true;
        persist_bookmarks_if_idle();
    }
    v->bookmark_removed = true;
    lv_label_set_text(v->status, tr(lyra::i18n::StringId::ReaderBookmarkRemoved));
}

const lv_font_t *reader_font(unsigned size)
{
    if (size == 0) return lyra::font::ui();
    static lv_font_t large = lv_font_montserrat_16;
    large.fallback = lyra::font::ui();
    return &large;
}

int32_t reader_line_height(Viewer *v)
{
    const lv_font_t *font = reader_font(v->font_size);
    const int32_t lh = lv_font_get_line_height(font) +
                       lv_obj_get_style_text_line_space(v->label, LV_PART_MAIN);
    return lh > 0 ? lh : 16;
}

int32_t reader_page_height(Viewer *v)
{
    const int32_t lh = reader_line_height(v);
    const int32_t avail_phys = denver_scale_y(356);
    const int32_t lines = std::max<int32_t>(1, avail_phys / lh);
    return lines * lh;
}

int32_t snap_scroll_to_line(Viewer *v, int32_t y)
{
    const int32_t lh = reader_line_height(v);
    if (y <= 0) return 0;
    const int32_t max_scroll = std::max<int32_t>(0,
        lv_obj_get_scroll_bottom(v->body) + lv_obj_get_scroll_y(v->body));
    int32_t snapped = ((y + lh / 2) / lh) * lh;
    if (snapped > max_scroll) snapped = (max_scroll / lh) * lh;
    return std::max<int32_t>(0, snapped);
}

void reader_style(Viewer *v)
{
    const lv_color_t bg = lv_color_hex(v->dark ? 0 : 0xFFFFFF);
    const lv_color_t fg = lv_color_hex(v->dark ? 0xFFFFFF : 0);
    lv_obj_set_style_bg_color(v->root, bg, 0);
    lv_obj_set_style_bg_color(v->body, bg, 0);
    lv_obj_set_style_text_color(v->label, fg, 0);
    lv_obj_set_style_text_font(v->label, reader_font(v->font_size), 0);
    lv_obj_set_style_text_color(v->status, fg, 0);
    // Size the reading viewport in physical pixels to an exact multiple of
    // line_height so no letter at the top or bottom edge is ever sliced.
    const int32_t avail_phys = denver_scale_y(356);
    const int32_t page_h = reader_page_height(v);
    const int32_t top_y_phys = denver_scale_y(72) + (avail_phys - page_h) / 2;
    (::lv_obj_set_pos)(v->body, 0, top_y_phys);
    (::lv_obj_set_size)(v->body, denver_scale_x(320), page_h);
    (::lv_obj_set_pos)(v->label, denver_scale_x(10), 0);
    lv_obj_update_layout(v->body);
    const int32_t cur_y = lv_obj_get_scroll_y(v->body);
    lv_obj_scroll_to_y(v->body, snap_scroll_to_line(v, cur_y), LV_ANIM_OFF);
}

int open_sd_path(const char *path)
{
    if (!path || std::strncmp(path, "/sdcard/", 8) != 0) return -1;
    const int fd = denver_sd_open(path + 8);
    if (fd >= 0 && fd <= 3) return fd;
    return denver_sd_open(path + 7);
}

bool text_page(Viewer *v, uint32_t offset, uint32_t scroll = 0)
{
    if (!lyra::media::status().mounted) {
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::NoMicroSdCard));
        return false;
    }
    const int fd = open_sd_path(v->path);
    if (fd < 0 || fd > 3) {
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileOpenFailed));
        return false;
    }
    v->file_size = denver_sd_size(fd);
    if (offset >= v->file_size) offset = 0;
    if (denver_sd_seek(fd, offset) < 0) {
        denver_sd_close(fd);
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileReadFailed));
        return false;
    }
    lyra_denver_audio_poll();
    const int read_bytes = denver_sd_read(fd, v->text, static_cast<uint32_t>(kTextPageBytes));
    denver_sd_close(fd);
    lyra_denver_audio_poll();
    if (read_bytes < 0) {
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileReadFailed));
        return false;
    }
    size_t count = static_cast<size_t>(read_bytes);
    size_t start = 0;
    while (start < count && (uint8_t(v->text[start]) & 0xC0) == 0x80) ++start;
    if (offset + count < v->file_size) {
        size_t last = count;
        while (last > start && (uint8_t(v->text[last - 1]) & 0xC0) == 0x80) --last;
        if (last > start) {
            --last;
            const uint8_t lead = v->text[last];
            const unsigned needed = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
            if (count - last < needed) count = last;
        }
        // Prefer breaking a chunk on whitespace/newline so words are not split across pages.
        const size_t min_break = count > start + 64 ? count - 48 : start;
        for (size_t b = count; b > min_break; --b) {
            const char ch = v->text[b - 1];
            if (ch == '\n' || ch == ' ' || ch == '\t') {
                count = b;
                break;
            }
        }
    }
    v->offset = offset + static_cast<uint32_t>(start);
    v->next_offset = offset + static_cast<uint32_t>(count);
    std::memmove(v->text, v->text + start, count - start);
    count -= start;
    if (v->offset == 0 && count >= 3 && uint8_t(v->text[0]) == 0xEF &&
        uint8_t(v->text[1]) == 0xBB && uint8_t(v->text[2]) == 0xBF) {
        std::memmove(v->text, v->text + 3, count - 3);
        count -= 3;
    }
    for (size_t i = 0; i < count; ++i) {
        if (v->text[i] == '\r' || v->text[i] == '\t' || !v->text[i]) v->text[i] = ' ';
    }
    v->text[count] = '\0';
    lv_label_set_text(v->label, count ? v->text : tr(lyra::i18n::StringId::ReaderEmptyFile));
    char position[64];
    std::snprintf(position, sizeof(position), "%lu / %lu bytes",
                  static_cast<unsigned long>(v->offset),
                  static_cast<unsigned long>(v->file_size));
    lv_label_set_text(v->status, position);
    reader_style(v);
    lv_obj_scroll_to_y(v->body, snap_scroll_to_line(v, static_cast<int32_t>(scroll)), LV_ANIM_OFF);
    return true;
}

void text_next(Viewer *v);
void text_previous(Viewer *v, bool bottom = false);

void text_page_scroll(Viewer *v, int direction)
{
    const int32_t lh = reader_line_height(v);
    const int32_t page_h = reader_page_height(v);
    const int32_t cur = lv_obj_get_scroll_y(v->body);
    const int32_t rem_bottom = lv_obj_get_scroll_bottom(v->body);
    if (direction > 0) {
        if (rem_bottom <= lh / 2) {
            text_next(v);
            return;
        }
        int32_t next_y = ((cur + page_h) / lh) * lh;
        const int32_t max_y = cur + rem_bottom;
        if (next_y > max_y) next_y = max_y;
        // Snap down to whole line unless we are already at the very last line.
        if (next_y < max_y) next_y = (next_y / lh) * lh;
        else next_y = ((max_y + lh - 1) / lh) * lh;
        lv_obj_scroll_to_y(v->body, std::min(next_y, max_y), LV_ANIM_OFF);
    } else {
        if (cur <= lh / 2) {
            text_previous(v, true);
            return;
        }
        int32_t prev_y = cur - page_h;
        if (prev_y < 0) prev_y = 0;
        else prev_y = (prev_y / lh) * lh;
        lv_obj_scroll_to_y(v->body, prev_y, LV_ANIM_OFF);
    }
}

void text_next(Viewer *v)
{
    if (v->next_offset >= v->file_size) return;
    const uint32_t previous = v->offset;
    if (text_page(v, v->next_offset)) {
        if (v->previous_count == 32) {
            std::memmove(v->previous_offsets, v->previous_offsets + 1, 31 * sizeof(uint32_t));
            --v->previous_count;
        }
        v->previous_offsets[v->previous_count++] = previous;
    }
}

void text_previous(Viewer *v, bool bottom)
{
    if (!v->offset) return;
    const uint32_t offset = v->previous_count ? v->previous_offsets[v->previous_count - 1] :
        (v->offset > kTextPageBytes ? v->offset - static_cast<uint32_t>(kTextPageBytes) : 0);
    if (text_page(v, offset)) {
        if (v->previous_count) --v->previous_count;
        if (bottom) {
            const int32_t lh = reader_line_height(v);
            const int32_t page_h = reader_page_height(v);
            const int32_t max_y = std::max<int32_t>(0,
                lv_obj_get_scroll_bottom(v->body) + lv_obj_get_scroll_y(v->body));
            // Land on the last full-page boundary so no top line is cut.
            int32_t target = (max_y / page_h) * page_h;
            if (max_y - target > lh / 2 && target + page_h <= max_y + page_h) {
                target = (max_y / lh) * lh;
            }
            lv_obj_scroll_to_y(v->body, std::max<int32_t>(0, target), LV_ANIM_OFF);
        }
    }
}

void close_bookmark_menu(Viewer *v)
{
    if (!v->bookmark_menu) return;
    lv_obj_t *menu = v->bookmark_menu;
    v->bookmark_menu = nullptr;
    lv_obj_delete(menu);
}

void show_bookmark_menu(Viewer *v)
{
    close_bookmark_menu(v);
    Bookmark mark;
    const bool saved = read_bookmark(v, &mark);
    v->bookmark_menu = viewer_box(v->root, 0, 0, 320, 480, lv_color_hex(0));
    lv_obj_add_flag(v->bookmark_menu, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *title = make_label(v->bookmark_menu, tr(lyra::i18n::StringId::ReaderBookmark), lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(title, 20, 105);
    const lyra::i18n::StringId labels[] = {
        lyra::i18n::StringId::SaveKey,
        lyra::i18n::StringId::ReaderBookmarkJump,
        lyra::i18n::StringId::Remove,
    };
    for (unsigned action = 0; action < 4; ++action) {
        lv_obj_t *button = viewer_box(v->bookmark_menu, action == 3 ? 264 : 20,
            action == 3 ? 96 : 150 + action * 58, action == 3 ? 40 : 280, 46,
            lv_color_hex(0x202020));
        lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x404040), LV_STATE_PRESSED);
        lv_obj_t *label = make_label(button, action == 3 ? LV_SYMBOL_CLOSE : tr(labels[action]), lv_color_hex(0xFFFFFF));
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
        make_marquee(label, action == 3 ? 32 : 260);
        lv_obj_center(label);
        if (!saved && (action == 1 || action == 2)) {
            lv_obj_add_state(button, LV_STATE_DISABLED);
            lv_obj_set_style_text_opa(label, LV_OPA_40, 0);
        }
        lv_obj_set_user_data(button, reinterpret_cast<void *>(uintptr_t(action)));
        lv_obj_add_event_cb(button, [](lv_event_t *event) {
            auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
            const unsigned action = reinterpret_cast<uintptr_t>(
                lv_obj_get_user_data(lv_event_get_current_target_obj(event)));
            close_bookmark_menu(v);
            if (action == 0) save_bookmark(v);
            else if (action == 1) {
                Bookmark mark;
                if (read_bookmark(v, &mark)) {
                    v->font_size = mark.font;
                    v->dark = mark.dark != 0;
                    if (text_page(v, mark.offset, mark.scroll)) v->previous_count = 0;
                }
            } else if (action == 2) remove_bookmark(v);
        }, LV_EVENT_CLICKED, v);
    }
}

uint32_t scaled_dimension(uint32_t source, uint32_t zoom)
{
    return std::max<uint64_t>(1, uint64_t(source) * zoom / kNativeZoom);
}

void image_descriptor(lv_image_dsc_t *descriptor, uint16_t *pixels, unsigned width, unsigned height)
{
    *descriptor = {};
    descriptor->header.magic = LV_IMAGE_HEADER_MAGIC;
    descriptor->header.cf = LV_COLOR_FORMAT_RGB565;
    descriptor->header.w = width;
    descriptor->header.h = height;
    descriptor->header.stride = width * 2;
    descriptor->data_size = width * height * 2;
    descriptor->data = reinterpret_cast<const uint8_t *>(pixels);
}

void image_scale(Viewer *v, uint32_t zoom, bool centre = false)
{
    if (!v->loaded) return;
    v->changing_scale = true;
    v->zoom = zoom;
    const int width = static_cast<int>(scaled_dimension(v->img_width, zoom));
    const int height = static_cast<int>(scaled_dimension(v->img_height, zoom));
    // The image and scroll offsets are already expressed in physical pixels.
    (::lv_obj_set_size)(v->canvas, std::max<int>(kImagePixelWidth, width), std::max<int>(kImagePixelHeight, height));
    (::lv_obj_set_size)(v->image, width, height);
    lv_image_set_inner_align(v->image, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_center(v->image);
    lv_obj_update_layout(v->body);
    if (centre) {
        const int x = std::max<int>(0, (width - int(kImagePixelWidth)) / 2);
        const int y = std::max<int>(0, (height - int(kImagePixelHeight)) / 2);
        lv_obj_scroll_to(v->body, x, y, LV_ANIM_OFF);
    }
    v->changing_scale = false;
}

uint16_t read_le16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t read_le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint16_t read_be16(const uint8_t *p)
{
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]);
}

uint32_t read_be32(const uint8_t *p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint16_t *allocate_preview(uint32_t src_w, uint32_t src_h, uint32_t *out_w, uint32_t *out_h)
{
    constexpr uint32_t heap_reserve = 2048;
    const uint32_t largest = denver_heap_largest_free();
    if (largest <= heap_reserve) return nullptr;
    const uint32_t pixel_budget = (largest - heap_reserve) / sizeof(uint16_t);

    const bool landscape = src_w >= src_h;
    uint32_t low = 1;
    uint32_t high = landscape ? std::min(src_w, kImagePixelWidth) : std::min(src_h, kImagePixelHeight);
    uint32_t pw = 0, ph = 0;
    while (low <= high) {
        const uint32_t side = low + (high - low) / 2;
        const uint32_t w = landscape ? side : std::max<uint32_t>(1, side * src_w / src_h);
        const uint32_t h = landscape ? std::max<uint32_t>(1, side * src_h / src_w) : side;
        if (w <= kImagePixelWidth && h <= kImagePixelHeight && w * h <= pixel_budget) {
            pw = w;
            ph = h;
            low = side + 1;
        } else {
            high = side - 1;
        }
    }
    *out_w = pw;
    *out_h = ph;
    return pw ? static_cast<uint16_t *>(denver_alloc(pw * ph * sizeof(uint16_t), 4)) : nullptr;
}

void load_denver_image(Viewer *v)
{
    ++denver_photo_report[0];
    for (unsigned i = 1; i < 7; ++i) denver_photo_report[i] = 0;
    denver_photo_report[1] = denver_heap_largest_free();
    const int fd = open_sd_path(v->path);
    if (fd < 0 || fd > 3) {
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileOpenFailed));
        return;
    }
    v->file_size = denver_sd_size(fd);
    uint8_t hdr[64]{};
    lyra_denver_audio_poll();
    const int n = denver_sd_read(fd, hdr, sizeof(hdr));
    const char *format_name = "IMAGE";
    bool out_of_memory = false;
    if (n >= 34 && hdr[0] == 'B' && hdr[1] == 'M') {
        format_name = "BMP";
        const uint32_t data_offset = read_le32(hdr + 10);
        const int32_t bmp_w = static_cast<int32_t>(read_le32(hdr + 18));
        const int32_t bmp_h_raw = static_cast<int32_t>(read_le32(hdr + 22));
        const bool top_down = bmp_h_raw < 0;
        const uint32_t bmp_h = top_down ? 0u - uint32_t(bmp_h_raw) : uint32_t(bmp_h_raw);
        const uint16_t bpp = read_le16(hdr + 28);
        const uint32_t comp = read_le32(hdr + 30);
        if (bmp_w > 0 && bmp_h > 0) {
            v->img_width = static_cast<uint32_t>(bmp_w);
            v->img_height = static_cast<uint32_t>(bmp_h);
        }
        if (bmp_w > 0 && bmp_h > 0 && bmp_w <= 4096 && bmp_h <= 4096 &&
            comp == 0 && (bpp == 16 || bpp == 24 || bpp == 32)) {
            uint32_t pw = 1, ph = 1;
            const uint32_t bytes_per_pixel = bpp / 8u;
            const uint32_t row_stride = ((v->img_width * bytes_per_pixel + 3u) & ~3u);
            if (uint64_t(data_offset) + uint64_t(row_stride) * bmp_h <= v->file_size) {
                v->pixels = allocate_preview(v->img_width, v->img_height, &pw, &ph);
                out_of_memory = !v->pixels;
            }
            uint8_t chunk[512];
            if (v->pixels) {
                std::memset(v->pixels, 0, pw * ph * sizeof(uint16_t));
                bool ok = true;
                for (uint32_t py = 0; py < ph && ok; ++py) {
                    if ((py & 3u) == 0) lyra_denver_audio_poll();
                    const uint32_t src_y = (py * v->img_height) / ph;
                    const uint32_t bmp_row = top_down ? src_y : (v->img_height - 1 - src_y);
                    const uint32_t row_base = data_offset + bmp_row * row_stride;
                    uint32_t chunk_start = 0xFFFFFFFFu;
                    uint32_t chunk_len = 0;
                    uint16_t *dst = v->pixels + py * pw;
                    for (uint32_t px = 0; px < pw; ++px) {
                        const uint32_t src_x = (px * v->img_width) / pw;
                        const uint32_t byte_off = src_x * bytes_per_pixel;
                        if (chunk_start == 0xFFFFFFFFu || byte_off < chunk_start ||
                            byte_off + bytes_per_pixel > chunk_start + chunk_len) {
                            chunk_start = byte_off & ~3u;
                            chunk_len = std::min<uint32_t>(sizeof(chunk), row_stride - chunk_start);
                            if (denver_sd_seek(fd, row_base + chunk_start) < 0 ||
                                denver_sd_read(fd, chunk, chunk_len) != static_cast<int>(chunk_len)) {
                                ok = false;
                                break;
                            }
                        }
                        const uint8_t *p = chunk + (byte_off - chunk_start);
                        if (bpp == 16) {
                            const uint16_t raw = read_le16(p);
                            const uint16_t r = (raw >> 10) & 0x1Fu;
                            const uint16_t g = (raw >> 5) & 0x1Fu;
                            const uint16_t b = raw & 0x1Fu;
                            dst[px] = static_cast<uint16_t>((r << 11) | (g << 6) | b);
                        } else {
                            const uint16_t b = p[0] >> 3;
                            const uint16_t g = p[1] >> 2;
                            const uint16_t r = p[2] >> 3;
                            dst[px] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
                        }
                    }
                }
                if (ok) {
                    v->preview_width = static_cast<uint16_t>(pw);
                    v->preview_height = static_cast<uint16_t>(ph);
                    v->loaded = true;
                } else {
                    denver_free(v->pixels);
                    v->pixels = nullptr;
                }
            }
        }
    } else if (n >= 24 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G') {
        format_name = "PNG";
        v->img_width = read_be32(hdr + 16);
        v->img_height = read_be32(hdr + 20);
    } else if (n >= 10 && hdr[0] == 'G' && hdr[1] == 'I' && hdr[2] == 'F') {
        format_name = "GIF";
        v->img_width = read_le16(hdr + 6);
        v->img_height = read_le16(hdr + 8);
    } else if (n >= 4 && hdr[0] == 0xFF && hdr[1] == 0xD8) {
        format_name = "JPEG";
        uint32_t pos = 2;
        uint8_t seg[9]{};
        for (unsigned iter = 0; iter < 64 && pos + 9 < v->file_size; ++iter) {
            if ((iter & 7u) == 0) lyra_denver_audio_poll();
            if (denver_sd_seek(fd, static_cast<int32_t>(pos)) < 0 || denver_sd_read(fd, seg, sizeof(seg)) < 4) break;
            if (seg[0] != 0xFF) break;
            const uint8_t marker = seg[1];
            if (marker == 0xFF) { ++pos; continue; }
            if (marker == 0xD9 || marker == 0xDA) break;
            const uint16_t seg_len = read_be16(seg + 2);
            if (seg_len < 2) break;
            if ((marker == 0xC0 || marker == 0xC1 || marker == 0xC2) && seg_len >= 7) {
                v->img_height = read_be16(seg + 5);
                v->img_width = read_be16(seg + 7);
                break;
            }
            pos += 2 + seg_len;
        }
    }
    denver_sd_close(fd);
    lyra_denver_audio_poll();
    denver_photo_report[2] = v->img_width;
    denver_photo_report[3] = v->img_height;
    denver_photo_report[4] = v->preview_width;
    denver_photo_report[5] = v->preview_height;
    denver_photo_report[6] = out_of_memory;

    if (v->loaded && v->pixels) {
        v->fit_zoom = std::max<uint32_t>(1, std::min<uint64_t>(
            uint64_t(kImagePixelWidth) * kNativeZoom / v->img_width,
            uint64_t(kImagePixelHeight) * kNativeZoom / v->img_height));
        image_descriptor(&v->descriptor, v->pixels, v->preview_width, v->preview_height);
        v->canvas = viewer_box(v->body, 0, 0, kScreenWidth, kImageViewHeight, lv_color_hex(0));
        lv_obj_clear_flag(v->canvas, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(v->canvas, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(v->canvas, LV_OBJ_FLAG_SCROLL_CHAIN);
        v->image = lv_image_create(v->canvas);
        lv_image_set_antialias(v->image, false);
        lv_image_set_src(v->image, &v->descriptor);
        v->zoom = v->fit_zoom;
        image_scale(v, v->fit_zoom, true);
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::ImagePanHint));
        return;
    }

    lv_obj_t *card = make_box(v->body, 16, 28, 288, 240, kSurfaceRaised, 10, true);
    lv_obj_t *icon = make_label(card, LV_SYMBOL_IMAGE, kAccent);
#if defined(LYRA_PLATFORM_DENVER)
    lv_obj_set_style_text_font(icon, lyra::font::ui(), 0);
#else
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_16, 0);
#endif
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 22);
    const char *filename = std::strrchr(v->path, '/');
    lv_obj_t *name_label = make_label(card, filename ? filename + 1 : v->path, kTextPrimary);
    make_marquee(name_label, 256);
    lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(name_label, LV_ALIGN_TOP_MID, 0, 66);

    char meta_text[64];
    if (v->img_width && v->img_height) {
        std::snprintf(meta_text, sizeof(meta_text), "%s  %lu x %lu px",
                      format_name,
                      static_cast<unsigned long>(v->img_width),
                      static_cast<unsigned long>(v->img_height));
    } else {
        std::snprintf(meta_text, sizeof(meta_text), "%s", format_name);
    }
    lv_obj_t *meta_label = make_label(card, meta_text, kTextSecondary);
    lv_obj_set_width(meta_label, 260);
    lv_obj_set_style_text_align(meta_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(meta_label, LV_ALIGN_TOP_MID, 0, 112);

    char size_text[48];
    std::snprintf(size_text, sizeof(size_text), "%lu KB",
                  static_cast<unsigned long>((v->file_size + 1023u) / 1024u));
    lv_obj_t *size_label = make_label(card, size_text, kTextMuted);
    lv_obj_set_width(size_label, 260);
    lv_obj_set_style_text_align(size_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(size_label, LV_ALIGN_TOP_MID, 0, 152);
    lv_label_set_text(v->status, out_of_memory ? tr(lyra::i18n::StringId::FileMemoryError) : meta_text);
}

void viewer_action(lv_event_t *event)
{
    auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
    const auto action = lv_obj_get_user_data(lv_event_get_current_target_obj(event));
    switch (reinterpret_cast<uintptr_t>(action)) {
        case 0: navigate_back(s_file_back_view); return;
        case 1:
            if (v->font_size) --v->font_size;
            reader_style(v);
            break;
        case 2:
            if (v->font_size < 1) ++v->font_size;
            reader_style(v);
            break;
        case 3:
            v->dark = !v->dark;
            reader_style(v);
            break;
        case 4: show_bookmark_menu(v); break;
        case 5: text_page_scroll(v, -1); break;
        case 6: text_page_scroll(v, 1); break;
        case 7: text_previous(v); break;
        case 8: text_next(v); break;
    }
}

void control(Viewer *v, int x, int y, int width, const char *text, unsigned action)
{
    lv_obj_t *button = viewer_box(v->root, x, y, width, 42, lv_color_hex(0x202020));
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(button, 4, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x404040), LV_STATE_PRESSED);
    lv_obj_t *label = make_label(button, text, lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    make_marquee(label, width - 8);
    lv_obj_center(label);
    lv_obj_set_user_data(button, reinterpret_cast<void *>(uintptr_t(action)));
    lv_obj_add_event_cb(button, viewer_action, LV_EVENT_CLICKED, v);
}
} // namespace

static Viewer *s_active_viewer = nullptr;

bool file_viewer_has_overlay()
{
    return s_active_viewer && s_active_viewer->bookmark_menu != nullptr;
}

bool file_viewer_close_overlay()
{
    if (!s_active_viewer || !s_active_viewer->bookmark_menu) return false;
    close_bookmark_menu(s_active_viewer);
    return true;
}

void flush_denver_bookmarks()
{
    if (s_active_viewer && s_active_viewer->is_text && s_active_viewer->file_size > 0 &&
        s_active_viewer->body && !s_active_viewer->bookmark_removed) {
        store_bookmark(s_active_viewer, false);
    }
    if (s_denver_bookmarks_dirty) {
        persist_bookmarks();
    }
}

bool file_viewer_handle_swipe(int direction)
{
    if (!s_active_viewer) return false;
    Viewer *v = s_active_viewer;
    if (direction == 0 || direction == 2) {
        text_page_scroll(v, 1);
        return true;
    } else if (direction == 1 || direction == 3) {
        text_page_scroll(v, -1);
        return true;
    }
    return false;
}

void render_file_viewer()
{
    auto *v = static_cast<Viewer *>(lv_malloc_zeroed(sizeof(Viewer)));
    if (!v) {
        show_notice(tr(lyra::i18n::StringId::FilePath), tr(lyra::i18n::StringId::FileMemoryError));
        return;
    }
    s_active_viewer = v;
    copy_ui_text(v->path, sizeof(v->path), s_file_path);
    v->is_text = true;
    v->root = viewer_box(s_screen, 0, 0, kScreenWidth, kScreenHeight, lv_color_hex(0));
    lv_obj_add_flag(v->root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(v->root, [](lv_event_t *event) {
        auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
        if (s_active_viewer == v) s_active_viewer = nullptr;
        if (v->body) {
            if (v->file_size > 0 && !v->bookmark_removed) {
                store_bookmark(v, false);
            }
            lv_obj_remove_event_cb_with_user_data(v->body, nullptr, v);
            v->body = nullptr;
        }
        close_bookmark_menu(v);
        release(v);
    }, LV_EVENT_DELETE, v);
    v->body = viewer_box(v->root, 0, 72, 320, 356, lv_color_hex(0));
    lv_obj_add_flag(v->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(v->body, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(v->body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(v->body, LV_SCROLLBAR_MODE_AUTO);
    v->status = make_label(v->root, "", lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(v->status, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(v->status, 8, 49);
    lv_obj_set_width(v->status, 304);
    lv_label_set_long_mode(v->status, LV_LABEL_LONG_MODE_DOTS);
    control(v, 4, 4, 48, LV_SYMBOL_LEFT, 0);
    control(v, 56, 4, 44, "A-", 1);
    control(v, 104, 4, 44, "A+", 2);
    control(v, 152, 4, 60, "B/W", 3);
    control(v, 216, 4, 100, tr(lyra::i18n::StringId::ReaderBookmark), 4);
    control(v, 4, 434, 74, LV_SYMBOL_PREV, 7);
    control(v, 82, 434, 74, LV_SYMBOL_UP, 5);
    control(v, 160, 434, 74, LV_SYMBOL_DOWN, 6);
    control(v, 238, 434, 78, LV_SYMBOL_NEXT, 8);
    v->label = make_label(v->body, "", lv_color_hex(0));
    lv_obj_set_pos(v->label, 10, 0);
    lv_obj_set_width(v->label, 300);
    lv_label_set_long_mode(v->label, LV_LABEL_LONG_MODE_WRAP);
    // Snap manual touch drags to whole lines when scrolling ends so no letter is cut.
    lv_obj_add_event_cb(v->body, [](lv_event_t *event) {
        auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
        const int32_t cur = lv_obj_get_scroll_y(v->body);
        const int32_t snapped = snap_scroll_to_line(v, cur);
        if (snapped != cur) lv_obj_scroll_to_y(v->body, snapped, LV_ANIM_OFF);
    }, LV_EVENT_SCROLL_END, v);
    Bookmark mark;
    const bool saved = read_bookmark(v, &mark);
    if (saved) { v->font_size = mark.font; v->dark = mark.dark != 0; }
    text_page(v, saved ? mark.offset : 0, saved ? mark.scroll : 0);
}
#else
namespace {
constexpr size_t kTextPageBytes = 2048;
constexpr uint16_t kImageViewHeight = 408;
constexpr uint32_t kNativeZoom = 65536;
constexpr int64_t kDetailDelayUs = 50000;
constexpr uint16_t kDetailPatchSize = 512;
char s_file_path[lyra::media::kMaxPath];
lyra::media::FileKind s_file_kind;
View s_file_back_view = View::Folders;
std::atomic<bool> s_image_busy{false};

class FileAccess {
public:
    FileAccess() : ready(lyra::media::begin_file_access()) {}
    ~FileAccess() { if (ready) lyra::media::end_file_access(); }
    bool ready;
};

struct Viewer {
    std::atomic<unsigned> references{1};
    std::atomic<bool> complete{false};
    std::atomic<bool> cancelled{false};
    std::atomic<uint32_t> revision{0};
    char path[lyra::media::kMaxPath]{};
    lv_obj_t *root{}, *body{}, *label{}, *image{}, *detail{}, *canvas{}, *status{}, *bookmark_menu{};
    lv_point_t drag_point{};
    bool dragging{};
    lv_timer_t *timer{};
    uint16_t *pixels{}, *detail_pixels{}, *work_pixels{};
    lv_image_dsc_t descriptor{}, detail_descriptor{};
    lyra::media::ImageFileInfo file_info{};
    lyra::media::ImageViewport work_view{};
    lyra::media::ImageViewport detail_view{};
    uint32_t work_revision{}, applied_revision{};
    uint32_t zoom{kNativeZoom}, fit_zoom{kNativeZoom};
    int64_t changed_at_us{};
    uint16_t preview_width{}, preview_height{};
    char text[kTextPageBytes + 1]{};
    uint32_t offset{}, next_offset{}, file_size{};
    uint32_t previous_offsets[32]{};
    unsigned previous_count{};
    uint8_t font_size{};
    bool dark{}, is_text{}, loaded{}, decoding_started{}, work_initial{}, work_ok{}, changing_scale{};
};

// Viewer surfaces deliberately bypass theme decorations so the reader always
// has the requested black/white contrast and images have a neutral surround.
lv_obj_t *viewer_box(lv_obj_t *parent, int x, int y, int width, int height, lv_color_t color)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, width, height);
    lv_obj_set_style_bg_color(box, color, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

void release(Viewer *v)
{
    if (v->references.fetch_sub(1) == 1) {
        heap_caps_free(v->pixels);
        heap_caps_free(v->detail_pixels);
        heap_caps_free(v->work_pixels);
        delete v;
    }
}

void image_task(void *argument)
{
    auto *v = static_cast<Viewer *>(argument);
    const lyra::media::ImageReadControl control{&v->cancelled, &v->revision, v->work_revision};
    const bool access = lyra::media::begin_file_access();
    bool ok = access && !control.cancelled();
    if (ok && v->work_initial) {
        ok = lyra::media::image_file_info(v->path, &v->file_info, control);
        if (ok) {
            v->fit_zoom = std::max<uint32_t>(1, std::min<uint64_t>(
                uint64_t(kScreenWidth) * kNativeZoom / v->file_info.width,
                uint64_t(kImageViewHeight) * kNativeZoom / v->file_info.height));
            v->preview_width = std::max<uint64_t>(1,
                uint64_t(v->file_info.width) * v->fit_zoom / kNativeZoom);
            v->preview_height = std::max<uint64_t>(1,
                uint64_t(v->file_info.height) * v->fit_zoom / kNativeZoom);
            v->work_view = {v->preview_width, v->preview_height, 0, 0,
                            v->preview_width, v->preview_height};
        }
    }
    if (ok) {
        v->work_pixels = static_cast<uint16_t *>(heap_caps_malloc(
            size_t(v->work_view.width) * v->work_view.height * 2,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        ok = v->work_pixels && lyra::media::decode_image_file_viewport(v->path,
            v->file_info, v->work_view, v->work_pixels, control);
    }
    if (access) lyra::media::end_file_access();
    v->work_ok = ok;
    v->complete.store(true, std::memory_order_release);
    s_image_busy.store(false);
    release(v);
    vTaskDelete(nullptr);
}

struct Bookmark {
    uint32_t magic = 0x4C594231;
    uint32_t offset{}, scroll{};
    uint8_t font{}, dark{};
    uint8_t reserved[2]{};
    char path[lyra::media::kMaxPath]{};
};

void bookmark_path(const Viewer *v, char *out, size_t capacity)
{
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(v->path); *p; ++p)
        hash = (hash ^ *p) * 1099511628211ULL;
    std::snprintf(out, capacity, "/sdcard/.lyra/bookmarks/%08lx%08lx.bin",
        static_cast<unsigned long>(hash >> 32), static_cast<unsigned long>(hash & 0xFFFFFFFFu));
}

bool read_bookmark(Viewer *v, Bookmark *mark)
{
    FileAccess access;
    if (!access.ready) return false;
    char path[100], backup[108];
    bookmark_path(v, path, sizeof(path));
    std::snprintf(backup, sizeof(backup), "%s.bak", path);
    for (const char *candidate : {path, backup}) {
        FILE *file = lyra::sd::open(candidate, "rb", lyra::sd::Client::Filesystem);
        if (!file) continue;
        const bool ok = lyra::sd::read_exact(file, mark, sizeof(*mark), lyra::sd::Client::Filesystem);
        lyra::sd::close(file, lyra::sd::Client::Filesystem);
        if (ok && mark->magic == 0x4C594231 &&
            std::memcmp(mark->path, v->path, sizeof(mark->path)) == 0 &&
            mark->font < 3 && mark->dark < 2) return true;
    }
    return false;
}

const lv_font_t *reader_font(unsigned size)
{
    static lv_font_t medium = lv_font_montserrat_16;
    static lv_font_t large = lv_font_montserrat_28;
    medium.fallback = lyra::font::ui();
    large.fallback = lyra::font::ui();
    return size == 0 ? lyra::font::ui() : size == 1 ? &medium : &large;
}

int32_t reader_line_height(Viewer *v)
{
    const lv_font_t *font = reader_font(v->font_size);
    const int32_t lh = lv_font_get_line_height(font) +
                       lv_obj_get_style_text_line_space(v->label, LV_PART_MAIN);
    return lh > 0 ? lh : 16;
}

int32_t reader_page_height(Viewer *v)
{
    const int32_t lh = reader_line_height(v);
    const int32_t lines = std::max<int32_t>(1, 356 / lh);
    return lines * lh;
}

int32_t snap_scroll_to_line(Viewer *v, int32_t y)
{
    const int32_t lh = reader_line_height(v);
    if (y <= 0) return 0;
    const int32_t max_scroll = std::max<int32_t>(0,
        lv_obj_get_scroll_bottom(v->body) + lv_obj_get_scroll_y(v->body));
    int32_t snapped = ((y + lh / 2) / lh) * lh;
    if (snapped > max_scroll) snapped = (max_scroll / lh) * lh;
    return std::max<int32_t>(0, snapped);
}

void reader_style(Viewer *v)
{
    const lv_color_t bg = lv_color_hex(v->dark ? 0 : 0xFFFFFF);
    const lv_color_t fg = lv_color_hex(v->dark ? 0xFFFFFF : 0);
    lv_obj_set_style_bg_color(v->root, bg, 0);
    lv_obj_set_style_bg_color(v->body, bg, 0);
    lv_obj_set_style_text_color(v->label, fg, 0);
    lv_obj_set_style_text_font(v->label, reader_font(v->font_size), 0);
    lv_obj_set_style_text_color(v->status, fg, 0);
    // Size the reading viewport to an exact multiple of line_height so no letter
    // at the top or bottom edge is ever sliced in half.
    const int32_t page_h = reader_page_height(v);
    const int32_t top_y = 72 + (356 - page_h) / 2;
    lv_obj_set_pos(v->body, 0, top_y);
    lv_obj_set_size(v->body, 320, page_h);
    lv_obj_set_pos(v->label, 10, 0);
    lv_obj_update_layout(v->body);
    const int32_t cur_y = lv_obj_get_scroll_y(v->body);
    lv_obj_scroll_to_y(v->body, snap_scroll_to_line(v, cur_y), LV_ANIM_OFF);
}

bool text_page(Viewer *v, uint32_t offset, uint32_t scroll = 0)
{
    FileAccess access;
    if (!access.ready) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::NoMicroSdCard)); return false; }
    FILE *file = lyra::sd::open(v->path, "rb", lyra::sd::Client::Filesystem);
    if (!file) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileOpenFailed)); return false; }
    if (lyra::sd::seek(file, 0, SEEK_END, lyra::sd::Client::Filesystem) != 0) {
        lyra::sd::close(file, lyra::sd::Client::Filesystem); return false;
    }
    const long length = std::ftell(file);
    if (length < 0) { lyra::sd::close(file, lyra::sd::Client::Filesystem); return false; }
    v->file_size = length;
    if (offset >= v->file_size) offset = 0;
    if (lyra::sd::seek(file, offset, SEEK_SET, lyra::sd::Client::Filesystem) != 0) {
        lyra::sd::close(file, lyra::sd::Client::Filesystem); return false;
    }
    size_t count = lyra::sd::read(file, v->text, kTextPageBytes, lyra::sd::Client::Filesystem);
    const bool failed = std::ferror(file) != 0;
    lyra::sd::close(file, lyra::sd::Client::Filesystem);
    if (failed) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileReadFailed)); return false; }
    // Never split a UTF-8 character between pages. At an arbitrary restored
    // offset (e.g. a changed file), discard leading continuation bytes.
    size_t start = 0;
    while (start < count && (uint8_t(v->text[start]) & 0xC0) == 0x80) ++start;
    if (offset + count < v->file_size) {
        size_t last = count;
        while (last > start && (uint8_t(v->text[last - 1]) & 0xC0) == 0x80) --last;
        if (last > start) {
            --last;
            const uint8_t lead = v->text[last];
            const unsigned needed = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
            if (count - last < needed) count = last;
        }
        // Prefer breaking a chunk on whitespace/newline so words are not split across pages.
        const size_t min_break = count > start + 64 ? count - 48 : start;
        for (size_t b = count; b > min_break; --b) {
            const char ch = v->text[b - 1];
            if (ch == '\n' || ch == ' ' || ch == '\t') {
                count = b;
                break;
            }
        }
    }
    v->offset = offset + start;
    v->next_offset = offset + count;
    std::memmove(v->text, v->text + start, count - start);
    count -= start;
    if (v->offset == 0 && count >= 3 && uint8_t(v->text[0]) == 0xEF &&
        uint8_t(v->text[1]) == 0xBB && uint8_t(v->text[2]) == 0xBF) {
        std::memmove(v->text, v->text + 3, count - 3); count -= 3;
    }
    for (size_t i = 0; i < count; ++i) {
        if (v->text[i] == '\r') v->text[i] = ' ';
        if (v->text[i] == '\t') v->text[i] = ' ';
        if (!v->text[i]) v->text[i] = ' ';
    }
    v->text[count] = '\0';
    lv_label_set_text(v->label, count ? v->text : tr(lyra::i18n::StringId::ReaderEmptyFile));
    char position[96];
    std::snprintf(position, sizeof(position), "%lu / %lu bytes",
        static_cast<unsigned long>(v->offset), static_cast<unsigned long>(v->file_size));
    lv_label_set_text(v->status, position);
    reader_style(v);
    lv_obj_scroll_to_y(v->body, snap_scroll_to_line(v, static_cast<int32_t>(scroll)), LV_ANIM_OFF);
    return true;
}

void text_next(Viewer *v);
void text_previous(Viewer *v, bool bottom = false);

void text_page_scroll(Viewer *v, int direction)
{
    const int32_t lh = reader_line_height(v);
    const int32_t page_h = reader_page_height(v);
    const int32_t cur = lv_obj_get_scroll_y(v->body);
    const int32_t rem_bottom = lv_obj_get_scroll_bottom(v->body);
    if (direction > 0) {
        if (rem_bottom <= lh / 2) {
            text_next(v);
            return;
        }
        int32_t next_y = ((cur + page_h) / lh) * lh;
        const int32_t max_y = cur + rem_bottom;
        if (next_y > max_y) next_y = max_y;
        // Snap down to whole line unless we are already at the very last line.
        if (next_y < max_y) next_y = (next_y / lh) * lh;
        else next_y = ((max_y + lh - 1) / lh) * lh;
        lv_obj_scroll_to_y(v->body, std::min(next_y, max_y), LV_ANIM_OFF);
    } else {
        if (cur <= lh / 2) {
            text_previous(v, true);
            return;
        }
        int32_t prev_y = cur - page_h;
        if (prev_y < 0) prev_y = 0;
        else prev_y = (prev_y / lh) * lh;
        lv_obj_scroll_to_y(v->body, prev_y, LV_ANIM_OFF);
    }
}

void text_next(Viewer *v)
{
    if (v->next_offset >= v->file_size) return;
    const uint32_t previous = v->offset;
    if (text_page(v, v->next_offset)) {
        if (v->previous_count == 32) {
            std::memmove(v->previous_offsets, v->previous_offsets + 1, 31 * sizeof(uint32_t));
            --v->previous_count;
        }
        v->previous_offsets[v->previous_count++] = previous;
    }
}

void text_previous(Viewer *v, bool bottom = false)
{
    if (!v->offset) return;
    const uint32_t offset = v->previous_count ? v->previous_offsets[v->previous_count - 1] :
        (v->offset > kTextPageBytes ? v->offset - kTextPageBytes : 0);
    if (text_page(v, offset)) {
        if (v->previous_count) --v->previous_count;
        if (bottom) lv_obj_scroll_to_y(v->body, std::max<int32_t>(0,
            lv_obj_get_scroll_bottom(v->body) + lv_obj_get_scroll_y(v->body)), LV_ANIM_OFF);
    }
}

void save_bookmark(Viewer *v)
{
    FileAccess access;
    if (!access.ready) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::NoMicroSdCard)); return; }
    Bookmark mark;
    mark.offset = v->offset;
    mark.scroll = std::max<int32_t>(0, lv_obj_get_scroll_y(v->body));
    mark.font = v->font_size;
    mark.dark = v->dark;
    copy_ui_text(mark.path, sizeof(mark.path), v->path);
    char path[100], temp[108], backup[108];
    bookmark_path(v, path, sizeof(path));
    std::snprintf(temp, sizeof(temp), "%s.tmp", path);
    std::snprintf(backup, sizeof(backup), "%s.bak", path);
    bool ok = lyra::sd::acquire(lyra::sd::Client::Filesystem);
    if (ok) {
        struct stat info{};
        ok = (stat("/sdcard/.lyra", &info) == 0 && S_ISDIR(info.st_mode)) ||
             mkdir("/sdcard/.lyra", 0775) == 0;
        ok = ok && ((stat("/sdcard/.lyra/bookmarks", &info) == 0 && S_ISDIR(info.st_mode)) ||
             mkdir("/sdcard/.lyra/bookmarks", 0775) == 0);
        lyra::sd::release(lyra::sd::Client::Filesystem);
    }
    FILE *file = ok ? lyra::sd::open(temp, "wb", lyra::sd::Client::Filesystem) : nullptr;
    ok = file && lyra::sd::write_exact(file, &mark, sizeof(mark), lyra::sd::Client::Filesystem);
    if (file) {
        if (lyra::sd::acquire(lyra::sd::Client::Filesystem)) {
            ok = ok && std::fflush(file) == 0 && fsync(fileno(file)) == 0;
            lyra::sd::release(lyra::sd::Client::Filesystem);
        } else ok = false;
        ok = lyra::sd::close(file, lyra::sd::Client::Filesystem) == 0 && ok;
    }
    if (ok) {
        lyra::sd::remove(backup, lyra::sd::Client::Filesystem);
        struct stat info{};
        if (stat(path, &info) == 0)
            ok = lyra::sd::rename(path, backup, lyra::sd::Client::Filesystem) == 0;
        if (ok) {
            ok = lyra::sd::rename(temp, path, lyra::sd::Client::Filesystem) == 0;
            if (!ok) lyra::sd::rename(backup, path, lyra::sd::Client::Filesystem);
        }
        if (ok) lyra::sd::remove(backup, lyra::sd::Client::Filesystem);
    }
    if (!ok) lyra::sd::remove(temp, lyra::sd::Client::Filesystem);
    lv_label_set_text(v->status, ok ? tr(lyra::i18n::StringId::ReaderBookmarkSaved) : tr(lyra::i18n::StringId::ReaderBookmarkFailed));
}

void close_bookmark_menu(Viewer *v)
{
    if (!v->bookmark_menu) return;
    lv_obj_t *menu = v->bookmark_menu;
    v->bookmark_menu = nullptr;
    lv_obj_delete(menu);
}

void remove_bookmark(Viewer *v)
{
    FileAccess access;
    if (!access.ready) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::NoMicroSdCard)); return; }
    char path[100], backup[108], temp[108];
    bookmark_path(v, path, sizeof(path));
    std::snprintf(backup, sizeof(backup), "%s.bak", path);
    std::snprintf(temp, sizeof(temp), "%s.tmp", path);
    // Remove the recovery copy first so a deleted bookmark cannot reappear.
    const auto remove_if_present = [](const char *file) {
        errno = 0;
        return lyra::sd::remove(file, lyra::sd::Client::Filesystem) == 0 || errno == ENOENT;
    };
    const bool ok = remove_if_present(backup) && remove_if_present(path) && remove_if_present(temp);
    lv_label_set_text(v->status, tr(ok ? lyra::i18n::StringId::ReaderBookmarkRemoved :
                                      lyra::i18n::StringId::ReaderBookmarkRemoveFailed));
}

void show_bookmark_menu(Viewer *v)
{
    close_bookmark_menu(v);
    Bookmark mark;
    const bool saved = read_bookmark(v, &mark);
    v->bookmark_menu = viewer_box(v->root, 0, 0, 320, 480, lv_color_hex(0));
    lv_obj_add_flag(v->bookmark_menu, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *title = make_label(v->bookmark_menu, tr(lyra::i18n::StringId::ReaderBookmark), lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(title, 20, 105);
    const lyra::i18n::StringId labels[] = {lyra::i18n::StringId::SaveKey,
        lyra::i18n::StringId::ReaderBookmarkJump, lyra::i18n::StringId::Remove};
    for (unsigned action = 0; action < 4; ++action) {
        lv_obj_t *button = viewer_box(v->bookmark_menu, action == 3 ? 264 : 20,
            action == 3 ? 96 : 150 + action * 58, action == 3 ? 40 : 280, 46,
            lv_color_hex(0x202020));
        lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x404040), LV_STATE_PRESSED);
        lv_obj_t *label = make_label(button, action == 3 ? LV_SYMBOL_CLOSE : tr(labels[action]), lv_color_hex(0xFFFFFF));
        lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
        make_marquee(label, action == 3 ? 32 : 260);
        lv_obj_center(label);
        if (!saved && (action == 1 || action == 2)) {
            lv_obj_add_state(button, LV_STATE_DISABLED);
            lv_obj_set_style_text_opa(label, LV_OPA_40, 0);
        }
        lv_obj_set_user_data(button, reinterpret_cast<void *>(uintptr_t(action)));
        lv_obj_add_event_cb(button, [](lv_event_t *event) {
            auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
            const unsigned action = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_current_target_obj(event)));
            close_bookmark_menu(v);
            if (action == 0) save_bookmark(v);
            else if (action == 1) {
                Bookmark mark;
                if (read_bookmark(v, &mark)) {
                    v->font_size = mark.font;
                    v->dark = mark.dark;
                    if (text_page(v, mark.offset, mark.scroll)) v->previous_count = 0;
                } else lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileReadFailed));
            } else if (action == 2) remove_bookmark(v);
        }, LV_EVENT_CLICKED, v);
    }
}

uint32_t scaled_dimension(uint32_t source, uint32_t zoom)
{
    return std::max<uint64_t>(1, uint64_t(source) * zoom / kNativeZoom);
}

bool image_view_contains(const lyra::media::ImageViewport &patch, uint32_t x, uint32_t y)
{
    return patch.width && patch.height && x >= patch.x && y >= patch.y &&
        uint64_t(x) + kScreenWidth <= uint64_t(patch.x) + patch.width &&
        uint64_t(y) + kImageViewHeight <= uint64_t(patch.y) + patch.height;
}

lyra::media::ImageViewport image_detail_view(Viewer *v)
{
    const uint32_t width = scaled_dimension(v->file_info.width, v->zoom);
    const uint32_t height = scaled_dimension(v->file_info.height, v->zoom);
    const uint32_t x = std::max<int32_t>(0, lv_obj_get_scroll_x(v->body));
    const uint32_t y = std::max<int32_t>(0, lv_obj_get_scroll_y(v->body));
    const uint16_t patch_width = std::min<uint32_t>(kDetailPatchSize, std::max<uint32_t>(kScreenWidth, width));
    const uint16_t patch_height = std::min<uint32_t>(kDetailPatchSize, std::max<uint32_t>(kImageViewHeight, height));
    const uint32_t patch_x = std::min<uint32_t>(
        x > (patch_width - kScreenWidth) / 2 ? x - (patch_width - kScreenWidth) / 2 : 0,
        width > patch_width ? width - patch_width : 0);
    const uint32_t patch_y = std::min<uint32_t>(
        y > (patch_height - kImageViewHeight) / 2 ? y - (patch_height - kImageViewHeight) / 2 : 0,
        height > patch_height ? height - patch_height : 0);
    return {width, height, patch_x, patch_y, patch_width, patch_height};
}

void request_image_detail(Viewer *v)
{
    if (!v->loaded || v->changing_scale) return;
    const uint32_t x = std::max<int32_t>(0, lv_obj_get_scroll_x(v->body));
    const uint32_t y = std::max<int32_t>(0, lv_obj_get_scroll_y(v->body));
    if (v->detail && !lv_obj_has_flag(v->detail, LV_OBJ_FLAG_HIDDEN) &&
        image_view_contains(v->detail_view, x, y)) {
        // A completed patch already covers the screen. Cancel any pending
        // request for an area the user has panned away from.
        if (v->revision.load() != v->applied_revision) {
            v->applied_revision = v->revision.fetch_add(1) + 1;
        }
        return;
    }
    if (v->decoding_started && v->revision.load() == v->work_revision &&
        image_view_contains(v->work_view, x, y)) return;
    v->revision.fetch_add(1);
    v->changed_at_us = esp_timer_get_time();
}

void image_scale(Viewer *v, uint32_t zoom, bool centre = false)
{
    if (!v->loaded) return;
    const uint32_t old_w = scaled_dimension(v->file_info.width, v->zoom);
    const uint32_t old_h = scaled_dimension(v->file_info.height, v->zoom);
    const auto anchor = [](uint32_t dimension, int scroll, int extent) -> int64_t {
        const int offset = dimension < unsigned(extent) ? (extent - dimension) / 2 : 0;
        return std::clamp<int64_t>((int64_t(scroll) + extent / 2 - offset) * kNativeZoom /
            dimension, 0, kNativeZoom);
    };
    const int64_t ax = centre ? kNativeZoom / 2 :
        anchor(old_w, lv_obj_get_scroll_x(v->body), kScreenWidth);
    const int64_t ay = centre ? kNativeZoom / 2 :
        anchor(old_h, lv_obj_get_scroll_y(v->body), kImageViewHeight);
    v->changing_scale = true;
    v->zoom = zoom;
    const int width = scaled_dimension(v->file_info.width, zoom);
    const int height = scaled_dimension(v->file_info.height, zoom);
    // The preview stretches immediately. A viewport patch from the original
    // file replaces its visible pixels once the requested decode completes.
    if (v->detail) lv_obj_add_flag(v->detail, LV_OBJ_FLAG_HIDDEN);
    v->detail_view = {};
    lv_obj_set_size(v->canvas, std::max(kScreenWidth, width), std::max<int>(kImageViewHeight, height));
    lv_obj_set_size(v->image, width, height);
    lv_image_set_inner_align(v->image, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_center(v->image);
    lv_obj_update_layout(v->body);
    const int x = std::clamp<int64_t>(ax * width / kNativeZoom - kScreenWidth / 2,
        0, std::max(0, width - kScreenWidth));
    const int y = std::clamp<int64_t>(ay * height / kNativeZoom - kImageViewHeight / 2,
        0, std::max<int>(0, height - kImageViewHeight));
    lv_obj_scroll_to(v->body, x, y, LV_ANIM_OFF);
    v->changing_scale = false;
    request_image_detail(v);
}

void viewer_action(lv_event_t *event)
{
    auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
    const auto action = lv_obj_get_user_data(lv_event_get_current_target_obj(event));
    switch (reinterpret_cast<uintptr_t>(action)) {
        case 0: navigate_back(s_file_back_view); return;
        case 1:
            if (v->is_text) { if (v->font_size) --v->font_size; reader_style(v); }
            else image_scale(v, std::max(std::min(v->fit_zoom, kNativeZoom), v->zoom / 2));
            break;
        case 2:
            if (v->is_text) { if (v->font_size < 2) ++v->font_size; reader_style(v); }
            else image_scale(v, std::min(std::max(v->fit_zoom, kNativeZoom * 4), v->zoom * 2));
            break;
        case 3:
            if (v->is_text) { v->dark = !v->dark; reader_style(v); }
            else image_scale(v, v->fit_zoom, true);
            break;
        case 4: show_bookmark_menu(v); break;
        case 5:
            if (lv_obj_get_scroll_y(v->body) <= 0) text_previous(v, true);
            else lv_obj_scroll_by(v->body, 0, 280, LV_ANIM_OFF);
            break;
        case 6:
            if (lv_obj_get_scroll_bottom(v->body) <= 0) text_next(v);
            else lv_obj_scroll_by(v->body, 0, -280, LV_ANIM_OFF);
            break;
        case 7: text_previous(v); break;
        case 8: text_next(v); break;
        case 9: image_scale(v, kNativeZoom); break;
    }
}

void control(Viewer *v, int x, int y, int width, const char *text, unsigned action)
{
    lv_obj_t *button = viewer_box(v->root, x, y, width, 42, lv_color_hex(0x202020));
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(button, 4, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x404040), LV_STATE_PRESSED);
    lv_obj_t *label = make_label(button, text, lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    make_marquee(label, width - 8);
    lv_obj_center(label);
    lv_obj_set_user_data(button, reinterpret_cast<void *>(uintptr_t(action)));
    lv_obj_add_event_cb(button, viewer_action, LV_EVENT_CLICKED, v);
}

void image_descriptor(lv_image_dsc_t *descriptor, uint16_t *pixels, unsigned width, unsigned height)
{
    *descriptor = {};
    descriptor->header.magic = LV_IMAGE_HEADER_MAGIC;
    descriptor->header.cf = LV_COLOR_FORMAT_RGB565;
    descriptor->header.w = width;
    descriptor->header.h = height;
    descriptor->header.stride = width * 2;
    descriptor->data_size = width * height * 2;
    descriptor->data = reinterpret_cast<const uint8_t *>(pixels);
}

void start_image_task(Viewer *v)
{
    if (s_image_busy.exchange(true)) return;
    v->decoding_started = true;
    v->complete.store(false);
    v->work_initial = !v->loaded;
    v->work_revision = v->revision.load();
    if (v->loaded) {
        v->work_view = image_detail_view(v);
    }
    v->references.fetch_add(1);
    if (xTaskCreatePinnedToCore(image_task, "file_image", 24 * 1024, v, 1, nullptr, 1) != pdPASS) {
        s_image_busy.store(false);
        release(v);
        v->work_ok = false;
        v->complete.store(true);
    }
}

void image_poll(lv_timer_t *timer)
{
    auto *v = static_cast<Viewer *>(lv_timer_get_user_data(timer));
    if (v->decoding_started) {
        if (!v->complete.load(std::memory_order_acquire)) return;
        v->decoding_started = false;
        const bool current = v->revision.load() == v->work_revision;
        if (current && v->work_ok) {
            if (v->work_initial) {
                v->pixels = v->work_pixels;
                v->work_pixels = nullptr;
                v->loaded = true;
                image_descriptor(&v->descriptor, v->pixels, v->preview_width, v->preview_height);
                v->canvas = viewer_box(v->body, 0, 0, kScreenWidth, kImageViewHeight, lv_color_hex(0));
                lv_obj_clear_flag(v->canvas, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_clear_flag(v->canvas, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_add_flag(v->canvas, LV_OBJ_FLAG_SCROLL_CHAIN);
                v->image = lv_image_create(v->canvas);
                lv_image_set_src(v->image, &v->descriptor);
                v->zoom = v->fit_zoom;
                image_scale(v, v->fit_zoom, true);
                // The preview already contains the fit view's original pixels.
                v->applied_revision = v->revision.load();
            } else {
                if (v->detail) lv_image_cache_drop(&v->detail_descriptor);
                heap_caps_free(v->detail_pixels);
                v->detail_pixels = v->work_pixels;
                v->work_pixels = nullptr;
                v->detail_view = v->work_view;
                image_descriptor(&v->detail_descriptor, v->detail_pixels,
                    v->detail_view.width, v->detail_view.height);
                if (!v->detail) v->detail = lv_image_create(v->canvas);
                lv_image_set_src(v->detail, &v->detail_descriptor);
                lv_obj_set_pos(v->detail, v->work_view.x, v->work_view.y);
                lv_obj_remove_flag(v->detail, LV_OBJ_FLAG_HIDDEN);
                v->applied_revision = v->work_revision;
            }
            lv_label_set_text(v->status, tr(lyra::i18n::StringId::ImagePanHint));
        } else if (current) {
            lv_label_set_text(v->status, tr(lyra::i18n::StringId::ImageDecodeFailed));
            v->applied_revision = v->work_revision;
            if (v->work_initial) {
                heap_caps_free(v->work_pixels); v->work_pixels = nullptr;
                v->timer = nullptr;
                lv_timer_delete(timer);
                return;
            }
        }
        heap_caps_free(v->work_pixels); v->work_pixels = nullptr;
    }
    if (!v->loaded || (v->revision.load() != v->applied_revision &&
        esp_timer_get_time() - v->changed_at_us >= kDetailDelayUs)) {
        // Requests coalesce until scrolling settles. Superseded work observes
        // revision changes in row loops and input callbacks and exits early.
        lv_label_set_text(v->status, tr(lyra::i18n::StringId::ImageLoading));
        start_image_task(v);
    }
}
} // namespace

void render_file_viewer()
{
    auto *v = new (std::nothrow) Viewer;
    if (!v) { show_notice(tr(lyra::i18n::StringId::FilePath), tr(lyra::i18n::StringId::FileMemoryError)); return; }
    copy_ui_text(v->path, sizeof(v->path), s_file_path);
    v->is_text = s_file_kind == lyra::media::FileKind::Text;
    v->root = viewer_box(s_screen, 0, 0, kScreenWidth, kScreenHeight, lv_color_hex(0));
    lv_obj_add_flag(v->root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(v->root, [](lv_event_t *event) {
        auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
        v->cancelled.store(true);
        if (v->timer) lv_timer_delete(v->timer);
        if (v->image) lv_image_cache_drop(&v->descriptor);
        if (v->detail) lv_image_cache_drop(&v->detail_descriptor);
        close_bookmark_menu(v);
        release(v);
    }, LV_EVENT_DELETE, v);
    v->body = viewer_box(v->root, 0, 72, 320, v->is_text ? 356 : kImageViewHeight, lv_color_hex(0));
    lv_obj_add_flag(v->body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(v->body, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(v->body, v->is_text ? LV_DIR_VER : LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(v->body, LV_SCROLLBAR_MODE_AUTO);
    v->status = make_label(v->root, v->is_text ? "" : tr(lyra::i18n::StringId::ImageLoading), lv_color_hex(0xFFFFFF));
    lv_obj_set_style_text_color(v->status, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(v->status, 8, 49);
    lv_obj_set_width(v->status, 304);
    lv_label_set_long_mode(v->status, LV_LABEL_LONG_MODE_DOTS);
    control(v, 4, 4, 48, LV_SYMBOL_LEFT, 0);
    control(v, 56, 4, 44, v->is_text ? "A-" : "-", 1);
    control(v, 104, 4, 44, v->is_text ? "A+" : "+", 2);
    control(v, 152, 4, 60, v->is_text ? "B/W" : tr(lyra::i18n::StringId::ImageFit), 3);
    if (v->is_text) {
        control(v, 216, 4, 100, tr(lyra::i18n::StringId::ReaderBookmark), 4);
        control(v, 4, 434, 74, LV_SYMBOL_PREV, 7);
        control(v, 82, 434, 74, LV_SYMBOL_UP, 5);
        control(v, 160, 434, 74, LV_SYMBOL_DOWN, 6);
        control(v, 238, 434, 78, LV_SYMBOL_NEXT, 8);
        v->label = make_label(v->body, "", lv_color_hex(0));
        lv_obj_set_pos(v->label, 10, 0);
        lv_obj_set_width(v->label, 300);
        lv_label_set_long_mode(v->label, LV_LABEL_LONG_MODE_WRAP);
        // Snap manual touch drags to whole lines when scrolling ends so no letter is cut.
        lv_obj_add_event_cb(v->body, [](lv_event_t *event) {
            auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
            const int32_t cur = lv_obj_get_scroll_y(v->body);
            const int32_t snapped = snap_scroll_to_line(v, cur);
            if (snapped != cur) lv_obj_scroll_to_y(v->body, snapped, LV_ANIM_OFF);
        }, LV_EVENT_SCROLL_END, v);
        Bookmark mark;
        const bool saved = read_bookmark(v, &mark);
        if (saved) { v->font_size = mark.font; v->dark = mark.dark; }
        text_page(v, saved ? mark.offset : 0, saved ? mark.scroll : 0);
    } else {
        control(v, 216, 4, 100, "1:1", 9);
        lv_obj_add_event_cb(v->body, [](lv_event_t *event) {
            request_image_detail(static_cast<Viewer *>(lv_event_get_user_data(event)));
        }, LV_EVENT_SCROLL, v);
        // LVGL's default drag scroll selects one axis. Handle image drags
        // ourselves with both coordinates and leave programmatic scrolling enabled.
        lv_obj_clear_flag(v->body, LV_OBJ_FLAG_SCROLL_MOMENTUM);
        lv_obj_clear_flag(v->body, LV_OBJ_FLAG_SCROLL_ELASTIC);
        lv_obj_clear_flag(v->body, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_add_event_cb(v->body, [](lv_event_t *event) {
            auto *v = static_cast<Viewer *>(lv_event_get_user_data(event));
            const lv_event_code_t code = lv_event_get_code(event);
            if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                v->dragging = false;
                return;
            }
            if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) return;
            lv_indev_t *indev = lv_indev_active();
            if (!indev || !v->loaded) return;
            lv_point_t point;
            lv_indev_get_point(indev, &point);
            if (code == LV_EVENT_PRESSED) { v->dragging = true; v->drag_point = point; return; }
            if (!v->dragging) return;
            const int dx = point.x - v->drag_point.x;
            const int dy = point.y - v->drag_point.y;
            v->drag_point = point;
            const int max_x = std::max<int>(0, int(scaled_dimension(v->file_info.width, v->zoom)) - int(kScreenWidth));
            const int max_y = std::max<int>(0, int(scaled_dimension(v->file_info.height, v->zoom)) - int(kImageViewHeight));
            lv_obj_scroll_to(v->body, std::clamp<int>(lv_obj_get_scroll_x(v->body) - dx, 0, max_x),
                std::clamp<int>(lv_obj_get_scroll_y(v->body) - dy, 0, max_y), LV_ANIM_OFF);
        }, LV_EVENT_ALL, v);
        v->timer = lv_timer_create(image_poll, 50, v);
        if (!v->timer) { lv_label_set_text(v->status, tr(lyra::i18n::StringId::FileMemoryError)); return; }
        start_image_task(v);
    }
}
bool file_viewer_handle_swipe(int) { return false; }
#endif

void open_document_file(const char *path, lyra::media::FileKind kind, View back_view)
{
    copy_ui_text(s_file_path, sizeof(s_file_path), path);
    s_file_kind = kind;
    s_file_back_view = back_view;
    if (back_view == View::Photos || back_view == View::Ebook) {
        release_app_file_scan(back_view);
    }
    navigate_to(View::FileViewer);
}

View file_viewer_back_view()
{
    return s_file_back_view;
}

#if !defined(LYRA_PLATFORM_DENVER)
bool file_viewer_has_overlay() { return false; }
bool file_viewer_close_overlay() { return false; }
#endif

namespace {
struct DocumentRowContext {
    lyra::media::FolderFile file;
    View back_view;
};
} // namespace

void make_document_row(lv_obj_t *parent, int y, const lyra::media::FolderFile &file,
                       View back_view)
{
    auto *context = static_cast<DocumentRowContext *>(lv_malloc(sizeof(DocumentRowContext)));
    if (!context) return;
    context->file = file;
    context->back_view = back_view;
    lv_obj_t *row = make_button(parent, 7, y, 306, 54, kSurface, 5, true);
    const char *name = std::strrchr(file.path, '/');
    lv_obj_t *icon = make_label(row, file.kind == lyra::media::FileKind::Image ?
        LV_SYMBOL_IMAGE : LV_SYMBOL_FILE, kAccent);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_t *label = make_label(row, name ? name + 1 : file.path, kTextPrimary);
    make_marquee(label, 250);
    if (back_view == View::Photos || back_view == View::Ebook) {
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 43, -9);
        char parent_path[lyra::media::kMaxPath];
        copy_ui_text(parent_path, sizeof(parent_path), file.path);
        char *slash = std::strrchr(parent_path, '/');
        if (slash && slash != parent_path) *slash = '\0';
        lv_obj_t *location = make_label(row, parent_path, kTextMuted);
        make_marquee(location, 250);
        lv_obj_align(location, LV_ALIGN_LEFT_MID, 43, 12);
    } else {
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 43, 0);
    }
    lv_obj_add_event_cb(row, [](lv_event_t *event) {
        auto *context = static_cast<DocumentRowContext *>(lv_event_get_user_data(event));
        if (context->file.kind == lyra::media::FileKind::Playlist) {
            open_folder_playlist(context->file.path);
        } else {
            open_document_file(context->file.path, context->file.kind, context->back_view);
        }
    }, LV_EVENT_CLICKED, context);
    lv_obj_add_event_cb(row, [](lv_event_t *event) {
        lv_free(lv_event_get_user_data(event));
    }, LV_EVENT_DELETE, context);
}
} // namespace lyra::gui::internal
