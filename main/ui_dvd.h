/*
 * DVD screens (large layout, DVD video experiment)
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include "lvgl.h"

/** Create the DVD title list over the player screen and the video screen; call after ui_layout_build() */
void ui_dvd_build(lv_obj_t *scr);

/** Every 200 ms from the UI timer */
void ui_dvd_update(void);

/** A title is playing (not paused): counts as activity for the backlight */
bool ui_dvd_playing(void);
