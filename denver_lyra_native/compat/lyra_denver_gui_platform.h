#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "esp_err.h"

using esp_partition_t = struct esp_partition;

// Denver has one RAM pool. Capability requests use the same tracked heap.
constexpr unsigned MALLOC_CAP_8BIT = 0;
constexpr unsigned MALLOC_CAP_INTERNAL = 0;
constexpr unsigned MALLOC_CAP_SPIRAM = 0;

inline void *heap_caps_malloc(size_t bytes, unsigned) { return std::malloc(bytes); }
inline void *heap_caps_calloc(size_t count, size_t bytes, unsigned)
{
    return std::calloc(count, bytes);
}
inline void heap_caps_free(void *pointer) { std::free(pointer); }

inline void denver_gui_log(const char *, const char *, ...) __attribute__((format(printf, 2, 3)));
inline void denver_gui_log(const char *, const char *, ...) {}

#define ESP_LOGI(...) denver_gui_log(__VA_ARGS__)
#define ESP_LOGW(...) denver_gui_log(__VA_ARGS__)
#define ESP_LOGE(...) denver_gui_log(__VA_ARGS__)
#define ESP_LOGD(...) denver_gui_log(__VA_ARGS__)

const char *esp_err_to_name(esp_err_t error);
int64_t esp_timer_get_time();
uint32_t esp_random();
esp_err_t lyra_board_display_set_brightness(uint8_t percent);
