/*
 * SPDX-FileCopyrightText: 2026 Emotivate Lyra contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"
#include "lyra_gui_navigation.h"
#include "lvgl.h"

esp_err_t lyra_gui_show_boot(lv_display_t *display);
esp_err_t lyra_gui_start(lv_display_t *display);
#if defined(LYRA_PLATFORM_DENVER)
esp_err_t lyra_gui_platform_save_queue();
#endif
