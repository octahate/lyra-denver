/*
 * SPDX-FileCopyrightText: 2026 Emotivate Lyra contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

// Call from the LVGL thread for a physical Back press. True asks the platform
// to leave Lyra and return to its launcher.
bool lyra_gui_platform_back();
void lyra_gui_platform_volume(int direction);
bool lyra_gui_platform_swipe(int direction);
bool lyra_gui_platform_swipe_blocked();
