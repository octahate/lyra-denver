#pragma once
#include <stddef.h>
#include "esp_err.h"

// Read a bounded number of directory entries before returning to the app loop.
void lyra_denver_catalog_poll();
namespace lyra::media {
const char *denver_track_path(size_t index);
const char *denver_track_filename_stem(size_t index);
const char *denver_browser_name(const char *path, bool directory);
esp_err_t save_catalog_state();
esp_err_t denver_app_file_scan_error();
}

bool lyra_denver_library_restored();
bool lyra_denver_library_needs_save();
esp_err_t lyra_denver_save_library();
