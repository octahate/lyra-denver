#include "denver_artwork.h"
#include "denver_board.h"
#include "denver_sd.h"
#include "lyra_denver_tags.h"
#include "lyra_denver_audio.h"
#include "lyra_media.h"
#include "src/libs/tjpgd/tjpgd.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include <algorithm>
#include <cstring>
#include <cstdio>

namespace lyra::gui::internal { extern bool s_denver_cover_enabled; }

namespace {
constexpr unsigned kMaxSide = 64;
constexpr unsigned kWorkspace = 4096;
struct Cover {
    JDEC jpeg;
    lv_image_dsc_t image;
    lv_obj_t *parent;
    char path[lyra::media::kMaxPath];
    lv_timer_t *timer;
    int file;
    int thumbnail;
    unsigned thumbnail_read;
    bool tried_cache;
    uint32_t offset, remaining, key;
    unsigned side;
    lv_obj_t *placeholder;
    unsigned x, y, rst, sequence, scaled_w, scaled_h;
    uint16_t *pixels;
    void *workspace;
};

size_t input(JDEC *jpeg, uint8_t *out, size_t count)
{
    auto &cover = *static_cast<Cover *>(jpeg->device);
    if (count > cover.remaining) count = cover.remaining;
    if (!count) return 0;
    if (out) {
        if (denver_sd_read(cover.file, out, count) != static_cast<int>(count)) return 0;
    } else if (denver_sd_seek(cover.file, cover.offset + count) != static_cast<int>(cover.offset + count)) {
        return 0;
    }
    cover.offset += count;
    cover.remaining -= count;
    return count;
}

int output(JDEC *jpeg, void *rgb, JRECT *rect)
{
    auto &cover = *static_cast<Cover *>(jpeg->device);
    const auto *src = static_cast<const uint8_t *>(rgb);
    const unsigned width = cover.image.header.w, height = cover.image.header.h;
    const unsigned stride = rect->right - rect->left + 1;
    // Sample the scaled MCU into the thumbnail without a second image buffer.
    for (unsigned y = (rect->top * height + cover.scaled_h - 1) / cover.scaled_h;
         y < height && y * cover.scaled_h / height <= rect->bottom; ++y) {
        const auto *row = src + 3 * (y * cover.scaled_h / height - rect->top) * stride;
        for (unsigned x = (rect->left * width + cover.scaled_w - 1) / cover.scaled_w;
             x < width && x * cover.scaled_w / width <= rect->right; ++x) {
            const auto *p = row + 3 * (x * cover.scaled_w / width - rect->left);
            cover.pixels[y * width + x] = ((p[2] & 0xf8u) << 8) | ((p[1] & 0xfcu) << 3) | (p[0] >> 3);
        }
    }
    return 1;
}

void close_stream(Cover &cover)
{
    if (cover.timer) lv_timer_delete(cover.timer);
    cover.timer = nullptr;
    if (cover.file >= 0) denver_sd_close(cover.file);
    cover.file = -1;
    if (cover.thumbnail >= 0) denver_sd_close(cover.thumbnail);
    cover.thumbnail = -1;
    if (cover.workspace) denver_free(cover.workspace);
    cover.workspace = nullptr;
}

void cover_deleted(lv_event_t *event)
{
    auto *cover = static_cast<Cover *>(lv_event_get_user_data(event));
    close_stream(*cover);
    lv_image_cache_drop(&cover->image);
    if (cover->pixels) denver_free(cover->pixels);
    lv_free(cover);
}

bool open_thumbnail(Cover &cover, uint32_t fingerprint)
{
    if (!fingerprint) return false;
    char path[24];
    std::snprintf(path, sizeof(path), "LYRAART/%08lX.RGB", static_cast<unsigned long>(fingerprint));
    const int file = denver_sd_open(path);
    if (file < 0 || file > 3) return false;
    uint8_t header[8];
    const bool read = denver_sd_read(file, header, sizeof(header)) == sizeof(header);
    const unsigned width = read ? header[4] : 0, height = read ? header[5] : 0;
    const unsigned bytes = width * height * 2;
    if (read && !std::memcmp(header, "ART1", 4) && width && height &&
        width <= kMaxSide && height <= kMaxSide &&
        denver_sd_size(file) == static_cast<int>(sizeof(header) + bytes) &&
        denver_heap_largest_free() > bytes + 12288u) {
        cover.pixels = static_cast<uint16_t *>(denver_alloc((bytes + 63u) & ~63u, 64));
    }
    if (!cover.pixels) {
        denver_sd_close(file);
        return false;
    }
    cover.thumbnail = file;
    cover.image.header.magic = LV_IMAGE_HEADER_MAGIC;
    cover.image.header.cf = LV_COLOR_FORMAT_RGB565;
    cover.image.header.w = width;
    cover.image.header.h = height;
    cover.image.header.stride = width * 2;
    cover.image.data_size = bytes;
    cover.image.data = reinterpret_cast<const uint8_t *>(cover.pixels);
    return true;
}

bool prepare(Cover *cover)
{
    cover->file = denver_sd_open(cover->path + 8);
    if (cover->file < 0 || cover->file > 3) {
        cover->file = -1;
        return false;
    }
    if (!denver_mp3_jpeg(cover->file, cover->offset, cover->remaining)) {
        return false;
    }
    if (!cover->key &&
        open_thumbnail(*cover, denver_mp3_artwork_key(cover->file, cover->offset, cover->remaining))) {
        denver_sd_close(cover->file);
        cover->file = -1;
        return true;
    }
    if (denver_heap_largest_free() <= kWorkspace + 12288u) return false;
    cover->workspace = denver_alloc(kWorkspace, 64);
    if (!cover->workspace || denver_sd_seek(cover->file, cover->offset) != static_cast<int>(cover->offset) ||
        jd_prepare(&cover->jpeg, input, cover->workspace, kWorkspace, cover) != JDR_OK ||
        cover->jpeg.width > 1024 || cover->jpeg.height > 1024 ||
        cover->jpeg.width < 8 || cover->jpeg.height < 8) {
        return false;
    }
    auto &jpeg = cover->jpeg;
    jpeg.scale = (jpeg.width > 128 || jpeg.height > 128) ? 3 : 0;
    cover->scaled_w = jpeg.width >> jpeg.scale;
    cover->scaled_h = jpeg.height >> jpeg.scale;
    const unsigned longest = std::max(cover->scaled_w, cover->scaled_h);
    const unsigned side = std::min({kMaxSide, longest, cover->side});
    const unsigned width = std::max(1u, cover->scaled_w * side / longest);
    const unsigned height = std::max(1u, cover->scaled_h * side / longest);
    const unsigned bytes = width * height * sizeof(uint16_t);
    if (denver_heap_largest_free() <= bytes + 12288u) return false;
    cover->pixels = static_cast<uint16_t *>(denver_alloc((bytes + 63u) & ~63u, 64));
    if (!cover->pixels) {
        return false;
    }
    std::memset(cover->pixels, 0, bytes);
    cover->image.header.magic = LV_IMAGE_HEADER_MAGIC;
    cover->image.header.cf = LV_COLOR_FORMAT_RGB565;
    cover->image.header.w = width;
    cover->image.header.h = height;
    cover->image.header.stride = width * sizeof(uint16_t);
    cover->image.data_size = bytes;
    cover->image.data = reinterpret_cast<const uint8_t *>(cover->pixels);
    return true;
}

void show_cover(Cover &cover)
{
    close_stream(cover);
    lv_obj_t *image = lv_image_create(cover.parent);
    if (!image) return;
    lv_obj_clear_flag(image, LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_src(image, &cover.image);
    lv_image_set_antialias(image, false);
    // Enlarge the completed thumbnail without allocating a second pixel buffer.
    const unsigned longest = std::max<unsigned>(cover.image.header.w, cover.image.header.h);
    lv_image_set_scale(image, cover.side * 256u / longest);
    lv_obj_center(image);
    if (cover.placeholder) lv_obj_delete(cover.placeholder);
}

void decode_step(lv_timer_t *timer)
{
    auto &cover = *static_cast<Cover *>(lv_timer_get_user_data(timer));
    lyra_denver_audio_poll();
    lv_timer_set_period(timer, 20);
    if (!cover.tried_cache) {
        cover.tried_cache = true;
        if (open_thumbnail(cover, cover.key)) return;
    }
    if (cover.thumbnail < 0 && !cover.workspace && !prepare(&cover)) {
        close_stream(cover);
        return;
    }
    if (cover.thumbnail >= 0) {
        const unsigned chunk = std::min<uint32_t>(2048, cover.image.data_size - cover.thumbnail_read);
        auto *pixels = reinterpret_cast<uint8_t *>(cover.pixels);
        if (denver_sd_read(cover.thumbnail, pixels + cover.thumbnail_read, chunk) != static_cast<int>(chunk)) {
            close_stream(cover);
            return;
        }
        cover.thumbnail_read += chunk;
        if (cover.thumbnail_read == cover.image.data_size) show_cover(cover);
        return;
    }
    auto &jpeg = cover.jpeg;
    if (cover.workspace) {
        const unsigned mcu_width = jpeg.msx * 8, mcu_height = jpeg.msy * 8;
        for (unsigned i = 0; i < 4 && cover.y < jpeg.height; ++i) {
            if ((jpeg.nrst && cover.rst++ == jpeg.nrst)) {
                if (jd_restart(&jpeg, cover.sequence++) != JDR_OK) {
                    close_stream(cover);
                    return;
                }
                cover.rst = 1;
            }
            if (jd_mcu_load(&jpeg) != JDR_OK ||
                jd_mcu_output(&jpeg, output, cover.x, cover.y) != JDR_OK) {
                close_stream(cover);
                return;
            }
            cover.x += mcu_width;
            if (cover.x >= jpeg.width) {
                cover.x = 0;
                cover.y += mcu_height;
            }
        }
        if (cover.y < jpeg.height) return;
    }
    show_cover(cover);
}
}

void denver_player_artwork(lv_obj_t *parent, const lyra::media::Track &track,
                           unsigned side, lv_obj_t *placeholder)
{
    if (!lyra::gui::internal::s_denver_cover_enabled || !side) return;
    const char *path = track.path;
    const size_t length = std::strlen(path);
    const bool is_mp3 = length >= 4 && path[length - 4] == '.' && (path[length - 3] | 32) == 'm' &&
                        (path[length - 2] | 32) == 'p' && path[length - 1] == '3';
    if (std::strncmp(path, "/sdcard/", 8) || length >= lyra::media::kMaxPath ||
        !is_mp3) return;
    auto *cover = static_cast<Cover *>(lv_malloc_zeroed(sizeof(Cover)));
    if (!cover) return;
    cover->file = cover->thumbnail = -1;
    cover->parent = parent;
    cover->side = side;
    cover->placeholder = placeholder;
    cover->key = track.artwork_key;
    std::memcpy(cover->path, path, length + 1);
    if (!lv_obj_add_event_cb(parent, cover_deleted, LV_EVENT_DELETE, cover)) {
        lv_free(cover);
        return;
    }
    // Let LVGL present the track metadata before any SD artwork reads.
    cover->timer = lv_timer_create(decode_step, 150, cover);
}
