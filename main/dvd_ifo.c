/*
 * DVD-Video navigation data (IFO files): titles, menus, program chains, time maps
 *
 * Layouts as documented by libdvdread / dvd.sourceforge.net (all values big endian, "sectors" are 2048 bytes):
 *   VIDEO_TS.IFO (VMGI): 0x84 first play PGC (byte offset), 0xC0 menu VOBS sector, 0xC4 TT_SRPT sector,
 *     0xC8 VMGM_PGCI_UT sector; 0x100 menu video attributes, 0x102 menu audio stream count, 0x104 audio attributes
 *     TT_SRPT: u16 count, u16, u32 last byte, then 12-byte entries:
 *       u8 playback type, u8 angles, u16 chapters, u16 parental, u8 title set, u8 title in set, u32 VTS sector
 *   VTS_nn_0.IFO (VTSI): 0xC0 menu VOBS, 0xC4 title VOBS sector (from the IFO start), 0xC8 PTT_SRPT, 0xCC PGCIT,
 *     0xD0 VTSM_PGCI_UT, 0xD4 TMAPT sectors; 0x100 menu video attributes, 0x102/0x104 menu audio;
 *     0x200 video attributes, 0x202 audio stream count, 0x204 8-byte audio attributes
 *     PTT_SRPT: u16 count, u16, u32 last byte, u32 offsets per title -> {u16 PGC, u16 program} per chapter
 *     PGCIT: u16 count, u16, u32 last byte, 8-byte entries {u8 id, u8, u16, u32 PGC offset}
 *     PGCI_UT: u16 language count, u16, u32 last byte, 8-byte entries {u16 language, u8, u8 menus, u32 LU offset};
 *       a language unit is a PGCIT whose entry ids are 0x80 | menu id for the menus' entry PGCs
 *   PGC: 0x02 programs, 0x03 cells, 0x04 playback time (BCD), 0x0C audio control (8 x u16), 0x1C subpicture control
 *     (32 x u32), 0x9C next / 0x9E previous / 0xA0 go-up PGC, 0xA2 still time, 0xA4 palette (16 x 0 Y Cr Cb),
 *     0xE4 command table, 0xE6 program map, 0xE8 cell playback offsets
 *     command table: u16 pre, u16 post, u16 cell command counts, u16 last byte, then 8-byte commands
 *     cell playback (24 bytes): 0x00 block mode/type, 0x02 still time, 0x03 cell command, 0x04 time (BCD),
 *       0x08 first sector, 0x14 last sector
 *     TMAPT: u16 count, u16, u32 last byte, u32 offsets per PGC -> {u8 unit (s), u8, u16 entries, u32 sectors}
 *   Cell and time map sectors are relative to the start of their VOBS.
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
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "disc_fs.h"
#include "dvd_ifo.h"

static const char *TAG = "dvd";

#define IFO_MAX_BYTES (2 * 1024 * 1024)
#define IFO_CACHE_MAX (4 * 1024 * 1024)   /* title set IFOs kept (57 titles / 32 title sets: 608 KB) */
#define IFO_MAX_SECTORS 1024

/* The IFO cache is used by the VM (video command task), the background loader, the web API and disc open */
static SemaphoreHandle_t s_lock;

static void lock(void)
{
    if (!s_lock) {
        static StaticSemaphore_t buf;
        s_lock = xSemaphoreCreateRecursiveMutexStatic(&buf); /* first use: disc open, before any concurrency */
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(s_lock);
}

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
    const uint8_t *data;
    size_t len;
    uint32_t lba;   /* disc sector of the file's first byte */
} ifo_t;

static esp_err_t ifo_read(atapi_fs_handle_t fs, const char *path, uint8_t **data, size_t *len, uint32_t *lba)
{
    atapi_fs_file_t *f;
    ESP_RETURN_ON_ERROR(atapi_fs_open(fs, path, &f), TAG, "%s", path);
    esp_err_t err = ESP_OK;
    uint64_t size = atapi_fs_size(f);
    uint8_t *buf = NULL;
    if (size < 2048 || size > IFO_MAX_BYTES) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        err = atapi_fs_map(f, 0, lba, NULL);
    }
    if (err == ESP_OK) {
        buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    }
    size_t n = 0;
    if (err == ESP_OK) {
        err = atapi_fs_read(f, buf, size, &n);
        if (err == ESP_OK && n != size) {
            err = ESP_ERR_INVALID_SIZE;
        }
    }
    atapi_fs_close(f);
    if (err != ESP_OK) {
        heap_caps_free(buf);
        ESP_LOGW(TAG, "%s: %s", path, esp_err_to_name(err));
        return err;
    }
    *data = buf;
    *len = size;
    return ESP_OK;
}

/** Bounds-checked pointer into the IFO */
static const uint8_t *at(const ifo_t *ifo, size_t off, size_t len)
{
    return off + len <= ifo->len ? ifo->data + off : NULL;
}

static ifo_t vmg_ifo(const dvd_disc_t *d)
{
    return (ifo_t){.data = d->vmg, .len = d->vmg_len, .lba = d->vmg_lba};
}

static ifo_t vts_ifo(const dvd_disc_t *d, int vts)
{
    return (ifo_t){.data = d->vts[vts], .len = d->vts_len[vts], .lba = d->vts_lba[vts]};
}

/** Make sure title set @p vts's IFO is cached. They are all read when the disc is opened (up to IFO_CACHE_MAX):
 *  the VM needs them while a video plays, when the reader holds the file system. Otherwise it is read now, if the
 *  file system is free within a second (@p fs: already held). */
static void title_durations(dvd_disc_t *disc, int vts);

/** Read a title set IFO by sector (no file system: the video reader may hold it). Its length is in its header. */
static esp_err_t vts_read_raw(dvd_disc_t *disc, int vts)
{
    atapi_host_device_handle_t dev = disc_fs_device();
    uint32_t lba = disc->vts_sector[vts];
    if (!dev || !lba || !disc_fs_mounted()) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t *b = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    if (!b) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = atapi_host_read_data(dev, lba, 1, b);
    uint32_t n = 0;
    if (err == ESP_OK && memcmp(b, "DVDVIDEO-VTS", 12) == 0) {
        n = be32(b + 0x1C) + 1; /* last sector of the VTSI */
    }
    heap_caps_free(b);
    if (err != ESP_OK || n < 2 || n > IFO_MAX_SECTORS) {
        return err != ESP_OK ? err : ESP_ERR_INVALID_RESPONSE;
    }
    uint8_t *ifo = heap_caps_malloc(n * 2048, MALLOC_CAP_SPIRAM);
    if (!ifo) {
        return ESP_ERR_NO_MEM;
    }
    for (uint32_t i = 0; err == ESP_OK && i < n; i += 32) {
        uint32_t c = n - i < 32 ? n - i : 32;
        err = atapi_host_read_data(dev, lba + i, c, ifo + i * 2048);
    }
    if (err != ESP_OK) {
        heap_caps_free(ifo);
        return err;
    }
    disc->vts[vts] = ifo;
    disc->vts_len[vts] = n * 2048;
    disc->vts_lba[vts] = lba;
    return ESP_OK;
}

static esp_err_t vts_load(dvd_disc_t *disc, int vts, atapi_fs_handle_t fs)
{
    if (vts < 1 || vts > DVD_MAX_VTS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (disc->vts[vts]) {
        return ESP_OK;
    }
    esp_err_t raw = vts_read_raw(disc, vts);
    if (raw == ESP_OK) {
        disc->cache_bytes += disc->vts_len[vts];
        disc->vts_loaded++;
        title_durations(disc, vts);
        return ESP_OK;
    }
    bool got = false;
    if (!fs) {
        fs = disc_fs_get_timeout(1000);
        got = fs != NULL;
        if (!fs) {
            ESP_LOGW(TAG, "VTS %d IFO not cached and the file system is busy", vts);
            return ESP_ERR_TIMEOUT;
        }
    }
    char path[32];
    snprintf(path, sizeof(path), "/VIDEO_TS/VTS_%02d_0.IFO", vts);
    esp_err_t err = ifo_read(fs, path, &disc->vts[vts], &disc->vts_len[vts], &disc->vts_lba[vts]);
    if (got) {
        disc_fs_put();
    }
    if (err == ESP_OK && memcmp(disc->vts[vts], "DVDVIDEO-VTS", 12) != 0) {
        heap_caps_free(disc->vts[vts]);
        disc->vts[vts] = NULL;
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        disc->cache_bytes += disc->vts_len[vts];
        disc->vts_loaded++;
        title_durations(disc, vts);
    }
    return err;
}

/** Drop a title set IFO from the cache (opening the disc, over the budget) */
static void vts_drop(dvd_disc_t *disc, int vts)
{
    if (disc->vts[vts]) {
        disc->cache_bytes -= disc->vts_len[vts];
        heap_caps_free(disc->vts[vts]);
        disc->vts[vts] = NULL;
    }
}

/** Title @p ttn's chapters in the title set: (PGC, program) pairs */
static esp_err_t vts_title_ptts(const ifo_t *vts, int ttn, uint16_t *pgcns, uint16_t *pgns, int *n_ptt)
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
        pgcns[*n_ptt] = be16(e);
        pgns[(*n_ptt)++] = be16(e + 2);
    }
    return *n_ptt ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/** Offset of PGC @p pgcn (1-based) of the PGC table at byte @p base */
static esp_err_t pgcit_entry(const ifo_t *ifo, size_t base, int pgcn, size_t *pgc, uint8_t *id)
{
    const uint8_t *t = at(ifo, base, 8);
    if (!t || pgcn < 1 || pgcn > be16(t)) {
        return ESP_ERR_NOT_FOUND;
    }
    const uint8_t *e = at(ifo, base + 8 + 8 * (pgcn - 1), 8);
    if (!e) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *pgc = base + be32(e + 4);
    if (id) {
        *id = e[0];
    }
    return at(ifo, *pgc, 0xEC) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/** Byte offset of the menu language unit (the first language) of a PGCI_UT at sector pointer @p ptr */
static esp_err_t menu_lu(const ifo_t *ifo, size_t ptr, size_t *lu)
{
    const uint8_t *h = at(ifo, ptr, 4);
    if (!h || !be32(h)) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t base = (size_t)be32(h) * 2048;
    const uint8_t *t = at(ifo, base, 8);
    if (!t || !be16(t)) {
        return ESP_ERR_NOT_FOUND;
    }
    /* language units: English if there is one, else the first */
    int n = be16(t), pick = 0;
    for (int i = 0; i < n; i++) {
        const uint8_t *e = at(ifo, base + 8 + 8 * i, 8);
        if (e && e[0] == 'e' && e[1] == 'n') {
            pick = i;
            break;
        }
    }
    const uint8_t *e = at(ifo, base + 8 + 8 * pick, 8);
    if (!e) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *lu = base + be32(e + 4);
    return ESP_OK;
}

static void audio_attrs(const ifo_t *ifo, size_t count_off, int max, dvd_pgc_t *t)
{
    int n_audio = be16(ifo->data + count_off);
    for (int i = 0; i < n_audio && i < max; i++) {
        const uint8_t *a = ifo->data + count_off + 2 + 8 * i;
        dvd_audio_t *d = &t->audio[t->n_audio++];
        d->coding = a[0] >> 5;
        d->channels = (a[1] & 7) + 1;
        if (((a[0] >> 2) & 3) == 1 && a[2] >= 'a' && a[2] <= 'z') {
            d->lang[0] = a[2];
            d->lang[1] = a[3];
        }
    }
}

/**
 * Parse the PGC at byte @p pgc of @p ifo into @p t (domain fields already set); cell sectors are relative to
 * @p vobs (absolute). Video and audio attributes at @p attr (0x100 menus, 0x200 titles).
 */
static esp_err_t parse_pgc(const ifo_t *ifo, size_t pgc, uint32_t vobs, size_t attr, dvd_pgc_t *t)
{
    const uint8_t *p = at(ifo, pgc, 0xEC);
    if (!p) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    t->duration_ms = bcd_time_ms(p + 4);
    uint16_t vattr = be16(ifo->data + attr);
    t->frame_period_us = ((vattr >> 12) & 3) == 1 ? 40000 : 33367; /* PAL : NTSC */
    t->wide = ((vattr >> 10) & 3) == 3;
    audio_attrs(ifo, attr + 2, attr == 0x100 ? 1 : DVD_MAX_AUDIO, t);
    for (int i = 0; i < 8; i++) {
        t->audio_ctl[i] = be16(p + 0x0C + 2 * i);
    }
    for (int i = 0; i < 32; i++) {
        t->subp_ctl[i] = be32(p + 0x1C + 4 * i);
    }
    t->next_pgcn = be16(p + 0x9C);
    t->prev_pgcn = be16(p + 0x9E);
    t->goup_pgcn = be16(p + 0xA0);
    t->still = p[0xA2];
    for (int i = 0; i < 16; i++) {
        t->palette[i] = be32(p + 0xA4 + 4 * i) & 0xFFFFFF;
    }

    /* commands */
    if (be16(p + 0xE4)) {
        const uint8_t *c = at(ifo, pgc + be16(p + 0xE4), 8);
        if (c) {
            int pre = be16(c), post = be16(c + 2), cell = be16(c + 4);
            if (pre + post + cell > DVD_MAX_CMDS ||
                !at(ifo, pgc + be16(p + 0xE4) + 8, 8 * (size_t)(pre + post + cell))) {
                ESP_LOGW(TAG, "PGC %u: bad command table", t->pgcn);
            } else {
                t->n_pre = pre;
                t->n_post = post;
                t->n_cell = cell;
                memcpy(t->cmds, c + 8, 8 * (size_t)(pre + post + cell));
            }
        }
    }

    /* cells: angle blocks play angle 1 (the first cell of the block) */
    int n_programs = p[2], n_cells = p[3];
    if (!n_cells) {
        return ESP_OK; /* a PGC with commands only */
    }
    const uint8_t *pmap = at(ifo, pgc + be16(p + 0xE6), n_programs);
    const uint8_t *cells = at(ifo, pgc + be16(p + 0xE8), 24 * n_cells);
    if (!pmap || !cells) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    t->n_programs = n_programs;
    memcpy(t->program_cell, pmap, n_programs);
    uint32_t start = 0;
    for (int c = 0; c < n_cells && c < DVD_MAX_CELLS; c++) {
        const uint8_t *e = cells + 24 * c;
        int block_mode = e[0] >> 6, block_type = (e[0] >> 4) & 3;
        if (block_type == 1 && block_mode != 1) {
            continue; /* another angle */
        }
        dvd_cell_t *d = &t->cells[t->n_cells++];
        d->first_lba = vobs + be32(e + 8);
        d->last_lba = vobs + be32(e + 20);
        d->duration_ms = bcd_time_ms(e + 4);
        d->start_ms = start;
        d->pgc_cell = c + 1;
        d->still = e[2];
        d->cmd = e[3];
        start += d->duration_ms;
    }
    return ESP_OK;
}

/** Title domain extras: chapters of this PGC, time map, title number */
static void title_extras(dvd_disc_t *disc, const ifo_t *vts, dvd_pgc_t *t)
{
    static uint16_t pgcns[DVD_MAX_CHAPTERS], pgns[DVD_MAX_CHAPTERS];
    for (int i = 0; i < disc->n_titles && !t->title; i++) {
        const dvd_title_info_t *ti = &disc->titles[i];
        int n_ptt = 0;
        if (ti->vts == t->vts && vts_title_ptts(vts, ti->vts_ttn, pgcns, pgns, &n_ptt) == ESP_OK) {
            for (int k = 0; k < n_ptt; k++) {
                if (pgcns[k] == t->pgcn) {
                    t->title = i + 1;
                    break;
                }
            }
            for (int k = 0; t->title && k < n_ptt; k++) {
                int pg = pgns[k];
                int cell = (pgcns[k] == t->pgcn && pg >= 1 && pg <= t->n_programs) ?
                           dvd_cell_index(t, t->program_cell[pg - 1]) : -1;
                if (cell >= 0) {
                    t->chapter_cell[t->n_chapters++] = cell;
                }
            }
        }
    }
    if (!t->n_chapters) {
        t->chapter_cell[t->n_chapters++] = 0;
    }

    const uint8_t *h = at(vts, 0xD4, 4);
    if (h && be32(h)) {
        const uint32_t vobs = vts->lba + be32(vts->data + 0xC4);
        size_t base = (size_t)be32(h) * 2048;
        const uint8_t *tt = at(vts, base, 8);
        if (tt && t->pgcn <= be16(tt)) {
            const uint8_t *o = at(vts, base + 8 + 4 * (t->pgcn - 1), 4);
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
}

/** Durations of the titles of title set @p vts (its IFO is cached): the PGC of each title's first chapter */
static void title_durations(dvd_disc_t *disc, int vts)
{
    static uint16_t pgcns[DVD_MAX_CHAPTERS], pgns[DVD_MAX_CHAPTERS];
    ifo_t v = vts_ifo(disc, vts);
    const uint8_t *ph = at(&v, 0xCC, 4);
    for (int i = 0; ph && i < disc->n_titles; i++) {
        dvd_title_info_t *ti = &disc->titles[i];
        int n = 0;
        size_t pgc;
        if (ti->vts == vts && vts_title_ptts(&v, ti->vts_ttn, pgcns, pgns, &n) == ESP_OK &&
            pgcit_entry(&v, (size_t)be32(ph) * 2048, pgcns[0], &pgc, NULL) == ESP_OK) {
            ti->duration_ms = bcd_time_ms(v.data + pgc + 4);
        }
    }
    disc->info_gen++;
}

/* Title key cracking reads at most this many sectors of a VOB set (32 MB; libdvdcss: the whole VOB set, found
 * within the first few hundred in practice) */
#define CSS_CRACK_MAX_SECTORS 16384

/**
 * Title key of the VOB set at sector @p lba: asked from the drive, or cracked from its scrambled sectors once the
 * drive has refused one (no region set / another region: libdvdcss does the same). Failing both: css_msg
 */
static void css_title_key(dvd_disc_t *disc, atapi_host_device_handle_t dev, uint32_t lba, uint8_t key[DVD_KEY_SIZE])
{
    esp_err_t err = dvd_css_title_key(dev, &disc->css, lba, key);
    if (err == ESP_ERR_NOT_ALLOWED) {
        err = dvd_css_crack_key(dev, &disc->css, lba, CSS_CRACK_MAX_SECTORS, key);
    }
    if (err != ESP_OK && !disc->css_msg[0]) {
        dvd_css_problem(&disc->css, disc->css_msg, sizeof(disc->css_msg));
        ESP_LOGW(TAG, "CSS: %s", disc->css_msg);
        disc->info_gen++; /* the DVD screen and the web page show it */
    }
}

/** CSS key of a VOB set of title set @p vts (cached IFO) or of the VMG menus (vts 0): fetched once */
static void css_key(dvd_disc_t *disc, int vts, bool menu)
{
    atapi_host_device_handle_t dev = disc_fs_device();
    if (!disc->css.ok || !dev) {
        return; /* all zeros: a scrambled sector then stops the stream with css_msg */
    }
    if (vts == 0) {
        if (!(disc->key_known[0] & 2) && be32(disc->vmg + 0xC0)) {
            css_title_key(disc, dev, disc->vmg_lba + be32(disc->vmg + 0xC0), disc->key_vmgm);
        }
        disc->key_known[0] |= 2;
        return;
    }
    uint8_t bit = menu ? 2 : 1;
    if ((disc->key_known[vts] & bit) || !disc->vts[vts]) {
        return;
    }
    uint32_t off = be32(disc->vts[vts] + (menu ? 0xC0 : 0xC4));
    if (off) {
        css_title_key(disc, dev, disc->vts_lba[vts] + off, menu ? disc->key_vtsm[vts] : disc->key_tt[vts]);
    }
    disc->key_known[vts] |= bit;
}

static void set_pgc_key(dvd_disc_t *disc, dvd_pgc_t *t)
{
    int vts = t->domain == DVD_DOM_TT || t->domain == DVD_DOM_VTSM ? t->vts : 0;
    bool menu = t->domain != DVD_DOM_TT;
    const uint8_t *k = t->domain == DVD_DOM_TT ? disc->key_tt[vts] : t->domain == DVD_DOM_VTSM ? disc->key_vtsm[vts] :
                       disc->key_vmgm;
    t->key_pending = disc->css.ok && !(disc->key_known[vts] & (menu ? 2 : 1));
    memcpy(t->key, k, DVD_KEY_SIZE);
    t->scrambled = k[0] | k[1] | k[2] | k[3] | k[4];
}

esp_err_t dvd_pgc_key(dvd_disc_t *disc, dvd_pgc_t *p)
{
    if (!p->key_pending) {
        return ESP_OK;
    }
    lock();
    int vts = p->domain == DVD_DOM_TT || p->domain == DVD_DOM_VTSM ? p->vts : 0;
    css_key(disc, vts, p->domain != DVD_DOM_TT);
    set_pgc_key(disc, p);
    p->key_pending = false;
    unlock();
    ESP_LOGI(TAG, "CSS key for %s %d: %s", p->domain == DVD_DOM_TT ? "titles of VTS" : "menus of VTS", vts,
             p->scrambled ? "scrambled" : "not scrambled");
    return ESP_OK;
}

bool dvd_load_next(dvd_disc_t *disc)
{
    lock();
    int v = 1;
    while (v <= disc->n_vts && v <= DVD_MAX_VTS && disc->vts_tried[v]) {
        v++;
    }
    bool more = v <= disc->n_vts && v <= DVD_MAX_VTS;
    if (more) {
        disc->vts_tried[v] = true;
        if (disc->cache_bytes < IFO_CACHE_MAX && vts_load(disc, v, NULL) == ESP_OK) {
            css_key(disc, v, true);
            css_key(disc, v, false);
        }
        if (v == disc->n_vts) {
            ESP_LOGI(TAG, "All %d title sets loaded (%d IFOs cached, %u KB)", disc->n_vts, disc->vts_loaded,
                     (unsigned)(disc->cache_bytes / 1024));
        }
    }
    unlock();
    return more;
}

static esp_err_t pgc_load_locked(dvd_disc_t *disc, dvd_domain_t domain, int vts, int pgcn, dvd_pgc_t *t);

esp_err_t dvd_pgc_load(dvd_disc_t *disc, dvd_domain_t domain, int vts, int pgcn, dvd_pgc_t *t)
{
    lock();
    esp_err_t err = pgc_load_locked(disc, domain, vts, pgcn, t);
    unlock();
    return err;
}

static esp_err_t pgc_load_locked(dvd_disc_t *disc, dvd_domain_t domain, int vts, int pgcn, dvd_pgc_t *t)
{
    memset(t, 0, sizeof(*t));
    t->domain = domain;
    t->vts = domain == DVD_DOM_VTSM || domain == DVD_DOM_TT ? vts : 0;
    t->pgcn = domain == DVD_DOM_FP ? 0 : pgcn;
    esp_err_t err;
    if (domain == DVD_DOM_FP || domain == DVD_DOM_VMGM) {
        ifo_t vmg = vmg_ifo(disc);
        if (!vmg.data) {
            return ESP_ERR_INVALID_STATE;
        }
        const uint32_t vobs = vmg.lba + be32(vmg.data + 0xC0);
        if (domain == DVD_DOM_FP) {
            uint32_t off = be32(vmg.data + 0x84);
            if (!off) {
                return ESP_ERR_NOT_FOUND;
            }
            err = parse_pgc(&vmg, off, vobs, 0x100, t);
        } else {
            size_t lu, pgc;
            ESP_RETURN_ON_ERROR(menu_lu(&vmg, 0xC8, &lu), TAG, "no VMG menus");
            ESP_RETURN_ON_ERROR(pgcit_entry(&vmg, lu, pgcn, &pgc, NULL), TAG, "VMGM PGC %d", pgcn);
            err = parse_pgc(&vmg, pgc, vobs, 0x100, t);
        }
    } else {
        ESP_RETURN_ON_ERROR(vts_load(disc, vts, NULL), TAG, "VTS %d", vts);
        ifo_t v = vts_ifo(disc, vts);
        size_t pgc;
        if (domain == DVD_DOM_VTSM) {
            size_t lu;
            ESP_RETURN_ON_ERROR(menu_lu(&v, 0xD0, &lu), TAG, "VTS %d: no menus", vts);
            ESP_RETURN_ON_ERROR(pgcit_entry(&v, lu, pgcn, &pgc, NULL), TAG, "VTSM %d PGC %d", vts, pgcn);
            err = parse_pgc(&v, pgc, v.lba + be32(v.data + 0xC0), 0x100, t);
        } else {
            const uint8_t *h = at(&v, 0xCC, 4);
            ESP_RETURN_ON_FALSE(h, ESP_ERR_INVALID_RESPONSE, TAG, "PGCIT");
            ESP_RETURN_ON_ERROR(pgcit_entry(&v, (size_t)be32(h) * 2048, pgcn, &pgc, NULL), TAG, "VTS %d PGC %d",
                                vts, pgcn);
            err = parse_pgc(&v, pgc, v.lba + be32(v.data + 0xC4), 0x200, t);
            if (err == ESP_OK) {
                title_extras(disc, &v, t);
            }
        }
    }
    if (err == ESP_OK && disc->css.ok) {
        set_pgc_key(disc, t);
    }
    if (err == ESP_OK) {
        static const char *const dom[] = {"FP", "VMGM", "VTSM", "TT"};
        ESP_LOGI(TAG, "%s %d PGC %d: %"PRIu32" s, %d cells, %d programs, %u/%u/%u commands, %d chapters, "
                 "time map %u x %u s, %s %s", dom[domain], t->vts, t->pgcn, t->duration_ms / 1000, t->n_cells,
                 t->n_programs, t->n_pre, t->n_post, t->n_cell, t->n_chapters, t->n_tmap, t->tmap_unit_s,
                 t->frame_period_us == 40000 ? "PAL" : "NTSC", t->wide ? "16:9" : "4:3");
    }
    return err;
}

static esp_err_t menu_pgcn_locked(dvd_disc_t *disc, dvd_domain_t domain, int vts, int menu, int *pgcn);

esp_err_t dvd_menu_pgcn(dvd_disc_t *disc, dvd_domain_t domain, int vts, int menu, int *pgcn)
{
    lock();
    esp_err_t err = menu_pgcn_locked(disc, domain, vts, menu, pgcn);
    unlock();
    return err;
}

static esp_err_t menu_pgcn_locked(dvd_disc_t *disc, dvd_domain_t domain, int vts, int menu, int *pgcn)
{
    ifo_t ifo;
    size_t ptr;
    if (domain == DVD_DOM_VMGM) {
        ifo = vmg_ifo(disc);
        ptr = 0xC8;
    } else {
        ESP_RETURN_ON_ERROR(vts_load(disc, vts, NULL), TAG, "VTS %d", vts);
        ifo = vts_ifo(disc, vts);
        ptr = 0xD0;
    }
    if (!ifo.data) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t lu;
    if (menu_lu(&ifo, ptr, &lu) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    const uint8_t *t = at(&ifo, lu, 8);
    for (int i = 0; t && i < be16(t); i++) {
        const uint8_t *e = at(&ifo, lu + 8 + 8 * i, 8);
        if (e && (e[0] & 0x80) && (e[0] & 0x0F) == menu) {
            *pgcn = i + 1;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t ptt_locked(dvd_disc_t *disc, int title, int chapter, int *vts, int *pgcn, int *pgn);

esp_err_t dvd_ptt(dvd_disc_t *disc, int title, int chapter, int *vts, int *pgcn, int *pgn)
{
    lock();
    esp_err_t err = ptt_locked(disc, title, chapter, vts, pgcn, pgn);
    unlock();
    return err;
}

static esp_err_t ptt_locked(dvd_disc_t *disc, int title, int chapter, int *vts, int *pgcn, int *pgn)
{
    static uint16_t pgcns[DVD_MAX_CHAPTERS], pgns[DVD_MAX_CHAPTERS];
    ESP_RETURN_ON_FALSE(title >= 1 && title <= disc->n_titles, ESP_ERR_INVALID_ARG, TAG, "title %d", title);
    const dvd_title_info_t *ti = &disc->titles[title - 1];
    ESP_RETURN_ON_ERROR(vts_load(disc, ti->vts, NULL), TAG, "VTS %d", ti->vts);
    ifo_t v = vts_ifo(disc, ti->vts);
    int n = 0;
    ESP_RETURN_ON_ERROR(vts_title_ptts(&v, ti->vts_ttn, pgcns, pgns, &n), TAG, "title %d chapters", title);
    if (chapter < 1 || chapter > n) {
        chapter = 1;
    }
    *vts = ti->vts;
    *pgcn = pgcns[chapter - 1];
    *pgn = pgns[chapter - 1];
    return ESP_OK;
}

int dvd_vts_title(const dvd_disc_t *disc, int vts, int vts_ttn)
{
    for (int i = 0; i < disc->n_titles; i++) {
        if (disc->titles[i].vts == vts && disc->titles[i].vts_ttn == vts_ttn) {
            return i + 1;
        }
    }
    return 0;
}

void dvd_close(dvd_disc_t *disc)
{
    lock();
    heap_caps_free(disc->vmg);
    disc->vmg = NULL;
    for (int i = 0; i <= DVD_MAX_VTS; i++) {
        vts_drop(disc, i);
    }
    unlock();
}

static esp_err_t open_locked(atapi_fs_handle_t fs, dvd_disc_t *disc);

esp_err_t dvd_open(atapi_fs_handle_t fs, dvd_disc_t *disc)
{
    lock();
    esp_err_t err = open_locked(fs, disc);
    unlock();
    return err;
}

static esp_err_t open_locked(atapi_fs_handle_t fs, dvd_disc_t *disc)
{
    dvd_close(disc);
    memset(disc, 0, sizeof(*disc));
    atapi_fs_info_t info;
    if (atapi_fs_get_info(fs, &info) == ESP_OK) {
        strlcpy(disc->label, info.volume_label, sizeof(disc->label));
    }
    ESP_RETURN_ON_ERROR(ifo_read(fs, "/VIDEO_TS/VIDEO_TS.IFO", &disc->vmg, &disc->vmg_len, &disc->vmg_lba), TAG,
                        "VMG");
    ifo_t vmg = vmg_ifo(disc);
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
        if (ti->vts >= 1 && ti->vts <= DVD_MAX_VTS) {
            /* the title set's first sector (its IFO), relative to the VMG's first sector */
            disc->vts_sector[ti->vts] = disc->vmg_lba + be32(e + 8);
        }
    }
    disc->n_vts = be16(vmg.data + 0x3E);
    if (err != ESP_OK) {
        dvd_close(disc);
        return err;
    }

    /* the rest is loaded in the background (dvd_load_next) or when needed */
    atapi_host_device_handle_t dev = disc_fs_device();
    disc->css_msg[0] = '\0';
    if (dev && dvd_css_open(dev, &disc->css) == ESP_OK && disc->css.ok) {
        css_key(disc, 0, true); /* VMG menus: first play usually starts there */
    } else if (disc->css.css) {
        dvd_css_problem(&disc->css, disc->css_msg, sizeof(disc->css_msg));
        ESP_LOGW(TAG, "CSS disc without keys: %s", disc->css_msg);
    }
    ESP_LOGI(TAG, "DVD \"%s\": %d titles, %d title sets, first play PGC %s%s", disc->label, disc->n_titles,
             disc->n_vts, be32(vmg.data + 0x84) ? "yes" : "no", disc->css.css ? ", CSS" : "");
    return ESP_OK;
}

void dvd_title_seek(const dvd_pgc_t *t, uint32_t ms, int *cell, uint32_t *lba)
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

uint32_t dvd_chapter_start(const dvd_pgc_t *t, int chapter)
{
    if (chapter < 1) {
        chapter = 1;
    }
    if (chapter > t->n_chapters) {
        chapter = t->n_chapters;
    }
    return t->n_cells ? t->cells[t->chapter_cell[chapter - 1]].start_ms : 0;
}

int dvd_chapter_at(const dvd_pgc_t *t, uint32_t ms)
{
    int ch = 1;
    while (ch < t->n_chapters && ms >= t->cells[t->chapter_cell[ch]].start_ms) {
        ch++;
    }
    return ch;
}

int dvd_cell_index(const dvd_pgc_t *t, int pgc_cell)
{
    /* an angle cell: the block's first cell (the last one played before it) */
    int best = -1;
    if (!t->n_cells || pgc_cell > t->cells[t->n_cells - 1].pgc_cell) {
        return -1;
    }
    for (int i = 0; i < t->n_cells && t->cells[i].pgc_cell <= pgc_cell; i++) {
        best = i;
    }
    return pgc_cell >= 1 ? best : -1;
}
