/*
 * DVD-Video navigation data (IFO files): titles, chapters, cells, time maps
 *
 * Read from the mounted disc file system (disc_fs). Only what plain playback needs: no VM commands, menus or
 * parental management. Multi-angle titles play angle 1.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/atapi_fs.h"

#define DVD_MAX_TITLES   99
#define DVD_MAX_CHAPTERS 99
#define DVD_MAX_CELLS    255
#define DVD_MAX_AUDIO    8
#define DVD_MAX_TMAP     4096

typedef struct {
    uint32_t first_lba, last_lba; /* absolute disc sectors (inclusive) */
    uint32_t start_ms;            /* title time at the start of the cell */
    uint32_t duration_ms;
} dvd_cell_t;

typedef struct {
    uint8_t coding;     /* 0 AC-3, 2 MPEG-1, 3 MPEG-2 ext, 4 LPCM, 6 DTS */
    uint8_t channels;
    char lang[3];       /* ISO 639 code, "" if none */
} dvd_audio_t;

/** A title as the title search table lists it (VIDEO_TS.IFO) */
typedef struct {
    uint8_t vts;        /* title set */
    uint8_t vts_ttn;    /* title number in the title set */
    uint8_t chapters;
    uint8_t angles;
    uint32_t duration_ms; /* from its PGC (0 until loaded by dvd_title_load) */
} dvd_title_info_t;

typedef struct {
    char label[64];
    int n_titles;
    dvd_title_info_t titles[DVD_MAX_TITLES];
} dvd_disc_t;

/** One title ready to play (its PGC) */
typedef struct {
    int title;          /* 1-based */
    uint32_t duration_ms;
    uint32_t frame_period_us; /* 40000 (25 fps) or 33367 (29.97) */
    bool wide;          /* 16:9 */
    int n_cells;
    dvd_cell_t cells[DVD_MAX_CELLS];
    int n_chapters;
    uint8_t chapter_cell[DVD_MAX_CHAPTERS];  /* first cell (index) of each chapter */
    int n_audio;
    dvd_audio_t audio[DVD_MAX_AUDIO];
    /* time map: VOBU sector every tmap_unit_s seconds of the title (absolute sectors) */
    uint8_t tmap_unit_s;
    uint16_t n_tmap;
    uint32_t tmap[DVD_MAX_TMAP];
} dvd_title_t;

/** Read VIDEO_TS.IFO: the title list, and each title's duration (reads the title set IFOs) */
esp_err_t dvd_open(atapi_fs_handle_t fs, dvd_disc_t *disc);

/** Load title @p title (1-based) of @p disc */
esp_err_t dvd_title_load(atapi_fs_handle_t fs, const dvd_disc_t *disc, int title, dvd_title_t *t);

/** Cell index and disc sector to start from for a time in the title (uses the time map within the cell) */
void dvd_title_seek(const dvd_title_t *t, uint32_t ms, int *cell, uint32_t *lba);

/** Title time (ms) of chapter @p chapter (1-based) */
uint32_t dvd_chapter_start(const dvd_title_t *t, int chapter);

/** Chapter (1-based) at title time @p ms */
int dvd_chapter_at(const dvd_title_t *t, uint32_t ms);
