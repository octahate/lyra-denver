#pragma once

#include "lvgl.h"

namespace lyra::media { struct Track; }

void denver_player_artwork(lv_obj_t *parent, const lyra::media::Track &track,
                           unsigned side, lv_obj_t *placeholder);
