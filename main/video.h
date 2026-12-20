/*
 * DVD video (ESP32-P4): libmpeg2 (GPL-2.0-or-later) decoding to the panel.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "dvd_ifo.h"

/** At boot, before the USB host and the network: creates the decoder tasks (their stacks need DMA-capable RAM) */
void video_init(void);

esp_err_t video_start(const char *path, bool fast);
void video_stop(void);
esp_err_t video_handler(httpd_req_t *req);

/** DVD title playback: from a time (ms) or a chapter (1-based). Queued (video_cmd): errors are only logged */
esp_err_t video_play_title(int title, uint32_t ms);
esp_err_t video_play_chapter(int title, int chapter);

/* ---- for the UI ---- */

typedef enum {
    VCMD_PLAY_TITLE,    /* a = title, b = start (ms) */
    VCMD_PLAY_CHAPTER,  /* a = title, b = chapter */
    VCMD_SEEK,          /* b = title time (ms) */
    VCMD_PAUSE,         /* toggle */
    VCMD_STOP,
    VCMD_FIRST_PLAY,    /* start the disc as a player does: first play PGC, menus */
    VCMD_MENU,          /* a = DVD_MENU_TITLE / DVD_MENU_ROOT */
    VCMD_RESUME,        /* back to the title after a menu call */
    VCMD_BUTTON,        /* a = menu button to activate */
    VCMD_KEY,           /* a = dvd_key_t (move the highlight), or VIDEO_KEY_ENTER */
    VCMD_EOS,           /* internal: end of the stream (a = play generation) */
} video_cmd_t;

#define VIDEO_KEY_ENTER 4

/** Queue a command (doesn't block: starting and seeking take up to a few seconds) */
esp_err_t video_cmd(video_cmd_t cmd, int a, uint32_t b);

typedef struct {
    bool active;        /* a title is playing (or paused) */
    bool paused;
    bool showing;       /* pre-roll done: pictures on screen */
    bool menu;          /* in a menu (not a title) */
    int buttons;        /* menu buttons on screen */
    bool can_resume;    /* a title to go back to from the menu */
    int title, chapter, chapters;
    uint32_t pos_ms, duration_ms;
} video_state_t;

void video_get_state(video_state_t *st);
uint32_t video_chapter_start(int chapter);

/** UI callbacks at the start / end of playback (from a video task): stop / resume drawing to the panel */
void video_set_ui_hooks(void (*enter)(void), void (*leave)(void));

/** Overlay (RGB565, full width, rows y .. y + h - 1) blended over the video while shown */
void video_overlay_setup(const uint16_t *buf, int y, int h);
void video_overlay_show(bool on);
void video_overlay_changed(void);

/** After a data disc was mounted (main task): reads the title list if it is a DVD */
void video_disc_mounted(void);

/** The DVD's title list, NULL if the disc in the drive isn't a DVD */
const dvd_disc_t *video_dvd(void);

/** Stop playback and wait for it (before the disc is unmounted) */
void video_stop_wait(void);

/** Deinterlacing of interlaced pictures (stored in NVS, default on) */
bool video_get_deint(void);
void video_set_deint(bool on);

/** Web UI commands (POST /api/cmd?c=dvd_*|deint&v=): queued like the screen's; ESP_ERR_NOT_SUPPORTED: unknown */
esp_err_t video_web_cmd(const char *c, int v);

/** GET /api/dvd: title list of the DVD in the drive */
esp_err_t dvd_handler(httpd_req_t *req);
