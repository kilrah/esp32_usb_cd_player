/*
 * DVD-Video navigation data (IFO files): titles, menus, program chains (PGCs) with their cells and commands
 *
 * Opening a disc reads only VIDEO_TS.IFO (title list, CSS disc key, VMG menu key): a disc with many title sets took
 * 39 s to open when every title set's IFO and keys were read up front (~0.5 s of drive access per IFO, ~130 ms per
 * key). The title sets are then loaded one by one in the background (dvd_load_next) or on demand: their IFOs are read
 * by sector (start sectors from the title table), not through the file system, which the video reader holds while it
 * plays. A missing CSS key is fetched with dvd_pgc_key() before a stream starts (no authentication while reading).
 * The IFOs stay cached.
 * Multi-angle titles play angle 1. No parental management.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/atapi_fs.h"
#include "dvd_css.h"

#define DVD_MAX_TITLES   99
#define DVD_MAX_VTS      99
#define DVD_MAX_CHAPTERS 99
#define DVD_MAX_CELLS    255
#define DVD_MAX_PROGRAMS 255
#define DVD_MAX_AUDIO    8
#define DVD_MAX_TMAP     4096
#define DVD_MAX_CMDS     128   /* pre + post + cell commands of a PGC */

/** Domains of the DVD virtual machine */
typedef enum {
    DVD_DOM_FP,     /* first play PGC (VIDEO_TS.IFO) */
    DVD_DOM_VMGM,   /* video manager menus (VIDEO_TS.VOB) */
    DVD_DOM_VTSM,   /* title set menus (VTS_nn_0.VOB) */
    DVD_DOM_TT,     /* titles (VTS_nn_1.VOB ...) */
} dvd_domain_t;

/** Menu ids (PGCI_UT entry ids) */
enum {
    DVD_MENU_TITLE = 2, DVD_MENU_ROOT = 3, DVD_MENU_SUBP = 4, DVD_MENU_AUDIO = 5, DVD_MENU_ANGLE = 6,
    DVD_MENU_PTT = 7,
};

typedef struct {
    uint32_t first_lba, last_lba; /* absolute disc sectors (inclusive) */
    uint32_t start_ms;            /* PGC time at the start of the cell */
    uint32_t duration_ms;
    uint8_t pgc_cell;             /* cell number in the PGC (1-based; differs with angle blocks) */
    uint8_t still;                /* still time after the cell: 0 none, 1-254 s, 255 until a user action */
    uint8_t cmd;                  /* cell command number (1-based), 0 none */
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
    uint32_t duration_ms; /* from its PGC */
} dvd_title_info_t;

typedef struct {
    char label[64];
    int n_titles;
    dvd_title_info_t titles[DVD_MAX_TITLES];
    /* cached IFOs (PSRAM) */
    uint8_t *vmg;
    size_t vmg_len;
    uint32_t vmg_lba;
    uint8_t *vts[DVD_MAX_VTS + 1];      /* title set IFOs, by number */
    size_t vts_len[DVD_MAX_VTS + 1];
    uint32_t vts_lba[DVD_MAX_VTS + 1];
    size_t cache_bytes;
    int n_vts;                          /* title sets on the disc */
    uint32_t vts_sector[DVD_MAX_VTS + 1]; /* disc sector of each title set's IFO (title table + VMG sector), 0 unknown */
    bool vts_tried[DVD_MAX_VTS + 1];    /* background loading done (or failed) for this title set */
    int vts_loaded;                     /* title sets whose IFO is cached */
    volatile uint32_t info_gen;         /* incremented when title durations are filled in */
    /* CSS: title keys of the VOB sets (all zeros: not scrambled), fetched as needed */
    dvd_css_t css;
    uint8_t key_vmgm[DVD_KEY_SIZE];
    uint8_t key_vtsm[DVD_MAX_VTS + 1][DVD_KEY_SIZE];
    uint8_t key_tt[DVD_MAX_VTS + 1][DVD_KEY_SIZE];
    uint8_t key_known[DVD_MAX_VTS + 1]; /* bit 0: title key, bit 1: menu key */
    char css_msg[96];                   /* why scrambled sectors can't be played (region), "" if they can */
} dvd_disc_t;

/** A program chain ready to play */
typedef struct {
    dvd_domain_t domain;
    uint8_t vts;        /* title set (0 in the VMG domains) */
    uint16_t pgcn;      /* PGC number in its table (0: first play) */
    int title;          /* title domain: title number (TTN) whose PGC this is, else 0 */
    uint32_t duration_ms;
    uint32_t frame_period_us; /* 40000 (25 fps) or 33367 (29.97) */
    bool wide;          /* 16:9 */
    int n_cells;
    dvd_cell_t cells[DVD_MAX_CELLS];
    int n_programs;
    uint8_t program_cell[DVD_MAX_PROGRAMS]; /* first cell of each program (PGC cell number, 1-based) */
    int n_chapters;
    uint8_t chapter_cell[DVD_MAX_CHAPTERS];  /* first cell (index) of each chapter */
    int n_audio;
    dvd_audio_t audio[DVD_MAX_AUDIO];
    uint16_t audio_ctl[8];   /* per audio stream: bit 15 available, bits 10-8 stream number */
    uint32_t subp_ctl[32];   /* per subpicture stream: bit 31 available, 4:3 / wide / letterbox / pan-scan numbers */
    uint32_t palette[16];    /* 0x00YYCrCb */
    uint16_t next_pgcn, prev_pgcn, goup_pgcn;
    uint8_t still;           /* still time at the end of the PGC */
    bool scrambled;          /* CSS: its sectors are descrambled with key */
    bool key_pending;        /* CSS key not fetched yet: dvd_pgc_key() before playing */
    uint8_t key[DVD_KEY_SIZE];
    uint8_t n_pre, n_post, n_cell;
    uint8_t cmds[DVD_MAX_CMDS][8]; /* pre, then post, then cell commands */
    /* time map: VOBU sector every tmap_unit_s seconds of the title (absolute sectors) */
    uint8_t tmap_unit_s;
    uint16_t n_tmap;
    uint32_t tmap[DVD_MAX_TMAP];
} dvd_pgc_t;

/** Read VIDEO_TS.IFO: the title list, and each title's duration (reads the title set IFOs) */
esp_err_t dvd_open(atapi_fs_handle_t fs, dvd_disc_t *disc);

/** Free the cached IFOs */
void dvd_close(dvd_disc_t *disc);

/** Background loading: the next title set not loaded yet (IFO, its titles' durations, CSS keys). false: all done */
bool dvd_load_next(dvd_disc_t *disc);

/** CSS: fetch the PGC's title key if it isn't known yet (call with no stream reading the disc) */
esp_err_t dvd_pgc_key(dvd_disc_t *disc, dvd_pgc_t *p);

/**
 * Load a PGC: first play (pgcn ignored), a menu PGC of the VMG or of title set @p vts (pgcn: number in the
 * menu language unit), or a title PGC of title set @p vts. Reads the title set IFO if it isn't cached (needs
 * the disc file system).
 */
esp_err_t dvd_pgc_load(dvd_disc_t *disc, dvd_domain_t domain, int vts, int pgcn, dvd_pgc_t *p);

/** PGC number of menu @p menu (DVD_MENU_x) in the VMG (DVD_DOM_VMGM) or title set @p vts (DVD_DOM_VTSM) */
esp_err_t dvd_menu_pgcn(dvd_disc_t *disc, dvd_domain_t domain, int vts, int menu, int *pgcn);

/** Title set, PGC and program of chapter @p chapter (1-based) of title @p title (1-based) */
esp_err_t dvd_ptt(dvd_disc_t *disc, int title, int chapter, int *vts, int *pgcn, int *pgn);

/** Title number (TTN) of title @p vts_ttn of title set @p vts, 0 if none */
int dvd_vts_title(const dvd_disc_t *disc, int vts, int vts_ttn);

/** Cell index and disc sector to start from for a time in the PGC (uses the time map within the cell) */
void dvd_title_seek(const dvd_pgc_t *t, uint32_t ms, int *cell, uint32_t *lba);

/** PGC time (ms) of chapter @p chapter (1-based) */
uint32_t dvd_chapter_start(const dvd_pgc_t *t, int chapter);

/** Chapter (1-based) at PGC time @p ms */
int dvd_chapter_at(const dvd_pgc_t *t, uint32_t ms);

/** Cell index of PGC cell number @p pgc_cell (1-based), -1 if not played (other angle) or out of range */
int dvd_cell_index(const dvd_pgc_t *t, int pgc_cell);
