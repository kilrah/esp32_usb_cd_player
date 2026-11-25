/*
 * DVD-Video navigation data (IFO files): titles, chapters, cells, time maps
 *
 * Layouts as documented by libdvdread / dvd.sourceforge.net (all values big endian, "sectors" are 2048 bytes):
 *   VIDEO_TS.IFO (VMGI): 0xC4 TT_SRPT sector
 *     TT_SRPT: u16 count, u16, u32 last byte, then 12-byte entries:
 *       u8 playback type, u8 angles, u16 chapters, u16 parental, u8 title set, u8 title in set, u32 VTS sector
 *   VTS_nn_0.IFO (VTSI): 0xC4 title VOBS sector (from the IFO start), 0xC8 PTT_SRPT, 0xCC PGCIT, 0xD4 TMAPT sectors;
 *     0x200 video attributes, 0x202 audio stream count, 0x204 8-byte audio attributes
 *     PTT_SRPT: u16 count, u16, u32 last byte, u32 offsets per title -> {u16 PGC, u16 program} per chapter
 *     PGCIT: u16 count, u16, u32 last byte, 8-byte entries {u8 id, u8, u16, u32 PGC offset}
 *     PGC: 0x02 programs, 0x03 cells, 0x04 playback time (BCD), 0xE6 program map, 0xE8 cell playback offsets
 *       cell playback (24 bytes): 0x00 block mode/type, 0x04 time (BCD), 0x08 first sector, 0x14 last sector
 *     TMAPT: u16 count, u16, u32 last byte, u32 offsets per PGC -> {u8 unit (s), u8, u16 entries, u32 sectors}
 *   Cell and time map sectors are relative to the title VOBS start.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "dvd_ifo.h"

static const char *TAG = "dvd";

#define IFO_MAX_BYTES (2 * 1024 * 1024)

static inline uint16_t be16(const uint8_t *p)
{
    return (p[0] << 8) | p[1];
}

static inline uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static unsigned bcd(uint8_t b)
{
    return (b >> 4) * 10 + (b & 15);
}

/** DVD playback time (4 bytes BCD: hh mm ss, frames with the rate in bits 7-6) */
static uint32_t bcd_time_ms(const uint8_t *t)
{
    unsigned fps = (t[3] >> 6) == 3 ? 30 : 25;
    return ((bcd(t[0]) * 60 + bcd(t[1])) * 60 + bcd(t[2])) * 1000 + bcd(t[3] & 0x3F) * 1000 / fps;
}

typedef struct {
    uint8_t *data;
    size_t len;
    uint32_t lba;   /* disc sector of the file's first byte */
} ifo_t;

static esp_err_t ifo_read(atapi_fs_handle_t fs, const char *path, ifo_t *ifo)
{
    atapi_fs_file_t *f;
    ESP_RETURN_ON_ERROR(atapi_fs_open(fs, path, &f), TAG, "%s", path);
    esp_err_t err = ESP_OK;
    uint64_t size = atapi_fs_size(f);
    if (size < 2048 || size > IFO_MAX_BYTES) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        err = atapi_fs_map(f, 0, &ifo->lba, NULL);
    }
    if (err == ESP_OK) {
        ifo->len = size;
        ifo->data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        err = ifo->data ? ESP_OK : ESP_ERR_NO_MEM;
    }
    size_t n = 0;
    if (err == ESP_OK) {
        err = atapi_fs_read(f, ifo->data, size, &n);
        if (err == ESP_OK && n != size) {
            err = ESP_ERR_INVALID_SIZE;
        }
    }
    atapi_fs_close(f);
    if (err != ESP_OK) {
        heap_caps_free(ifo->data);
        ifo->data = NULL;
        ESP_LOGW(TAG, "%s: %s", path, esp_err_to_name(err));
    }
    return err;
}

static void ifo_free(ifo_t *ifo)
{
    heap_caps_free(ifo->data);
    ifo->data = NULL;
}

/** Bounds-checked pointer into the IFO */
static const uint8_t *at(const ifo_t *ifo, size_t off, size_t len)
{
    return off + len <= ifo->len ? ifo->data + off : NULL;
}

/** Title @p ttn's PGC in the title set: its PGC number and the chapters' (PGC, program) pairs */
static esp_err_t vts_title_ptts(const ifo_t *vts, int ttn, uint16_t *pgcn, uint16_t *pgns, int *n_ptt)
{
    const uint8_t *h = at(vts, 0xC8, 4);
    if (!h) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t base = (size_t)be32(h) * 2048;
    const uint8_t *t = at(vts, base, 8);
    if (!t || ttn < 1 || ttn > be16(t)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    int n_titles = be16(t);
    uint32_t last = be32(t + 4); /* last byte of the table, relative to it */
    const uint8_t *o = at(vts, base + 8 + 4 * (ttn - 1), 4);
    const uint8_t *o_next = ttn < n_titles ? at(vts, base + 8 + 4 * ttn, 4) : NULL;
    if (!o) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint32_t start = be32(o), end = o_next ? be32(o_next) : last + 1;
    *n_ptt = 0;
    for (uint32_t p = start; p + 4 <= end && *n_ptt < DVD_MAX_CHAPTERS; p += 4) {
        const uint8_t *e = at(vts, base + p, 4);
        if (!e) {
            break;
        }
        if (*n_ptt == 0) {
            *pgcn = be16(e);
        }
        pgns[(*n_ptt)++] = be16(e) == *pgcn ? be16(e + 2) : 0; /* chapters in other PGCs aren't supported */
    }
    return *n_ptt ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/** Offset of PGC @p pgcn (1-based) in the title set IFO */
static esp_err_t vts_pgc(const ifo_t *vts, int pgcn, size_t *pgc)
{
    const uint8_t *h = at(vts, 0xCC, 4);
    if (!h) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t base = (size_t)be32(h) * 2048;
    const uint8_t *t = at(vts, base, 8);
    if (!t || pgcn < 1 || pgcn > be16(t)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const uint8_t *e = at(vts, base + 8 + 8 * (pgcn - 1), 8);
    if (!e) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *pgc = base + be32(e + 4);
    return at(vts, *pgc, 0xEC) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t title_set_open(atapi_fs_handle_t fs, int vts, ifo_t *ifo)
{
    char path[32];
    snprintf(path, sizeof(path), "/VIDEO_TS/VTS_%02d_0.IFO", vts);
    esp_err_t err = ifo_read(fs, path, ifo);
    if (err == ESP_OK && memcmp(ifo->data, "DVDVIDEO-VTS", 12) != 0) {
        ifo_free(ifo);
        err = ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

/** Load the title from an open title set IFO (t may be NULL: only the duration) */
static esp_err_t title_from_vts(const ifo_t *vts, const dvd_title_info_t *ti, int title, dvd_title_t *t,
                                uint32_t *duration)
{
    static uint16_t pgns[DVD_MAX_CHAPTERS];
    uint16_t pgcn = 0;
    int n_ptt = 0;
    ESP_RETURN_ON_ERROR(vts_title_ptts(vts, ti->vts_ttn, &pgcn, pgns, &n_ptt), TAG, "title %d chapters", title);
    size_t pgc;
    ESP_RETURN_ON_ERROR(vts_pgc(vts, pgcn, &pgc), TAG, "title %d PGC %u", title, pgcn);
    const uint8_t *p = vts->data + pgc;
    *duration = bcd_time_ms(p + 4);
    if (!t) {
        return ESP_OK;
    }

    memset(t, 0, sizeof(*t));
    t->title = title;
    t->duration_ms = *duration;
    const uint32_t vobs = vts->lba + be32(vts->data + 0xC4); /* title VOBS start (absolute) */
    uint16_t vattr = be16(vts->data + 0x200);
    t->frame_period_us = ((vattr >> 12) & 3) == 1 ? 40000 : 33367; /* PAL : NTSC */
    t->wide = ((vattr >> 10) & 3) == 3;
    int n_audio = be16(vts->data + 0x202);
    for (int i = 0; i < n_audio && i < DVD_MAX_AUDIO; i++) {
        const uint8_t *a = vts->data + 0x204 + 8 * i;
        dvd_audio_t *d = &t->audio[t->n_audio++];
        d->coding = a[0] >> 5;
        d->channels = (a[1] & 7) + 1;
        if (((a[0] >> 2) & 3) == 1 && a[2] >= 'a' && a[2] <= 'z') {
            d->lang[0] = a[2];
            d->lang[1] = a[3];
        }
    }

    /* cells: angle blocks play angle 1 (the first cell of the block) */
    int n_programs = p[2], n_cells = p[3];
    const uint8_t *pmap = at(vts, pgc + be16(p + 0xE6), n_programs);
    const uint8_t *cells = at(vts, pgc + be16(p + 0xE8), 24 * n_cells);
    if (!pmap || !cells || !n_cells) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    int16_t map[DVD_MAX_CELLS + 1]; /* PGC cell number (1-based) -> our cell index, or -1 */
    uint32_t start = 0;
    for (int c = 0; c < n_cells && c < DVD_MAX_CELLS; c++) {
        const uint8_t *e = cells + 24 * c;
        int block_mode = e[0] >> 6, block_type = (e[0] >> 4) & 3;
        map[c + 1] = -1;
        if (block_type == 1 && block_mode != 1) {
            continue; /* another angle */
        }
        dvd_cell_t *d = &t->cells[t->n_cells];
        d->first_lba = vobs + be32(e + 8);
        d->last_lba = vobs + be32(e + 20);
        d->duration_ms = bcd_time_ms(e + 4);
        d->start_ms = start;
        start += d->duration_ms;
        map[c + 1] = t->n_cells++;
    }

    /* chapters: program -> first cell */
    for (int i = 0; i < n_ptt; i++) {
        int pg = pgns[i];
        int cell = (pg >= 1 && pg <= n_programs && pmap[pg - 1] <= n_cells) ? map[pmap[pg - 1]] : -1;
        if (cell >= 0) {
            t->chapter_cell[t->n_chapters++] = cell;
        }
    }
    if (!t->n_chapters) {
        t->chapter_cell[t->n_chapters++] = 0;
    }

    /* time map of the PGC */
    const uint8_t *h = at(vts, 0xD4, 4);
    if (h && be32(h)) {
        size_t base = (size_t)be32(h) * 2048;
        const uint8_t *tt = at(vts, base, 8);
        if (tt && pgcn <= be16(tt)) {
            const uint8_t *o = at(vts, base + 8 + 4 * (pgcn - 1), 4);
            const uint8_t *m = o ? at(vts, base + be32(o), 4) : NULL;
            if (m && m[0]) {
                int n = be16(m + 2);
                const uint8_t *e = at(vts, base + be32(o) + 4, 4 * (size_t)n);
                if (e) {
                    t->tmap_unit_s = m[0];
                    for (int i = 0; i < n && i < DVD_MAX_TMAP; i++) {
                        t->tmap[t->n_tmap++] = vobs + (be32(e + 4 * i) & 0x7FFFFFFF);
                    }
                }
            }
        }
    }
    ESP_LOGI(TAG, "Title %d: %"PRIu32" s, %d chapters, %d cells, %d audio streams, time map %u x %u s, %s %s",
             title, t->duration_ms / 1000, t->n_chapters, t->n_cells, t->n_audio, t->n_tmap, t->tmap_unit_s,
             t->frame_period_us == 40000 ? "PAL" : "NTSC", t->wide ? "16:9" : "4:3");
    return ESP_OK;
}

esp_err_t dvd_open(atapi_fs_handle_t fs, dvd_disc_t *disc)
{
    memset(disc, 0, sizeof(*disc));
    atapi_fs_info_t info;
    if (atapi_fs_get_info(fs, &info) == ESP_OK) {
        strlcpy(disc->label, info.volume_label, sizeof(disc->label));
    }
    ifo_t vmg = {0};
    ESP_RETURN_ON_ERROR(ifo_read(fs, "/VIDEO_TS/VIDEO_TS.IFO", &vmg), TAG, "VMG");
    esp_err_t err = memcmp(vmg.data, "DVDVIDEO-VMG", 12) == 0 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    const uint8_t *h = err == ESP_OK ? at(&vmg, 0xC4, 4) : NULL;
    const uint8_t *tt = h ? at(&vmg, (size_t)be32(h) * 2048, 8) : NULL;
    if (!tt) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    for (int i = 0; err == ESP_OK && i < be16(tt) && disc->n_titles < DVD_MAX_TITLES; i++) {
        const uint8_t *e = at(&vmg, (size_t)be32(h) * 2048 + 8 + 12 * i, 12);
        if (!e) {
            break;
        }
        dvd_title_info_t *ti = &disc->titles[disc->n_titles++];
        ti->angles = e[1];
        ti->chapters = be16(e + 2);
        ti->vts = e[6];
        ti->vts_ttn = e[7];
    }
    ifo_free(&vmg);
    if (err != ESP_OK) {
        return err;
    }

    /* durations: one title set IFO at a time */
    ifo_t vts = {0};
    int vts_open = 0;
    for (int i = 0; i < disc->n_titles; i++) {
        dvd_title_info_t *ti = &disc->titles[i];
        if (ti->vts != vts_open) {
            ifo_free(&vts);
            vts_open = title_set_open(fs, ti->vts, &vts) == ESP_OK ? ti->vts : 0;
        }
        if (vts_open) {
            title_from_vts(&vts, ti, i + 1, NULL, &ti->duration_ms);
        }
    }
    ifo_free(&vts);
    ESP_LOGI(TAG, "DVD \"%s\": %d titles", disc->label, disc->n_titles);
    return ESP_OK;
}

esp_err_t dvd_title_load(atapi_fs_handle_t fs, const dvd_disc_t *disc, int title, dvd_title_t *t)
{
    ESP_RETURN_ON_FALSE(title >= 1 && title <= disc->n_titles, ESP_ERR_INVALID_ARG, TAG, "title %d", title);
    const dvd_title_info_t *ti = &disc->titles[title - 1];
    ifo_t vts = {0};
    ESP_RETURN_ON_ERROR(title_set_open(fs, ti->vts, &vts), TAG, "VTS %d", ti->vts);
    uint32_t duration;
    esp_err_t err = title_from_vts(&vts, ti, title, t, &duration);
    ifo_free(&vts);
    return err;
}

void dvd_title_seek(const dvd_title_t *t, uint32_t ms, int *cell, uint32_t *lba)
{
    int c = 0;
    while (c + 1 < t->n_cells && ms >= t->cells[c + 1].start_ms) {
        c++;
    }
    *cell = c;
    *lba = t->cells[c].first_lba;
    if (t->tmap_unit_s && t->n_tmap) {
        /* entry i is the VOBU at (i + 1) x unit seconds into the title */
        int i = (int)(ms / 1000 / t->tmap_unit_s) - 1;
        if (i >= t->n_tmap) {
            i = t->n_tmap - 1;
        }
        if (i >= 0 && t->tmap[i] >= t->cells[c].first_lba && t->tmap[i] <= t->cells[c].last_lba) {
            *lba = t->tmap[i];
        }
    }
}

uint32_t dvd_chapter_start(const dvd_title_t *t, int chapter)
{
    if (chapter < 1) {
        chapter = 1;
    }
    if (chapter > t->n_chapters) {
        chapter = t->n_chapters;
    }
    return t->cells[t->chapter_cell[chapter - 1]].start_ms;
}

int dvd_chapter_at(const dvd_title_t *t, uint32_t ms)
{
    int ch = 1;
    while (ch < t->n_chapters && ms >= t->cells[t->chapter_cell[ch]].start_ms) {
        ch++;
    }
    return ch;
}
