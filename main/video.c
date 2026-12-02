/*
 * DVD video test (ESP32-P4): MPEG-2 program stream from a VOB on the disc -> libmpeg2 -> PPA -> panel.
 *
 * Experiment (dvd branch): links libmpeg2, which is GPL-2.0-or-later (see components/libmpeg2/README.md).
 *
 * Tasks: reader (core 0) reads 64 KB chunks of the VOB with atapi_fs; decoder (core 1) demuxes the video PES
 * packets and runs libmpeg2 into a pool of frame buffers; display (core 0) repacks a frame from planar I420 to the
 * PPA's packed YUV420, and the PPA converts it to RGB565 and scales it into the panel's frame buffer. LVGL is
 * stopped meanwhile.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lcd_mipi_dsi.h"
#include "driver/ppa.h"
#include "esp_lvgl_port.h"
#include "mpeg2.h"
#include "board.h"
#include "disc_fs.h"
#include "video.h"
#include "dvd_ifo.h"
#include "dvd_audio.h"
#include "dvd_vm.h"
#include "dvd_menu.h"
#include "nvs.h"

static const char *TAG = "video";

#define NVS_NAMESPACE "video"
#define NVS_KEY_DEINT "deint"

#define PACK          2048
#define CHUNK_PACKS   32
#define N_CHUNKS      24     /* 1.5 MB read ahead: the audio is taken out as soon as it is read */
/* Decode-ahead buffer: as many converted frames as PSRAM allows (622 KB each), keeping POOL_RESERVE free. The decoder
 * is well ahead of real time on most content; the buffer absorbs heavy scenes, and B pictures are only skipped when
 * it runs low. */
#define MAX_POOL      40
#define POOL_RESERVE  (4 * 1024 * 1024)
#define FRAMES_HELD   6      /* not in the display queue: 3 held by libmpeg2, 1 deferred B, 1 on screen, 1 being drawn */
#define LOW_WATER     4      /* queued frames below which B pictures are skipped */
#define AV_TOLERANCE_MS 30   /* picture vs sound before the display timing is corrected by a refresh */
#define PREROLL_MAX_MS 5000
#define RESYNC_REFRESHES 25  /* half a second behind at 50 Hz: give up catching up */
/* When the decoder keeps up, the display takes the next picture from the queue right after a flip, 2 refreshes
 * before it is due (lag -2). Later than -1, it has been waiting for the decoder, and with the PPA work still to do
 * the picture will be late: skip B pictures from then on. */
#define LAG_SKIP      (-1)
#define MAX_W         720
#define MAX_H         576

typedef struct {
    uint8_t *data;
    uint32_t len;     /* 0: end of file */
    int16_t cell;     /* title playback: cell the sectors belong to (-1: playing a file) */
} chunk_t;

typedef struct {
    uint8_t *buf[3];
    uint8_t refs;     /* REF_DEC | REF_DISP */
    uint8_t fields;   /* display duration in fields (2, or 3 with repeat_first_field) */
    bool skipped;     /* B picture not decoded (decoder behind): not shown, the previous one stays longer */
    bool interlaced;  /* not a progressive frame: its two fields are from different times (deinterlaced) */
    bool tagged;      /* tag_ms is valid: title time of the VOBU the picture starts in */
    uint32_t tag_ms;
    bool has_pts;
    uint32_t pts;     /* presentation time stamp (90 kHz) */
} frame_t;
#define REF_DEC  1
#define REF_DISP 2

typedef struct {
    int64_t us_decode, us_demux, us_repack, us_ppa, us_css, us_worker, us_menu;
    uint32_t n_menu;   /* menu subpicture blends (us_menu: their time) */
    uint32_t sl_local, sl_remote, interlaced, no_ref;
    uint32_t decoded, displayed, late, skipped, resync, bytes, n_type[4], preroll_ms, av_hold, av_advance;
    uint32_t bad_sectors; /* unreadable sectors skipped (medium errors) */
    int64_t us_type[4];
} stats_t;

static struct {
    bool running, stop, fast, nodisp;
    bool no_skip_b;         /* test (api/video?skip=0): never skip B pictures (default: skip when behind) */
    bool no_mt;             /* test (api/video?mt=0): all slices on the decoder's core */
    bool no_deint;          /* api/video?deint=0: interlaced pictures shown woven (as decoded) */
    bool menu_full;         /* test (api/video?mfull=1): blend the whole menu sprite, not just its bands */
    bool mt_ok;             /* the slice worker (core 0) exists */
    char path[128];
    uint8_t *chunk_mem;
    QueueHandle_t free_chunks, full_chunks, display_q;
    SemaphoreHandle_t free_frames, frame_lock, done;
    frame_t frames[MAX_POOL];
    int pool_n;             /* frames allocated */
    /* DVD title playback */
    dvd_disc_t *disc;       /* title list, read when needed (disc_gen: mount it belongs to) */
    uint32_t disc_gen;
    const dvd_pgc_t *title; /* the PGC being played (the VM's) */
    bool title_mode;        /* playing a PGC (else a file: path) */
    int start_cell;
    int end_cell;           /* last cell this stream plays: the next one needs the VM (still, cell command, end) */
    volatile uint32_t play_gen; /* incremented at every start: tells a stale end of stream event apart */
    volatile bool eos;      /* the stream has ended: the last picture is held */
    volatile bool css_stop; /* the stream ended on scrambled sectors that can't be read or descrambled (region):
                             * playback stops instead of the VM going on (a looping menu retried forever) */
    volatile bool dec_done; /* the decoder has queued its last picture (short streams: the pre-roll ends) */
    bool still_pending;     /* a timed still: the VM continues at still_until */
    int64_t still_until;
    /* where the picture is on screen (set by the decoder at each sequence header) */
    float scale_x, scale_y;
    int out_x, out_y, out_w, out_h;
    uint32_t start_lba, start_ms;
    volatile uint32_t pos_ms; /* title time of the picture on screen */
    volatile bool paused;
    bool keep_ui;           /* stopping for a seek: the video screen and the last picture stay */
    bool seamless;          /* this start continues on the picture left on screen */
    bool ui_video;          /* the UI is in video mode (enter hook called) */
    bool no_audio;          /* test (api/video?audio=0): video only */
    bool repack_mode;       /* conversion to the PPA format on the display core (core 0, default) instead of
                             * in the decoder (api/video?conv=0): frames are planar, the display task repacks.
                             * Measured on heavy content (V3): 4x fewer skipped B pictures, the decoder's core
                             * being the bottleneck */
    volatile bool av_behind; /* video behind the audio: skip B pictures */
    volatile int32_t av_diff_ms;
    uint32_t nav_ms;        /* title time of the last navigation pack, for the next picture */
    bool nav_pending;
    /* overlay (transport bar): RGB565, full width, rows ov_y .. ov_y + ov_h - 1, blended over the video */
    const uint16_t *ov_buf;
    int ov_y, ov_h;
    volatile bool ov_visible;
    volatile uint32_t ov_gen;   /* incremented when the overlay changes: recomposited over a paused picture */
    ppa_client_handle_t ppa_blend;
    int preroll;           /* queued frames before playback starts */
    volatile bool showing;  /* pre-roll done */
    uint8_t *packed;
    unsigned w, h, chroma_w, chroma_h;
    uint32_t period_us; /* per frame (2 fields) */
    float refresh_hz;
    volatile int32_t lag;   /* when the display got its last picture, refreshes relative to the flip slot
                             * (-2: from the queue, on time); B pictures are skipped while it is >= LAG_SKIP */
    void *dbg_fb;
    int dbg_frame;
    uint32_t refresh_t0;
    int aspect;         /* 1 square pixels, 2 4:3, 3 16:9 */
    stats_t st, last;
    int64_t t_start, t_last;
    char error[192];
    ppa_client_handle_t ppa_srm, ppa_fill;
} V;

static void leave_ui(void);
static int conv_packed(int stage, void *id, const mpeg2_sequence_t *seq, int stride, uint32_t accel, void *arg,
                       mpeg2_convert_init_t *result);


/* ------------------------------------------------------------------------ */
/* Frame pool                                                               */
/* ------------------------------------------------------------------------ */

static int frame_acquire(void)
{
    if (xSemaphoreTake(V.free_frames, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return -1;
    }
    xSemaphoreTake(V.frame_lock, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < V.pool_n; i++) {
        if (!V.frames[i].refs) {
            V.frames[i].refs = REF_DEC;
            idx = i;
            break;
        }
    }
    xSemaphoreGive(V.frame_lock);
    return idx;
}

static void frame_unref(int idx, uint8_t ref)
{
    xSemaphoreTake(V.frame_lock, portMAX_DELAY);
    bool was = V.frames[idx].refs != 0;
    V.frames[idx].refs &= ~ref;
    bool freed = was && !V.frames[idx].refs;
    xSemaphoreGive(V.frame_lock);
    if (freed) {
        xSemaphoreGive(V.free_frames);
    }
}

static void frame_ref(int idx, uint8_t ref)
{
    xSemaphoreTake(V.frame_lock, portMAX_DELAY);
    V.frames[idx].refs |= ref;
    xSemaphoreGive(V.frame_lock);
}

/* ------------------------------------------------------------------------ */
/* Reader                                                                   */
/* ------------------------------------------------------------------------ */

/** PTS of an MPEG-2 PES header at p (00 00 01 sid len16 flags...): false if it has none */
static bool pes_pts(const uint8_t *p, uint32_t len, uint32_t *pts)
{
    if (len < 8 || !(p[7] & 0x80)) {
        return false;
    }
    const uint8_t *t = p + 9;
    *pts = ((uint32_t)(t[0] >> 1) & 7) << 30 | (uint32_t)t[1] << 22 | (uint32_t)(t[2] >> 1) << 15 |
           (uint32_t)t[3] << 7 | t[4] >> 1;
    return true;
}

/**
 * The selected audio stream goes to the audio module as soon as it is read: the reader runs ahead of the video
 * pipeline (which is paced by the display), so the sound always has data buffered.
 */
static void feed_audio(const uint8_t *buf, uint32_t len)
{
    uint8_t sub = dvd_audio_substream();
    if (!sub) {
        return;
    }
    for (uint32_t off = 0; off + PACK <= len; off += PACK) {
        const uint8_t *p = buf + off;
        if (p[0] || p[1] || p[2] != 1 || p[3] != 0xBA) {
            continue;
        }
        uint32_t o = 14 + (p[13] & 7);
        while (o + 9 <= PACK && p[o] == 0 && p[o + 1] == 0 && p[o + 2] == 1) {
            uint32_t plen = (p[o + 4] << 8) | p[o + 5];
            if (o + 6 + plen > PACK) {
                break;
            }
            if (p[o + 3] == sub && (sub & 0xF8) == 0xC0) {
                /* MPEG audio: a PES stream of its own, the payload follows the PES header */
                uint32_t h = o + 9 + p[o + 8];
                if (h < o + 6 + plen) {
                    uint32_t pts = 0;
                    bool has_pts = pes_pts(p + o, plen, &pts);
                    dvd_audio_feed(p + h, o + 6 + plen - h, has_pts, pts);
                }
            } else if (p[o + 3] == 0xBD) {
                /* private stream 1: sub-stream id, then for AC-3: frame count, first access unit (2 bytes) */
                uint32_t h = o + 9 + p[o + 8];
                if (h + 4 <= o + 6 + plen && p[h] == sub) {
                    uint32_t pts = 0;
                    bool has_pts = pes_pts(p + o, plen, &pts);
                    dvd_audio_feed(p + h + 4, o + 6 + plen - (h + 4), has_pts, pts);
                }
            }
            o += 6 + plen;
        }
    }
}

/** A sector is a pack whose PES packet has its scrambling control bits set (navigation packs: system header) */
static bool pack_scrambled(const uint8_t *sec)
{
    return sec[0] == 0 && sec[1] == 0 && sec[2] == 1 && sec[3] == 0xBA && sec[0x11] != 0xBB && (sec[0x14] & 0x30);
}

/** Scrambled sectors this stream can't play: stop playback with the reason (shown on the DVD screen) */
static void css_stop(const char *what, uint32_t lba)
{
    dvd_disc_t *d = V.disc;
    if (d && !d->css_msg[0] && !dvd_css_problem(&d->css, d->css_msg, sizeof(d->css_msg))) {
        strlcpy(d->css_msg, "Scrambled sectors without a CSS key: they can't play", sizeof(d->css_msg));
    }
    if (d) {
        d->info_gen++; /* the DVD screen and the web page show it */
    }
    snprintf(V.error, sizeof(V.error), "%s at LBA %"PRIu32": %s", what, lba, d ? d->css_msg : "CSS");
    ESP_LOGW(TAG, "%s", V.error);
    V.css_stop = true;
}

#define ECC_BLOCK      16                 /* DVD ECC block: the smallest unit a drive fails to read */
#define BAD_GIVE_UP_US (10 * 1000 * 1000) /* no MPEG pack read for this long: stop (unwritten area, ruined disc) */

/** The last command failed with a medium error: unreadable sectors (bad burn, scratch, unwritten area) */
static bool medium_error(atapi_host_device_handle_t dev)
{
    atapi_sense_t s;
    return atapi_host_get_last_sense(dev, &s) == ESP_OK && s.key == ATAPI_SENSE_MEDIUM_ERROR;
}

/**
 * A chunk the drive couldn't read whole: read it again by ECC block, the unreadable blocks zero-filled (the demux
 * skips sectors without a pack header, the picture and the sound resync on the next ones), as a player skips a bad
 * spot. @p bad: sectors zero-filled. Fails on any other error than a medium error.
 */
static esp_err_t read_salvage(atapi_host_device_handle_t dev, uint32_t lba, uint32_t n, uint8_t *buf, uint32_t *bad)
{
    *bad = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t k = MIN(n - i, ECC_BLOCK - (lba + i) % ECC_BLOCK);
        if (V.stop) {
            memset(buf + i * PACK, 0, (n - i) * PACK);
            break;
        }
        esp_err_t err = atapi_host_read_data(dev, lba + i, k, buf + i * PACK);
        if (err != ESP_OK) {
            if (!medium_error(dev)) {
                return err;
            }
            memset(buf + i * PACK, 0, k * PACK);
            *bad += k;
        }
        i += k;
    }
    return ESP_OK;
}

/** Title playback: read the cells from the start position, sector ranges straight from the drive */
static void read_title(void)
{
    atapi_host_device_handle_t dev = disc_fs_device();
    int cell = V.start_cell;
    uint32_t lba = V.start_lba;
    esp_err_t err = ESP_OK;
    bool reauth = false;
    int64_t bad_since = 0; /* start of the current stretch without MPEG packs (0: none) */
    while (!V.stop && cell <= V.end_cell) {
        const dvd_cell_t *c = &V.title->cells[cell];
        if (lba > c->last_lba) {
            if (++cell <= V.end_cell) {
                lba = V.title->cells[cell].first_lba;
            }
            continue;
        }
        chunk_t ch;
        if (xQueueReceive(V.free_chunks, &ch, pdMS_TO_TICKS(200)) != pdTRUE) {
            continue;
        }
        uint32_t n = MIN((uint32_t)CHUNK_PACKS, c->last_lba - lba + 1);
        err = atapi_host_read_data(dev, lba, n, ch.data);
        if (err != ESP_OK && dvd_css_sense(dev) && !reauth && V.disc && V.disc->css.ok) {
            /* 05/6F/03: the drive lost the authentication (a refused key resets it): once per stream */
            reauth = true;
            if (dvd_css_reauth(dev, &V.disc->css) == ESP_OK) {
                err = atapi_host_read_data(dev, lba, n, ch.data);
            }
        }
        if (err != ESP_OK && medium_error(dev)) {
            uint32_t bad = 0;
            if (!bad_since) {
                bad_since = esp_timer_get_time();
            }
            err = read_salvage(dev, lba, n, ch.data, &bad);
            if (err == ESP_OK && bad) {
                V.st.bad_sectors += bad;
                ESP_LOGW(TAG, "Unreadable: %"PRIu32" of %"PRIu32" sectors at LBA %"PRIu32" skipped", bad, n, lba);
            }
        }
        if (err == ESP_OK) {
            /* Every sector of a VOB is an MPEG pack: a stretch without any (unreadable, or blank: an unwritten area
             * of a recordable disc reads in places) that lasts BAD_GIVE_UP_US stops playback */
            bool packs = false;
            for (uint32_t i = 0; i < n && !packs; i++) {
                const uint8_t *p = ch.data + i * PACK;
                packs = !p[0] && !p[1] && p[2] == 1 && p[3] == 0xBA;
            }
            int64_t now = esp_timer_get_time();
            if (packs) {
                bad_since = 0;
            } else if (!bad_since) {
                bad_since = now;
            } else if (now - bad_since > BAD_GIVE_UP_US) {
                snprintf(V.error, sizeof(V.error), "disc unreadable from LBA %"PRIu32" (%"PRIu32" sectors skipped)",
                         lba, V.st.bad_sectors);
                ESP_LOGW(TAG, "%s", V.error);
                xQueueSend(V.free_chunks, &ch, 0);
                break;
            }
        }
        if (err != ESP_OK) {
            if (dvd_css_sense(dev)) {
                css_stop("Read refused", lba); /* 05/6F/03: scrambled sector, no authentication */
            } else {
                snprintf(V.error, sizeof(V.error), "read LBA %"PRIu32": %s", lba, esp_err_to_name(err));
            }
            xQueueSend(V.free_chunks, &ch, 0);
            break;
        }
        ch.len = n * PACK;
        ch.cell = cell;
        if (!V.title->scrambled) {
            uint32_t i = 0;
            while (i < n && !pack_scrambled(ch.data + i * PACK)) {
                i++;
            }
            if (i < n) {
                css_stop("Scrambled sector", lba + i); /* no key: the decoder would only show garbage */
                xQueueSend(V.free_chunks, &ch, 0);
                break;
            }
        } else {
            int64_t t0 = esp_timer_get_time();
            for (uint32_t i = 0; i < n; i++) {
                dvd_css_descramble(V.title->key, ch.data + i * PACK); /* CSS: before the demux */
            }
            V.st.us_css += esp_timer_get_time() - t0;
        }
        feed_audio(ch.data, ch.len);
        V.st.bytes += ch.len;
        lba += n;
        xQueueSend(V.full_chunks, &ch, portMAX_DELAY);
    }
}

static void reader_task(void *arg)
{
    atapi_fs_handle_t fs = disc_fs_get();
    atapi_fs_file_t *f = NULL;
    esp_err_t err = fs ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (fs && V.title_mode) {
        read_title();
        err = ESP_FAIL; /* done */
    } else if (fs) {
        err = atapi_fs_open(fs, V.path, &f);
    }
    if (err != ESP_OK && err != ESP_FAIL) {
        snprintf(V.error, sizeof(V.error), "open %s: %s", V.path, esp_err_to_name(err));
    }
    while (err == ESP_OK && !V.stop) {
        chunk_t c;
        if (xQueueReceive(V.free_chunks, &c, pdMS_TO_TICKS(200)) != pdTRUE) {
            continue;
        }
        size_t n = 0;
        err = atapi_fs_read(f, c.data, CHUNK_PACKS * PACK, &n);
        if (err != ESP_OK) {
            snprintf(V.error, sizeof(V.error), "read: %s", esp_err_to_name(err));
        }
        c.len = n;
        c.cell = -1;
        V.st.bytes += n;
        if (n == 0) {
            break;
        }
        xQueueSend(V.full_chunks, &c, portMAX_DELAY);
    }
    chunk_t end = {.data = NULL, .len = 0, .cell = -1};
    xQueueSend(V.full_chunks, &end, portMAX_DELAY);
    if (f) {
        atapi_fs_close(f);
    }
    if (fs) {
        disc_fs_put();
    }
    xSemaphoreGive(V.done);
    vTaskDeleteWithCaps(NULL); /* stack in PSRAM */
}

/* ------------------------------------------------------------------------ */
/* Decoder                                                                  */
/* ------------------------------------------------------------------------ */

static float floor16(float s)
{
    return (float)(int)(s * 16) / 16;
}

/** Scale and position of the picture on screen (the PPA scales in 1/16 steps), for the display and the menus */
static void picture_geometry(void)
{
    float sy = floor16(MIN((float)BOARD_LCD_V_RES / V.h, 4.0f));
    unsigned out_h = V.h * sy;
    float ar = V.aspect == 3 ? 16.0f / 9 : 4.0f / 3;
    float sx = floor16(out_h * ar / V.w);
    if (V.w * sx > BOARD_LCD_H_RES) {
        sx = floor16((float)BOARD_LCD_H_RES / V.w);
    }
    V.scale_x = sx;
    V.scale_y = sy;
    V.out_w = V.w * sx;
    V.out_h = out_h;
    V.out_x = (BOARD_LCD_H_RES - V.out_w) / 2 & ~1;
    V.out_y = (BOARD_LCD_V_RES - V.out_h) / 2 & ~1;
    dvd_menu_geometry(V.w, V.h, V.out_x, V.out_y, V.out_w, V.out_h);
}

/** Frame ids are index + 1, so the NULL id of a slot that was never set is recognizable */
static int fbuf_index(const mpeg2_fbuf_t *f)
{
    intptr_t id = f ? (intptr_t)f->id : 0;
    return (id >= 1 && id <= V.pool_n) ? id - 1 : -1;
}

/*
 * libmpeg2 reports which frame to display and which one it no longer references in info->display_fbuf and
 * info->discard_fbuf. The report is made when a picture starts (STATE_PICTURE: display the previous reference
 * picture, discard the one before), and mpeg2_set_buf() adds one for a B picture (display and discard the B frame
 * itself, before it is decoded). The info then stays unchanged through the picture's slices (and the second field),
 * so it must be handled exactly once: a discard handled twice frees a frame that may already be reused as the new
 * reference picture (corruption on motion).
 */
static int s_defer_disp = -1, s_defer_disc = -1; /* B picture: displayed once decoded completely */
static int s_refs;  /* reference pictures (I, P) decoded since the stream started */

static void display_frame(int idx)
{
    if (idx < 0) {
        return;
    }
    frame_ref(idx, REF_DISP);
    V.st.decoded++;
    if (V.stop || xQueueSend(V.display_q, &idx, portMAX_DELAY) != pdTRUE) {
        frame_unref(idx, REF_DISP);
    }
    if (V.st.decoded % 10 == 0) {
        vTaskDelay(1); /* let IDLE1 run (task watchdog) when the decoder is the bottleneck */
    }
}

static void discard_frame(int idx)
{
    if (idx >= 0) {
        frame_unref(idx, REF_DEC);
    }
}

static void flush_deferred(void)
{
    display_frame(s_defer_disp);
    discard_frame(s_defer_disc);
    s_defer_disp = s_defer_disc = -1;
}

/** Parse what libmpeg2 has. false: stop */
static bool run_parser(mpeg2dec_t *d, const mpeg2_info_t *info)
{
    for (;;) {
        int64_t t0 = esp_timer_get_time();
        mpeg2_state_t state = mpeg2_parse(d);
        V.st.us_decode += esp_timer_get_time() - t0;
        switch (state) {
        case STATE_BUFFER:
            return true;
        case STATE_SEQUENCE: {
            const mpeg2_sequence_t *s = info->sequence;
            if (s->width > MAX_W || s->height > MAX_H) {
                snprintf(V.error, sizeof(V.error), "%ux%u too large", s->width, s->height);
                return false;
            }
            V.w = s->width;
            V.h = s->height;
            V.chroma_w = s->chroma_width;
            V.chroma_h = s->chroma_height;
            V.period_us = s->frame_period / 27;
            /* sequence_display aspect: pixel_width/height give the sample aspect ratio */
            V.aspect = (s->pixel_width * s->picture_width * 9 > s->pixel_height * s->picture_height * 14) ? 3 : 2;
            picture_geometry();
            if (!V.repack_mode && mpeg2_convert(d, conv_packed, NULL) != 0) {
                snprintf(V.error, sizeof(V.error), "unsupported chroma format / width");
                return false;
            }
            mpeg2_custom_fbuf(d, 1); /* our frames hold the converted (packed) or planar pictures */
            break;
        }
        case STATE_PICTURE: {
            flush_deferred();                         /* the previous (B) picture is complete */
            display_frame(fbuf_index(info->display_fbuf)); /* previous reference picture */
            discard_frame(fbuf_index(info->discard_fbuf));
            const mpeg2_fbuf_t *disp0 = info->display_fbuf, *disc0 = info->discard_fbuf;
            int idx = frame_acquire();
            if (idx < 0) {
                snprintf(V.error, sizeof(V.error), "no free frame buffer");
                return false;
            }
            const mpeg2_picture_t *p = info->current_picture;
            V.frames[idx].fields = p->nb_fields ? p->nb_fields : 2;
            V.frames[idx].interlaced = !(p->flags & PIC_FLAG_PROGRESSIVE_FRAME);
            /* Behind schedule: don't decode B pictures (nothing refers to them) until the display has caught up */
            bool skip = (p->flags & PIC_MASK_CODING_TYPE) == PIC_FLAG_CODING_TYPE_B && !V.fast && !V.no_skip_b && V.showing &&
                        (V.lag >= LAG_SKIP || uxQueueMessagesWaiting(V.display_q) < LOW_WATER || V.av_behind);
            /* A stream that starts at a seek point or a cell: pictures whose reference pictures weren't decoded are
             * dropped (pictures before the first I; B pictures of an open GOP until 2 references). With our own
             * frame buffers a missing reference is a NULL pointer: the motion compensation crashed on them
             * (MINUSCULE S2, title 2 from 60 s). */
            int ctype = p->flags & PIC_MASK_CODING_TYPE;
            if (ctype == PIC_FLAG_CODING_TYPE_I || (ctype == PIC_FLAG_CODING_TYPE_P && s_refs > 0)) {
                s_refs++;
            } else if (s_refs < (ctype == PIC_FLAG_CODING_TYPE_B ? 2 : 1)) {
                skip = true;
                V.st.no_ref++;
            }
            mpeg2_skip(d, skip);
            V.frames[idx].skipped = skip;
            bool tags = (p->flags & PIC_FLAG_TAGS) != 0;
            V.frames[idx].tagged = tags && (p->tag & 0x80000000u);
            V.frames[idx].tag_ms = p->tag & 0x7FFFFFFF;
            V.frames[idx].has_pts = tags && p->tag2;
            V.frames[idx].pts = p->tag2;
            mpeg2_set_buf(d, V.frames[idx].buf, (void *)(intptr_t)(idx + 1));
            if (info->display_fbuf != disp0) {
                s_defer_disp = fbuf_index(info->display_fbuf);
            }
            if (info->discard_fbuf != disc0) {
                s_defer_disc = fbuf_index(info->discard_fbuf);
            }
            int type = p->flags & PIC_MASK_CODING_TYPE;
            V.st.n_type[type & 3]++;
            break;
        }
        case STATE_END:
        case STATE_INVALID_END:
            /* end of sequence: a fresh report (the last reference picture) */
            flush_deferred();
            display_frame(fbuf_index(info->display_fbuf));
            discard_frame(fbuf_index(info->discard_fbuf));
            break;
        default:
            break;
        }
        if (V.stop) {
            return false;
        }
    }
}

/** One stream (run by the decoder task) */
static void decode_stream(void)
{
    mpeg2dec_t *d = mpeg2_init();
    mpeg2_mt_enable(V.mt_ok && !V.no_mt && V.repack_mode); /* slices on both cores (not with the convert hook) */
    s_defer_disp = s_defer_disc = -1;
    s_refs = 0;
    const mpeg2_info_t *info = mpeg2_info(d);
    bool ok = d != NULL;
    bool warned_scrambled = false;
    while (ok) {
        chunk_t c;
        xQueueReceive(V.full_chunks, &c, portMAX_DELAY);
        if (!c.data) {
            static const uint8_t seq_end[4] = {0, 0, 1, 0xB7}; /* flushes the last picture */
            mpeg2_buffer(d, (uint8_t *)seq_end, (uint8_t *)seq_end + 4);
            run_parser(d, info);
            break;
        }
        for (uint32_t off = 0; ok && off + PACK <= c.len; off += PACK) {
            int64_t t0 = esp_timer_get_time();
            uint8_t *p = c.data + off;
            if (p[0] || p[1] || p[2] != 1 || p[3] != 0xBA) {
                continue;
            }
            uint32_t o = 14 + (p[13] & 7);
            const uint8_t *vid = NULL, *vid_end = NULL;
            while (o + 6 <= PACK && p[o] == 0 && p[o + 1] == 0 && p[o + 2] == 1) {
                uint8_t sid = p[o + 3];
                uint32_t len = (p[o + 4] << 8) | p[o + 5];
                if (o + 6 + len > PACK) {
                    break;
                }
                if (sid == 0xBF && len >= 33 && p[o + 6] == 0x01 && c.cell >= 0 && V.title) {
                    /* DSI packet of a navigation pack: DSI_GI c_eltm (cell elapsed time, BCD) at +29 */
                    const uint8_t *t = p + o + 6 + 29;
                    unsigned fps = (t[3] >> 6) == 3 ? 30 : 25;
#define BCD(b) (((b) >> 4) * 10 + ((b) & 15))
                    uint32_t ms = ((BCD(t[0]) * 60 + BCD(t[1])) * 60 + BCD(t[2])) * 1000 + BCD(t[3] & 0x3F) * 1000 / fps;
#undef BCD
                    V.nav_ms = V.title->cells[c.cell].start_ms + ms;
                    V.nav_pending = true;
                }
                if (sid == 0xBF && len > 1 && p[o + 6] == 0x00 && c.cell >= 0) {
                    dvd_menu_pci(p + o + 7, len - 1); /* PCI packet of a navigation pack: buttons */
                }
                if (sid == 0xBD && len >= 4 && c.cell >= 0) {
                    /* private stream 1: subpicture streams are sub-streams 0x20-0x3F */
                    uint32_t h = o + 9 + p[o + 8];
                    uint8_t spu = dvd_menu_spu_id();
                    if (spu && h < o + 6 + len && p[h] == spu) {
                        dvd_menu_spu_packet(p + h + 1, o + 6 + len - h - 1, (p[o + 7] & 0x80) != 0);
                    }
                }
                uint32_t pts = 0;
                bool has_pts = sid == 0xE0 && pes_pts(p + o, len, &pts);
                if (sid == 0xE0 && (has_pts || V.nav_pending)) {
                    /* the next picture starting in this packet: title time (bit 31: from a navigation pack), PTS */
                    mpeg2_tag_picture(d, V.nav_pending ? (V.nav_ms | 0x80000000u) : 0, has_pts ? pts : 0);
                    V.nav_pending = false;
                }
                if (sid == 0xE0 && len >= 3) {
                    if ((p[o + 6] & 0x30) && !warned_scrambled) {
                        ESP_LOGW(TAG, "Video is CSS-scrambled: not supported");
                        warned_scrambled = true;
                    }
                    vid = p + o + 9 + p[o + 8];
                    vid_end = p + o + 6 + len;
                }
                o += 6 + len;
            }
            V.st.us_demux += esp_timer_get_time() - t0;
            if (vid && vid < vid_end) {
                mpeg2_buffer(d, (uint8_t *)vid, (uint8_t *)vid_end);
                ok = run_parser(d, info);
            }
        }
        xQueueSend(V.free_chunks, &c, portMAX_DELAY);
        ok = ok && !V.stop;
    }
    mpeg2_mt_enable(0); /* waits for the worker: no frame is written after this */
    int end = -1;
    V.dec_done = true;
    xQueueSend(V.display_q, &end, portMAX_DELAY);
    if (d) {
        mpeg2_close(d);
    }
    if (!ok && !V.stop) {
        V.stop = true; /* error: stop the reader too */
    }
    /* drain the reader if it's still running */
    chunk_t c;
    while (xQueueReceive(V.full_chunks, &c, pdMS_TO_TICKS(500)) == pdTRUE && c.data) {
        xQueueSend(V.free_chunks, &c, 0);
    }
    xSemaphoreGive(V.done);
}

/*
 * The decoder task stays: its stack must be DMA-capable internal RAM (the PIE IDCT's scratch data), which is
 * short and fragments. Created at every start, it once found no free block large enough after the display task's
 * stack had taken part of the largest one ("no internal RAM for the decoder task").
 */
static TaskHandle_t s_dec_task;

static void decoder_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        decode_stream();
    }
}

/* ------------------------------------------------------------------------ */
/* Display                                                                  */
/* ------------------------------------------------------------------------ */

/*
 * libmpeg2 "convert" hook: called after every decoded macroblock row (16 lines) with the planar data still in cache,
 * it writes the Espressif packed YUV420 the PPA takes (even lines: U Y Y, odd lines: V Y Y per 2 pixels) into the
 * frame buffer of the picture. libmpeg2 keeps its own planar reference pictures, and decodes B pictures into a
 * 32-line buffer only, so B pictures never write a full planar frame to PSRAM.
 *
 * Field pictures are converted one field at a time: their lines are every other frame line, and each frame line
 * takes the chroma of its own field (U for the top field's lines, V for the bottom field's).
 */
typedef struct {
    unsigned width;
    unsigned src_stride;    /* luma line stride of the source: width, or 2 x width for a field */
    bool chroma420;
    uint8_t *out;
    unsigned line0, step;   /* frame line of the first source line, frame lines per source line */
} conv_t;

static void conv_start(void *_id, const mpeg2_fbuf_t *fbuf, const mpeg2_picture_t *pic, const mpeg2_gop_t *gop)
{
    conv_t *c = _id;
    c->out = fbuf->buf[0];
    c->src_stride = c->width;
    c->line0 = 0;
    c->step = 1;
    if (pic->nb_fields == 1) {
        c->src_stride <<= 1;
        c->step = 2;
        c->line0 = (pic->flags & PIC_FLAG_TOP_FIELD_FIRST) ? 0 : 1;
    }
}

/* 8 pixels: 2 Y words + 1 chroma word (4 samples) -> 3 words of C Y Y C Y Y C Y Y C Y Y */
static void conv_copy(void *_id, uint8_t *const *src, unsigned v_offset)
{
    const conv_t *c = _id;
    int64_t t0 = esp_timer_get_time();
    const unsigned w = c->width, out_stride = w * 3 / 2, uv_stride = c->src_stride >> 1;
    for (unsigned i = 0; i < 16; i++) {
        unsigned line = c->line0 + (v_offset + i) * c->step;
        const uint32_t *y = (const uint32_t *)(src[0] + i * c->src_stride);
        const uint32_t *ch = (const uint32_t *)(src[(line & 1) ? 2 : 1] + (c->chroma420 ? i >> 1 : i) * uv_stride);
        uint32_t *o = (uint32_t *)(c->out + line * out_stride);
        for (unsigned x = 0; x < w; x += 8) {
            uint32_t a = *y++, b = *y++, k = *ch++;
            o[0] = (k & 0xFF) | ((a & 0xFFFF) << 8) | ((k & 0xFF00) << 16);
            o[1] = (a >> 16) | (k & 0xFF0000) | (b << 24);
            o[2] = ((b >> 8) & 0xFF) | ((k >> 24) << 8) | (b & 0xFFFF0000);
            o += 3;
        }
    }
    V.st.us_repack += esp_timer_get_time() - t0;
}

static int conv_packed(int stage, void *id, const mpeg2_sequence_t *seq, int stride, uint32_t accel, void *arg,
                       mpeg2_convert_init_t *result)
{
    if (seq->chroma_width == seq->width || (seq->width & 7)) {
        return 1; /* 4:4:4, or a width the word loop can't do */
    }
    if (stage == MPEG2_CONVERT_STRIDE) {
        return stride;
    }
    conv_t *c = id;
    if (c) {
        c->width = seq->width;
        c->chroma420 = seq->chroma_height < seq->height;
        result->buf_size[0] = seq->width * seq->height * 3 / 2;
        result->buf_size[1] = result->buf_size[2] = 0;
        result->start = conv_start;
        result->copy = conv_copy;
    } else {
        result->id_size = sizeof(conv_t);
    }
    return 0;
}

/* Repack mode: planar I420 -> packed (as conv_copy, for a whole frame), on the display core */
static void repack(const frame_t *f, uint8_t *out)
{
    const unsigned w = V.w, h = V.h, cw = V.chroma_w;
    for (unsigned y = 0; y < h; y += 2) {
        const uint32_t *y0 = (const uint32_t *)(f->buf[0] + y * w), *y1 = (const uint32_t *)((const uint8_t *)y0 + w);
        const uint32_t *u = (const uint32_t *)(f->buf[1] + (y / 2) * cw);
        const uint32_t *v = (const uint32_t *)(f->buf[2] + (y / 2) * cw);
        uint32_t *o0 = (uint32_t *)(out + (size_t)y * w * 3 / 2), *o1 = (uint32_t *)((uint8_t *)o0 + w * 3 / 2);
        for (unsigned x = 0; x < w; x += 8) {
            uint32_t a = *y0++, b = *y0++, c = *u++;
            o0[0] = (c & 0xFF) | ((a & 0xFFFF) << 8) | ((c & 0xFF00) << 16);
            o0[1] = (a >> 16) | (c & 0xFF0000) | (b << 24);
            o0[2] = ((b >> 8) & 0xFF) | ((c >> 24) << 8) | (b & 0xFFFF0000);
            o0 += 3;
            a = *y1++;
            b = *y1++;
            c = *v++;
            o1[0] = (c & 0xFF) | ((a & 0xFFFF) << 8) | ((c & 0xFF00) << 16);
            o1[1] = (a >> 16) | (c & 0xFF0000) | (b << 24);
            o1[2] = ((b >> 8) & 0xFF) | ((c >> 24) << 8) | (b & 0xFFFF0000);
            o1 += 3;
        }
    }
}

/* Byte-wise averages of 4 pixels in a word: rounded down / up */
static inline uint32_t avg_dn(uint32_t a, uint32_t b)
{
    return (a & b) + (((a ^ b) >> 1) & 0x7F7F7F7F);
}

static inline uint32_t avg_up(uint32_t a, uint32_t b)
{
    return (a | b) - (((a ^ b) >> 1) & 0x7F7F7F7F);
}

/** Vertical [1 2 1] / 4 (one rounding down, one up: no bias) */
static inline uint32_t blend(uint32_t above, uint32_t line, uint32_t below)
{
    return avg_up(avg_dn(above, below), line);
}

/*
 * Repack with a linear blend deinterlace, for interlaced pictures: each line becomes 1/4 the line above + 1/2 itself
 * + 1/4 the line below, the neighbours being lines of the other field. Combing disappears; vertical detail and fast
 * motion get a little soft (a ghost of the other field). The chroma rows of interlaced 4:2:0 alternate between the
 * fields too: blended the same way. The neighbour lines are in cache (each line is read from PSRAM once, as in
 * repack()): it only adds ALU work on the display core.
 */
static void repack_deint(const frame_t *f, uint8_t *out)
{
    const unsigned w = V.w, h = V.h, cw = V.chroma_w, ch = V.chroma_h;
    const uint8_t *Y = f->buf[0], *U = f->buf[1], *Vp = f->buf[2];
    for (unsigned y = 0; y < h; y += 2) {
        const uint32_t *ya = (const uint32_t *)(Y + (y ? y - 1 : 0) * w);       /* above y */
        const uint32_t *y0 = (const uint32_t *)(Y + y * w);
        const uint32_t *y1 = (const uint32_t *)(Y + (y + 1) * w);
        const uint32_t *yb = (const uint32_t *)(Y + (y + 2 < h ? y + 2 : y + 1) * w); /* below y + 1 */
        unsigned c = y / 2, cu = c ? c - 1 : 0, cd = c + 1 < ch ? c + 1 : c;
        const uint32_t *ua = (const uint32_t *)(U + cu * cw), *u0 = (const uint32_t *)(U + c * cw);
        const uint32_t *ub = (const uint32_t *)(U + cd * cw);
        const uint32_t *va = (const uint32_t *)(Vp + cu * cw), *v0 = (const uint32_t *)(Vp + c * cw);
        const uint32_t *vb = (const uint32_t *)(Vp + cd * cw);
        uint32_t *o0 = (uint32_t *)(out + (size_t)y * w * 3 / 2), *o1 = (uint32_t *)((uint8_t *)o0 + w * 3 / 2);
        for (unsigned x = 0; x < w; x += 8) {
            uint32_t pa0 = *ya++, pa1 = *ya++, p00 = *y0++, p01 = *y0++, p10 = *y1++, p11 = *y1++;
            uint32_t pb0 = *yb++, pb1 = *yb++;
            uint32_t a = blend(pa0, p00, p10), b = blend(pa1, p01, p11);
            uint32_t k = blend(*ua++, *u0++, *ub++);
            o0[0] = (k & 0xFF) | ((a & 0xFFFF) << 8) | ((k & 0xFF00) << 16);
            o0[1] = (a >> 16) | (k & 0xFF0000) | (b << 24);
            o0[2] = ((b >> 8) & 0xFF) | ((k >> 24) << 8) | (b & 0xFFFF0000);
            o0 += 3;
            a = blend(p00, p10, pb0);
            b = blend(p01, p11, pb1);
            k = blend(*va++, *v0++, *vb++);
            o1[0] = (k & 0xFF) | ((a & 0xFFFF) << 8) | ((k & 0xFF00) << 16);
            o1[1] = (a >> 16) | (k & 0xFF0000) | (b << 24);
            o1[2] = ((b >> 8) & 0xFF) | ((k >> 24) << 8) | (b & 0xFFFF0000);
            o1 += 3;
        }
    }
}

static void show(const frame_t *f, void *fb)
{
    const uint8_t *in = f->buf[0];
    if (V.repack_mode) {
        int64_t t0 = esp_timer_get_time();
        if (f->interlaced && !V.no_deint) {
            repack_deint(f, V.packed);
            V.st.interlaced++;
        } else {
            repack(f, V.packed);
        }
        V.st.us_repack += esp_timer_get_time() - t0;
        in = V.packed;
    }
    int64_t t1 = esp_timer_get_time();

    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = in, .pic_w = V.w, .pic_h = V.h, .block_w = V.w, .block_h = V.h,
            .srm_cm = PPA_SRM_COLOR_MODE_YUV420, .yuv_range = PPA_COLOR_RANGE_LIMIT, .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
        },
        .out = {
            .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
            .block_offset_x = V.out_x, .block_offset_y = V.out_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = V.scale_x,
        .scale_y = V.scale_y,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_scale_rotate_mirror(V.ppa_srm, &op);
    if (err != ESP_OK && !V.error[0]) {
        snprintf(V.error, sizeof(V.error), "PPA: %s", esp_err_to_name(err));
    }
    V.st.us_ppa += esp_timer_get_time() - t1;
}

static void clear_screen(void *fb)
{
    ppa_fill_oper_config_t fill = {
        .out = {
            .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES, .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
        },
        .fill_block_w = BOARD_LCD_H_RES, .fill_block_h = BOARD_LCD_V_RES,
        .fill_argb_color = {.val = 0xFF000000},
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    ppa_do_fill(V.ppa_fill, &fill);
}

/** Refresh rate for a frame period: twice the frame rate (each frame shown for 2 fields, or 3 with pulldown) */
static float refresh_for(uint32_t period_us)
{
    float fps = 1e6f / period_us;
    if (fps > 24.5f && fps < 25.5f) {
        return 50.0f;
    }
    return 60000.0f / 1001; /* NTSC, and 23.976 film (3:2 pulldown with repeat_first_field) */
}

/** Wait until the refresh counter reaches @p target (woken by the panel's frame interrupt) */
static void wait_refresh(uint32_t target)
{
    while ((int32_t)(board_lcd_refresh_count() - target) < 0) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
    }
}

/** The overlay over the bar rows of @p fb (in place), translucent */
static void blend_overlay(void *fb)
{
    ppa_blend_oper_config_t op = {
        .in_bg = {
            .buffer = fb, .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
            .block_w = BOARD_LCD_H_RES, .block_h = V.ov_h, .block_offset_x = 0, .block_offset_y = V.ov_y,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .in_fg = {
            .buffer = V.ov_buf, .pic_w = BOARD_LCD_H_RES, .pic_h = V.ov_h,
            .block_w = BOARD_LCD_H_RES, .block_h = V.ov_h, .block_offset_x = 0, .block_offset_y = 0,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES, .block_offset_x = 0, .block_offset_y = V.ov_y,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .bg_alpha_update_mode = PPA_ALPHA_NO_CHANGE,
        .fg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
        .fg_alpha_fix_val = 215,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_blend(V.ppa_blend, &op);
    if (err != ESP_OK && !V.error[0]) {
        snprintf(V.error, sizeof(V.error), "PPA blend: %s", esp_err_to_name(err));
    }
}

/** The menu's subpicture with the button highlight (ARGB8888, per-pixel alpha) over @p fb */
static void blend_menu(void *fb)
{
    const uint32_t *px;
    int x, y, w, h, n;
    const dvd_sprite_band_t *bands;
    if (!dvd_menu_sprite_lock(&px, &x, &y, &w, &h, &bands, &n)) {
        return;
    }
    int64_t t0 = esp_timer_get_time();
    const dvd_sprite_band_t whole = {0, 0, w, h};
    if (V.menu_full) { /* test: the whole sprite, as before the bands */
        bands = &whole;
        n = 1;
    }
    esp_err_t err = ESP_OK;
    /* Only where the sprite has something: the whole sprite is mostly transparent, and blending all of it
     * (990x572 ARGB8888 over RGB565, ~4.5 MB of PSRAM traffic) made menu videos stutter */
    for (int i = 0; i < n && err == ESP_OK; i++) {
        const dvd_sprite_band_t *b = &bands[i];
        ppa_blend_oper_config_t op = {
            .in_bg = {
                .buffer = fb, .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
                .block_w = b->w, .block_h = b->h, .block_offset_x = x + b->x, .block_offset_y = y + b->y,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .in_fg = {
                .buffer = px, .pic_w = w, .pic_h = h, .block_w = b->w, .block_h = b->h,
                .block_offset_x = b->x, .block_offset_y = b->y,
                .blend_cm = PPA_BLEND_COLOR_MODE_ARGB8888,
            },
            .out = {
                .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
                .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
                .block_offset_x = x + b->x, .block_offset_y = y + b->y,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .bg_alpha_update_mode = PPA_ALPHA_NO_CHANGE,
            .fg_alpha_update_mode = PPA_ALPHA_NO_CHANGE,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        err = ppa_do_blend(V.ppa_blend, &op);
    }
    dvd_menu_sprite_unlock();
    V.st.us_menu += esp_timer_get_time() - t0;
    V.st.n_menu++;
    if (err != ESP_OK && !V.error[0]) {
        snprintf(V.error, sizeof(V.error), "PPA menu blend: %s", esp_err_to_name(err));
    }
}

/* The panel's 3 frame buffers and their state (display task only) */
static struct {
    esp_lcd_panel_handle_t panel;
    void *fbs[3];
    int shown;
    uint32_t free_at[3];     /* refresh count from which buffer i is certainly not scanned any more */
    uint32_t ov_seen;        /* overlay generation in the picture on screen */
    bool ov_in[3];           /* buffer i has the overlay in it (also over the borders around the picture) */
    int16_t rect[3][4];      /* picture rectangle last drawn into buffer i: outside it, the buffer is black */
} D;

/** Black rows (the bar's, over the borders the picture doesn't cover) */
static void clear_rows(void *fb, int y, int h)
{
    ppa_fill_oper_config_t fill = {
        .out = {
            .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES, .block_offset_x = 0, .block_offset_y = y,
            .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
        },
        .fill_block_w = BOARD_LCD_H_RES, .fill_block_h = h,
        .fill_argb_color = {.val = 0xFF000000},
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    ppa_do_fill(V.ppa_fill, &fill);
}

/** Draw @p f (+ the overlay) into the next buffer; returns it (flip with flip()) */
static int compose(const frame_t *f)
{
    int back = (D.shown + 1) % 3;
    wait_refresh(D.free_at[back]);
    bool ov = V.ov_visible && V.ov_buf;
    const int16_t rect[4] = {V.out_x, V.out_y, V.out_w, V.out_h};
    if (memcmp(rect, D.rect[back], sizeof(rect)) != 0) {
        /* another picture size or aspect (a 4:3 title after a 16:9 menu): the borders still hold old pictures */
        clear_screen(D.fbs[back]);
        memcpy(D.rect[back], rect, sizeof(rect));
        D.ov_in[back] = false;
    }
    if (!ov && D.ov_in[back]) {
        clear_rows(D.fbs[back], V.ov_y, V.ov_h); /* the picture doesn't cover the borders: remove the old bar */
    }
    D.ov_seen = V.ov_gen;
    show(f, D.fbs[back]);
    blend_menu(D.fbs[back]);
    if (ov) {
        blend_overlay(D.fbs[back]);
    }
    D.ov_in[back] = ov;
    return back;
}

/** Flip @p back in now (takes effect at the end of the frame being sent); returns the refresh count before */
static uint32_t flip(int back)
{
    /* The DMA takes the new buffer when the frame being sent ends. If that happened between c0 and c1, the flip
     * may already be in effect, or only at the next end: assume the later one. */
    uint32_t c0 = board_lcd_refresh_count();
    esp_lcd_panel_draw_bitmap(D.panel, 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, D.fbs[back]);
    uint32_t c1 = board_lcd_refresh_count();
    D.free_at[D.shown] = c0 + (c1 == c0 ? 1 : 2);
    D.shown = back;
    return c0;
}

static void display_task(void *arg)
{
    D.panel = board_lcd_panel();
    esp_lcd_dpi_panel_get_frame_buffer(D.panel, 3, &D.fbs[0], &D.fbs[1], &D.fbs[2]);
    if (!V.seamless) {
        for (int i = 0; i < 3; i++) {
            clear_screen(D.fbs[i]);
            D.free_at[i] = 0;
            D.ov_in[i] = false;
            memset(D.rect[i], 0, sizeof(D.rect[i]));
        }
        D.shown = 0;
    } /* else the last picture stays on screen until the first new one */
    board_lcd_refresh_notify(xTaskGetCurrentTaskHandle());
    /*
     * Triple buffering: the panel scans one buffer, the next may be waiting to be flipped in, the PPA draws into
     * the third. The refresh counter counts frames the panel has received; while it is N, frame N+1 is being sent.
     * A flip (draw_bitmap with a frame buffer) takes effect when the frame being sent ends. So a picture due to be
     * on screen from count S is flipped in while the count is S-1. The picture on screen stays referenced (held)
     * until the next one replaces it: when paused, or when the overlay changes between pictures, it is drawn again
     * with the new overlay.
     */
    /* pre-roll: let the decoder fill the queue first (or until the end of a short stream, or a still picture with
     * sound: the audio buffer fills up first, then holds the reader back until the sound plays) */
    int64_t t_pre = esp_timer_get_time();
    while (!V.stop && !V.fast && !V.dec_done && !dvd_audio_nearly_full() &&
           uxQueueMessagesWaiting(V.display_q) < (UBaseType_t)V.preroll &&
           esp_timer_get_time() - t_pre < PREROLL_MAX_MS * 1000LL) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    V.st.preroll_ms = (esp_timer_get_time() - t_pre) / 1000;
    V.showing = true;
    uint32_t show_at = 0;
    bool started = false, was_paused = false, audio_started = false;
    int held = -1;
    for (;;) {
        if (V.paused && !V.stop) {
            was_paused = true;
            if (held >= 0 && V.ov_gen != D.ov_seen && !V.nodisp) {
                flip(compose(&V.frames[held]));
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        if (was_paused) {
            was_paused = false;
            show_at = board_lcd_refresh_count() + 2; /* continue from now */
        }
        int idx;
        if (xQueueReceive(V.display_q, &idx, pdMS_TO_TICKS(40)) != pdTRUE) {
            if (held >= 0 && V.ov_gen != D.ov_seen && !V.nodisp && !V.stop) {
                flip(compose(&V.frames[held])); /* waiting for the decoder: the overlay still follows */
            }
            continue;
        }
        if (idx < 0) {
            if (V.title_mode && !V.stop) {
                /* End of the stream: the last picture stays up (a still, a menu) with the overlays following, until
                 * the VM decides what comes next. The sound plays out first (a still picture with music: the whole
                 * cell's sound comes after its only picture) */
                while (!V.stop && dvd_audio_playing_out()) {
                    if (held >= 0 && V.ov_gen != D.ov_seen && !V.nodisp) {
                        flip(compose(&V.frames[held]));
                    }
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                }
                V.eos = true;
                video_cmd(VCMD_EOS, (int)V.play_gen, 0);
                while (!V.stop) {
                    if (held >= 0 && V.ov_gen != D.ov_seen && !V.nodisp) {
                        flip(compose(&V.frames[held]));
                    }
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                }
            }
            break;
        }
        frame_t *f = &V.frames[idx];
        if (!started) {
            V.refresh_hz = board_lcd_set_refresh(refresh_for(V.period_us));
            started = true;
            show_at = board_lcd_refresh_count() + 3;
        }
        if (!V.fast) {
            int32_t lag = (int32_t)(board_lcd_refresh_count() - (show_at - 1));
            if (lag > RESYNC_REFRESHES) {
                V.st.resync++; /* hopelessly behind (or a stall): restart the timeline */
                show_at = board_lcd_refresh_count() + 2;
                lag = 0;
            }
            V.lag = lag;
        }
        if (f->tagged) {
            V.pos_ms = f->tag_ms;
        } else if (V.period_us) {
            V.pos_ms += V.period_us * f->fields / 2 / 1000;
        }
        V.st.displayed++;
        if (f->skipped || V.stop || V.nodisp) {
            if (f->skipped) {
                V.st.skipped++;
                show_at += f->fields; /* the previous picture stays on for this one's time */
            }
            frame_unref(idx, REF_DISP);
            continue;
        }
        if (!V.fast && f->has_pts) {
            uint32_t a;
            if (!audio_started) {
                dvd_audio_go(f->pts); /* the sound starts with the first picture */
                audio_started = true;
            } else if (dvd_audio_clock(&a)) {
                /* A/V sync: compare the picture's time with the sound at the refresh it is due */
                int32_t until_ms = (int32_t)(show_at - board_lcd_refresh_count()) * 1000 / (int32_t)(V.refresh_hz + 0.5f);
                int32_t diff = (int32_t)(f->pts - a) / 90 - until_ms; /* > 0: picture early */
                if (diff > -2000 && diff < 2000) { /* larger: a time stamp discontinuity, ignore */
                    if (diff > AV_TOLERANCE_MS) {
                        show_at++;     /* one refresh later */
                        V.st.av_hold++;
                    } else if (diff < -AV_TOLERANCE_MS &&
                               (int32_t)(show_at - 1 - board_lcd_refresh_count()) > 1) {
                        show_at--;     /* one refresh earlier */
                        V.st.av_advance++;
                    }
                    V.av_behind = diff < -2 * AV_TOLERANCE_MS;
                    V.av_diff_ms = diff;
                }
            }
        }
        int back = compose(f);
        if (!V.fast) {
            if ((int32_t)(board_lcd_refresh_count() - (show_at - 1)) > 0) {
                V.st.late++;
                if (V.no_skip_b) {
                    /* without skipping: flip now and continue the cadence from here (the video falls behind) */
                    show_at = board_lcd_refresh_count() + 1;
                } /* with skipping: flip now, the timeline stays; skipped B pictures catch up */
            }
            wait_refresh(show_at - 1);
        }
        uint32_t c0 = flip(back);
        show_at = (V.fast ? c0 + 1 : show_at) + f->fields;
        if (held >= 0) {
            frame_unref(held, REF_DISP);
        }
        held = idx;
    }
    if (held >= 0) {
        frame_unref(held, REF_DISP);
    }
    board_lcd_refresh_notify(NULL);
    if (!V.keep_ui) {
        board_lcd_set_refresh(0); /* panel default (a seek keeps the video rate) */
    }
    xSemaphoreGive(V.done);
    vTaskDeleteWithCaps(NULL); /* stack in PSRAM */
}

/* ------------------------------------------------------------------------ */
/* Control                                                                  */
/* ------------------------------------------------------------------------ */

static void (*s_ui_enter)(void), (*s_ui_leave)(void);
static void leave_ui(void);

void video_set_ui_hooks(void (*enter)(void), void (*leave)(void))
{
    s_ui_enter = enter;
    s_ui_leave = leave;
}

/** Back to the normal UI (if it is in video mode) */
static void leave_ui(void)
{
    if (!V.ui_video) {
        return;
    }
    V.ui_video = false;
    if (s_ui_leave) {
        s_ui_leave();
    } else {
        lvgl_port_lock(0);
        lvgl_port_resume();
        lv_obj_invalidate(lv_screen_active());
        lvgl_port_unlock();
    }
}

static void control_task(void *arg)
{
    if (!V.ui_video) {
        V.ui_video = true;
        if (s_ui_enter) {
            s_ui_enter(); /* the UI stops drawing to the panel (it may render the overlay) */
        } else {
            lvgl_port_lock(0);
            lvgl_port_stop();
            lvgl_port_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(50)); /* a flush in progress */
    }
    V.keep_ui = false;

    for (int i = 0; i < N_CHUNKS; i++) {
        chunk_t c = {.data = V.chunk_mem + i * CHUNK_PACKS * PACK};
        xQueueSend(V.free_chunks, &c, 0);
    }
    V.t_start = V.t_last = esp_timer_get_time();
    /* the stream's tasks have their stacks in PSRAM: DMA-capable internal RAM is short (the USB host, Ethernet and
     * ESP-Hosted need it), and they never write to flash */
    xTaskCreatePinnedToCoreWithCaps(display_task, "vdisp", 4096, NULL, 6, NULL, 0, MALLOC_CAP_SPIRAM);
    if (s_dec_task) { /* the decoder (core 1, created at init) */
        xTaskNotifyGive(s_dec_task);
    } else {
        snprintf(V.error, sizeof(V.error), "no internal RAM for the decoder task");
        ESP_LOGE(TAG, "%s", V.error);
        V.stop = true;
        int end = -1;
        xQueueSend(V.display_q, &end, 0); /* lets the display task end */
        xSemaphoreGive(V.done);            /* in place of the decoder */
    }
    xTaskCreatePinnedToCoreWithCaps(reader_task, "vread", 4096, NULL, 7, NULL, 0, MALLOC_CAP_SPIRAM);
    for (int i = 0; i < 3; i++) {
        xSemaphoreTake(V.done, portMAX_DELAY);
    }
    int64_t secs = (esp_timer_get_time() - V.t_start) / 1000000;
    ESP_LOGI(TAG, "Stopped after %"PRId64" s: %"PRIu32" frames decoded, %"PRIu32" displayed, %"PRIu32" late, "
             "%"PRIu32" unreadable sectors skipped%s%s", secs, V.st.decoded, V.st.displayed, V.st.late,
             V.st.bad_sectors, V.error[0] ? ", error: " : "", V.error);

    xQueueReset(V.free_chunks);
    xQueueReset(V.full_chunks);
    xQueueReset(V.display_q);
    bool keep = V.keep_ui;
    dvd_audio_stop(keep); /* a seek keeps the 48 kHz rate */
    V.running = false;
    V.paused = false;
    if (!keep) {
        leave_ui();
    }
    vTaskDeleteWithCaps(NULL); /* stack in PSRAM */
}

static esp_err_t init_once(void)
{
    if (V.done) {
        return ESP_OK;
    }
    V.chunk_mem = heap_caps_malloc(N_CHUNKS * CHUNK_PACKS * PACK, MALLOC_CAP_SPIRAM);
    if (!V.chunk_mem) {
        return ESP_ERR_NO_MEM;
    }
    const size_t frame_size = MAX_W * MAX_H * 3 / 2;
    V.packed = heap_caps_aligned_alloc(128, frame_size, MALLOC_CAP_SPIRAM); /* repack mode's PPA input */
    V.repack_mode = V.packed != NULL;
    while (V.pool_n < MAX_POOL &&
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > POOL_RESERVE + frame_size + 2 * 1024 * 1024 /* libmpeg2 */) {
        uint8_t *b = heap_caps_aligned_alloc(128, frame_size, MALLOC_CAP_SPIRAM); /* packed picture */
        if (!b) {
            break;
        }
        frame_t *f = &V.frames[V.pool_n++];
        f->buf[0] = b;
        f->buf[1] = b + MAX_W * MAX_H; /* unused (converted pictures are packed) */
        f->buf[2] = b + MAX_W * MAX_H * 5 / 4;
    }
    if (V.pool_n < FRAMES_HELD + 4) {
        return ESP_ERR_NO_MEM;
    }
    const int queue_len = V.pool_n - FRAMES_HELD;
    V.preroll = queue_len * 3 / 4;
    ESP_LOGI(TAG, "%d frame buffers (%u KB), display queue %d, pre-roll %d", V.pool_n,
             (unsigned)(V.pool_n * frame_size / 1024), queue_len, V.preroll);
    V.free_chunks = xQueueCreate(N_CHUNKS, sizeof(chunk_t));
    V.full_chunks = xQueueCreate(N_CHUNKS + 1, sizeof(chunk_t));
    V.display_q = xQueueCreate(queue_len + 1, sizeof(int));
    V.free_frames = xSemaphoreCreateCounting(V.pool_n, V.pool_n);
    V.frame_lock = xSemaphoreCreateMutex();
    const ppa_client_config_t srm = {.oper_type = PPA_OPERATION_SRM};
    const ppa_client_config_t fill = {.oper_type = PPA_OPERATION_FILL};
    ESP_RETURN_ON_ERROR(ppa_register_client(&srm, &V.ppa_srm), TAG, "PPA SRM");
    ESP_RETURN_ON_ERROR(ppa_register_client(&fill, &V.ppa_fill), TAG, "PPA fill");
    const ppa_client_config_t blend = {.oper_type = PPA_OPERATION_BLEND};
    ESP_RETURN_ON_ERROR(ppa_register_client(&blend, &V.ppa_blend), TAG, "PPA blend");
    V.done = xSemaphoreCreateCounting(3, 0);
    return ESP_OK;
}

static void loader_task(void *arg);

void video_init(void)
{
    /* The decoder's and the slice worker's stacks hold the PIE IDCT's scratch data: PIE can't store to LP SRAM,
     * which a plain internal allocation may return, so they were in DMA-capable internal RAM. That RAM is what the
     * USB host, Ethernet and ESP-Hosted need too, and it ran out (7.7 KB free in blocks of <= 1 KB: the decoder task
     * couldn't be created, the USB host couldn't re-claim the drive). PSRAM works for PIE stores and was measured as
     * fast (decoder 73 % / worker 60 % vs 79 % / 65 % with internal stacks): both stacks are in PSRAM (the tasks
     * never write to flash). Created at boot all the same. */
    /* decoder: priority 1, below LVGL (2, same core): the UI and touch stay responsive while the decoder is busy */
    if (xTaskCreatePinnedToCoreWithCaps(decoder_task, "vdec", 4096, NULL, 1, &s_dec_task, 1, /* ~1.1 KB used */
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "No internal RAM for the decoder task");
        s_dec_task = NULL;
    }
    /* slice worker on core 0, below the display, audio and reader tasks */
    V.mt_ok = mpeg2_mt_init(0, 2) == 0;
    if (!V.mt_ok) {
        ESP_LOGW(TAG, "No slice worker: decoding on one core");
    }
    /* background loading of the title sets (reads the disc and authenticates: stack in PSRAM, no flash writes) */
    xTaskCreatePinnedToCoreWithCaps(loader_task, "dvd_load", 4096, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM);
}

/** Stop playback and wait until it has stopped (up to 3 s) */
static void stop_and_wait_keep(bool keep_ui)
{
    V.keep_ui = keep_ui && V.running;
    V.stop = true;
    for (int i = 0; i < 150 && V.running; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void stop_and_wait(void)
{
    stop_and_wait_keep(false);
}

/** Read the DVD's title list if this disc's isn't loaded yet (a new disc also resets the VM) */
static esp_err_t dvd_ensure(void)
{
    if (V.disc && V.disc_gen && V.disc_gen == disc_fs_generation()) {
        return ESP_OK; /* current: no need for the file system (the reader holds it while playing) */
    }
    atapi_fs_handle_t fs = disc_fs_get();
    if (!fs) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = ESP_OK;
    if (!V.disc) {
        V.disc = heap_caps_calloc(1, sizeof(*V.disc), MALLOC_CAP_SPIRAM);
    }
    err = V.disc ? dvd_open(fs, V.disc) : ESP_ERR_NO_MEM;
    V.disc_gen = err == ESP_OK ? disc_fs_generation() : 0;
    disc_fs_put();
    if (err == ESP_OK) {
        V.title = NULL;
        err = dvd_vm_reset(V.disc);
    }
    return err;
}

static esp_err_t start_common(bool fast);

/** Audio sub-stream of the PGC: the VM's audio stream if available, else the first available one */
static void start_audio(const dvd_pgc_t *t)
{
    if (V.no_audio) {
        dvd_audio_stop(false); /* test: video only */
        return;
    }
    int s = dvd_vm_audio_stream();
    if (s >= 8 || !(t->audio_ctl[s] & 0x8000)) {
        for (s = 0; s < 8 && !(t->audio_ctl[s] & 0x8000); s++) {
        }
    }
    if (s >= 8 || s >= t->n_audio) {
        dvd_audio_stop(true); /* no sound (keeps the 48 kHz rate) */
        return;
    }
    int n = (t->audio_ctl[s] >> 8) & 7; /* the stream's number in the VOBs */
    if (t->audio[s].coding == 0) {
        dvd_audio_start(0x80 + n, DVD_AUDIO_AC3);
    } else if (t->audio[s].coding == 2 || t->audio[s].coding == 3) {
        dvd_audio_start(0xC0 + n, DVD_AUDIO_MPEG); /* MPEG-1, or MPEG-2 ext.: its MPEG-1 compatible stereo */
    } else {
        dvd_audio_stop(true);
        ESP_LOGW(TAG, "Audio coding %u not supported yet", t->audio[s].coding);
    }
}

/** Play the current PGC (V.title) from cell index @p cell, at PGC time @p ms (inside that cell) */
static esp_err_t start_pgc(int cell, uint32_t ms, bool seamless)
{
    const dvd_pgc_t *t = V.title;
    if (!t || !t->n_cells || cell < 0 || cell >= t->n_cells) {
        return ESP_ERR_INVALID_STATE;
    }
    /* CSS: a title set loaded on demand may not have its key yet; fetched now, before any sector is read (the
     * pipeline is stopped: no authentication while scrambled sectors are being read). The PGC is the VM's. */
    dvd_pgc_key(V.disc, (dvd_pgc_t *)t);
    V.start_cell = cell;
    V.start_lba = t->cells[cell].first_lba;
    if (ms > t->cells[cell].start_ms) {
        dvd_title_seek(t, ms, &V.start_cell, &V.start_lba);
    } else {
        ms = t->cells[cell].start_ms;
    }
    /* the stream goes on through cells that need nothing from the VM */
    int e = V.start_cell;
    while (e + 1 < t->n_cells && !t->cells[e].still && !t->cells[e].cmd) {
        e++;
    }
    V.end_cell = e;
    V.start_ms = ms;
    V.pos_ms = ms;
    V.play_gen++;
    V.eos = false;
    V.still_pending = false;
    static const char *const dom[] = {"first play", "VMG menu", "VTS menu", "title"};
    if (t->domain == DVD_DOM_TT) {
        snprintf(V.path, sizeof(V.path), "title %d", t->title);
    } else {
        snprintf(V.path, sizeof(V.path), "%s %u PGC %u", dom[t->domain], t->vts, t->pgcn);
    }
    V.title_mode = true;
    ESP_LOGI(TAG, "%s from %"PRIu32" ms: cells %d-%d, LBA %"PRIu32"%s", V.path, ms, V.start_cell + 1, V.end_cell + 1,
             V.start_lba, seamless ? " (seamless)" : "");
    V.seamless = seamless;
    V.av_behind = false;
    V.nav_pending = false;
    dvd_vm_started();
    dvd_menu_reset(t);
    start_audio(t);
    return start_common(false);
}

/* Start/stop paths run from the web server and the UI command task: one at a time */
static SemaphoreHandle_t s_ctl;

static void ctl_lock(void)
{
    if (!s_ctl) {
        static StaticSemaphore_t buf;
        s_ctl = xSemaphoreCreateRecursiveMutexStatic(&buf); /* first use is before any concurrency (UI build) */
    }
    xSemaphoreTakeRecursive(s_ctl, portMAX_DELAY);
}

static void ctl_unlock(void)
{
    xSemaphoreGiveRecursive(s_ctl);
}

/** Playing a PGC already: a new position continues on the video screen, with the last picture up */
static bool playing_title(void)
{
    return V.running && V.title_mode;
}

/** Carry out what the VM decided (ctl lock held) */
static esp_err_t vm_do(dvd_vm_out_t o)
{
    switch (o.action) {
    case DVD_VM_PLAY: {
        bool seamless = playing_title();
        stop_and_wait_keep(seamless);
        dvd_vm_commit();
        V.title = dvd_vm_pgc();
        esp_err_t err = start_pgc(o.cell, o.ms, seamless);
        if (err != ESP_OK) {
            leave_ui();
        }
        return err;
    }
    case DVD_VM_STILL:
        V.still_pending = o.still != 255;
        V.still_until = esp_timer_get_time() + o.still * 1000000LL;
        ESP_LOGI(TAG, "Still %s", o.still == 255 ? "until a user action" : "(timed)");
        return ESP_OK;
    case DVD_VM_STOP:
        stop_and_wait();
        return ESP_OK;
    default:
        return ESP_OK;
    }
}

static esp_err_t play_title_locked(int title, uint32_t ms)
{
    ESP_RETURN_ON_ERROR(dvd_ensure(), TAG, "not a DVD");
    if (playing_title() && V.title->domain == DVD_DOM_TT && V.title->title == title) {
        /* a new position in the title being played */
        stop_and_wait_keep(true);
        return start_pgc(0, ms < V.title->duration_ms ? ms : 0, true);
    }
    dvd_vm_out_t o = dvd_vm_title(title, 1);
    if (o.action == DVD_VM_PLAY && ms) {
        o.ms = ms; /* start_pgc finds the cell */
        o.cell = 0;
    }
    return o.action == DVD_VM_NONE ? ESP_ERR_NOT_FOUND : vm_do(o);
}

esp_err_t video_play_title(int title, uint32_t ms)
{
    return video_cmd(VCMD_PLAY_TITLE, title, ms); /* the VM runs on the command task's stack (deep link chains) */
}

static esp_err_t play_chapter_locked(int title, int chapter)
{
    ESP_RETURN_ON_ERROR(dvd_ensure(), TAG, "not a DVD");
    if (playing_title() && V.title->domain == DVD_DOM_TT && V.title->title == title) {
        stop_and_wait_keep(true);
        return start_pgc(0, dvd_chapter_start(V.title, chapter), true);
    }
    dvd_vm_out_t o = dvd_vm_title(title, chapter);
    return o.action == DVD_VM_NONE ? ESP_ERR_NOT_FOUND : vm_do(o);
}

esp_err_t video_play_chapter(int title, int chapter)
{
    return video_cmd(VCMD_PLAY_CHAPTER, title, chapter);
}

/** Start the disc like a player: first play PGC, then whatever the disc's commands say (menus) */
static esp_err_t first_play_locked(void)
{
    stop_and_wait();
    ESP_RETURN_ON_ERROR(dvd_ensure(), TAG, "not a DVD");
    ESP_RETURN_ON_ERROR(dvd_vm_reset(V.disc), TAG, "VM");
    V.title = NULL;
    return vm_do(dvd_vm_first_play());
}

static esp_err_t activate_locked(int n)
{
    uint8_t cmd[8];
    if (!playing_title() || !dvd_menu_activate(n, cmd)) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Button %d: %02x %02x %02x %02x %02x %02x %02x %02x", n, cmd[0], cmd[1], cmd[2], cmd[3], cmd[4],
             cmd[5], cmd[6], cmd[7]);
    dvd_vm_set_position(V.pos_ms);
    return vm_do(dvd_vm_button(cmd));
}

/* ---- commands from the UI: executed in order by a task (starting / seeking takes a while) ---- */

typedef struct {
    video_cmd_t cmd;
    int a;
    uint32_t b;
} vcmd_t;

static QueueHandle_t s_cmd_q;

/* The VM follows links recursively (up to MAX_DEPTH = 64 in dvd_vm.c): ~19 of them overflowed 4 KB (a looping
 * disc then crashed instead of being stopped by the depth limit). In PSRAM: plenty */
#define VCMD_STACK (24 * 1024)

static void cmd_task(void *arg)
{
    vcmd_t c;
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (V.still_pending) {
            int64_t left = V.still_until - esp_timer_get_time();
            wait = left > 0 ? pdMS_TO_TICKS(left / 1000) + 1 : 0;
        }
        if (xQueueReceive(s_cmd_q, &c, wait) != pdTRUE) {
            /* a timed still is over */
            ctl_lock();
            if (V.still_pending && V.eos && playing_title()) {
                V.still_pending = false;
                vm_do(dvd_vm_cell_end(V.end_cell));
            }
            V.still_pending = false;
            ctl_unlock();
            continue;
        }
        esp_err_t err = ESP_OK;
        ctl_lock();
        switch (c.cmd) {
        case VCMD_PLAY_TITLE:
            err = play_title_locked(c.a, c.b);
            break;
        case VCMD_PLAY_CHAPTER:
            err = play_chapter_locked(c.a, c.b);
            break;
        case VCMD_SEEK:
            if (playing_title() && V.title->domain == DVD_DOM_TT) {
                err = play_title_locked(V.title->title, c.b);
            }
            break;
        case VCMD_STOP:
            stop_and_wait();
            break;
        case VCMD_FIRST_PLAY:
            err = first_play_locked();
            break;
        case VCMD_MENU:
        case VCMD_RESUME:
            if (V.disc && V.title) {
                dvd_vm_set_position(V.pos_ms);
                err = vm_do(c.cmd == VCMD_MENU ? dvd_vm_menu(c.a) : dvd_vm_resume());
            }
            break;
        case VCMD_BUTTON:
            err = activate_locked(c.a);
            break;
        case VCMD_KEY:
            if (c.a == VIDEO_KEY_ENTER) {
                err = activate_locked(dvd_menu_selected());
            } else {
                bool auto_action;
                int n = dvd_menu_move((dvd_key_t)c.a, &auto_action);
                if (auto_action) {
                    err = activate_locked(n);
                }
            }
            break;
        case VCMD_EOS:
            if ((uint32_t)c.a == V.play_gen && V.eos && playing_title() && V.css_stop) {
                stop_and_wait(); /* back to the DVD screen, which shows why */
            } else if ((uint32_t)c.a == V.play_gen && V.eos && playing_title()) {
                dvd_vm_set_position(V.pos_ms);
                err = vm_do(dvd_vm_cell_end(V.end_cell));
            }
            break;
        default:
            break;
        }
        ctl_unlock();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Command %d: %s", c.cmd, esp_err_to_name(err));
        }
    }
}

esp_err_t video_cmd(video_cmd_t cmd, int a, uint32_t b)
{
    if (cmd == VCMD_PAUSE) {
        V.paused = V.running && !V.paused;
        dvd_audio_pause(V.paused);
        return ESP_OK;
    }
    if (!s_cmd_q) {
        s_cmd_q = xQueueCreate(8, sizeof(vcmd_t));
        if (!s_cmd_q || xTaskCreatePinnedToCoreWithCaps(cmd_task, "vcmd", VCMD_STACK, NULL, 4, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    vcmd_t c = {.cmd = cmd, .a = a, .b = b};
    return xQueueSend(s_cmd_q, &c, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void video_get_state(video_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->active = V.running && V.title_mode && V.title;
    st->paused = V.paused;
    st->showing = V.showing;
    if (st->active) {
        st->menu = V.title->domain != DVD_DOM_TT;
        st->buttons = dvd_menu_buttons();
        st->can_resume = dvd_vm_can_resume();
        st->title = V.title->title;
        st->chapters = V.title->n_chapters;
        st->pos_ms = V.pos_ms;
        st->chapter = dvd_chapter_at(V.title, V.pos_ms);
        st->duration_ms = V.title->duration_ms;
    }
}

uint32_t video_chapter_start(int chapter)
{
    return V.title ? dvd_chapter_start(V.title, chapter) : 0;
}

void video_overlay_setup(const uint16_t *buf, int y, int h)
{
    V.ov_buf = buf;
    V.ov_y = y;
    V.ov_h = h;
}

void video_overlay_show(bool on)
{
    if (V.ov_visible != on) {
        V.ov_visible = on;
        V.ov_gen++;
    }
}

void video_overlay_changed(void)
{
    V.ov_gen++;
}

/*
 * Background loading of the title sets (IFO, durations, CSS keys), one per step, while no stream reads the disc
 * (stopped, or a still at the end of a stream: menus). Each step holds the control lock: no playback starts during
 * an authentication or a seek away from the stream. The VM loads what it needs on demand meanwhile.
 */
static void loader_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (!V.disc || !V.disc_gen || V.disc_gen != disc_fs_generation() || !disc_fs_mounted() ||
            (V.running && !V.eos)) {
            continue;
        }
        ctl_lock();
        bool more = !(V.running && !V.eos) && V.disc_gen == disc_fs_generation() && dvd_load_next(V.disc);
        ctl_unlock();
        if (!more) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

static int8_t s_deint = -1; /* -1: not read from NVS yet */

bool video_get_deint(void)
{
    if (s_deint < 0) {
        uint8_t v = 1; /* default: on */
        nvs_handle_t h;
        if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u8(h, NVS_KEY_DEINT, &v);
            nvs_close(h);
        }
        s_deint = v != 0;
        V.no_deint = !s_deint;
    }
    return s_deint;
}

/* Called from the web server and LVGL tasks (internal RAM stacks: writing flash is fine) */
void video_set_deint(bool on)
{
    s_deint = on;
    V.no_deint = !on;
    V.ov_gen++; /* a paused picture is drawn again */
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_DEINT, on);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Saving the deinterlace setting failed: %s", esp_err_to_name(err));
    }
}

esp_err_t video_web_cmd(const char *c, int v)
{
    video_state_t st;
    video_get_state(&st);
    const bool title = st.active && !st.menu;
    if (!strcmp(c, "deint")) {
        video_set_deint(v != 0);
    } else if (!strcmp(c, "dvd_play")) {
        return video_cmd(st.active ? VCMD_PAUSE : VCMD_FIRST_PLAY, 0, 0); /* play/pause, or start the disc */
    } else if (!strcmp(c, "dvd_stop")) {
        return video_cmd(VCMD_STOP, 0, 0);
    } else if (!strcmp(c, "dvd_title")) {
        return video_cmd(VCMD_PLAY_TITLE, v, 0);
    } else if (!strcmp(c, "dvd_chapter")) {
        return title ? video_cmd(VCMD_PLAY_CHAPTER, st.title, v) : ESP_ERR_INVALID_STATE;
    } else if (!strcmp(c, "dvd_prev")) { /* as the screen: restart the chapter if more than 3 s in */
        if (!title) {
            return ESP_ERR_INVALID_STATE;
        }
        bool restart = st.pos_ms > video_chapter_start(st.chapter) + 3000 || st.chapter <= 1;
        return video_cmd(VCMD_PLAY_CHAPTER, st.title, restart ? st.chapter : st.chapter - 1);
    } else if (!strcmp(c, "dvd_next")) {
        return title && st.chapter < st.chapters ? video_cmd(VCMD_PLAY_CHAPTER, st.title, st.chapter + 1)
                                                 : ESP_ERR_INVALID_STATE;
    } else if (!strcmp(c, "dvd_seek") || !strcmp(c, "dvd_skip")) {
        if (!title) {
            return ESP_ERR_INVALID_STATE;
        }
        int64_t ms = c[4] == 's' && c[5] == 'e' ? (int64_t)v * 1000 : (int64_t)st.pos_ms + (int64_t)v * 1000;
        ms = ms < 0 ? 0 : ms >= st.duration_ms ? (st.duration_ms > 1000 ? st.duration_ms - 1000 : 0) : ms;
        return video_cmd(VCMD_SEEK, 0, (uint32_t)ms);
    } else if (!strcmp(c, "dvd_menu")) {
        return video_cmd(VCMD_MENU, v == DVD_MENU_TITLE ? DVD_MENU_TITLE : DVD_MENU_ROOT, 0);
    } else if (!strcmp(c, "dvd_resume")) {
        return video_cmd(VCMD_RESUME, 0, 0);
    } else if (!strcmp(c, "dvd_key")) {
        return v >= 0 && v <= VIDEO_KEY_ENTER ? video_cmd(VCMD_KEY, v, 0) : ESP_ERR_INVALID_ARG;
    } else if (!strcmp(c, "dvd_btn")) {
        return video_cmd(VCMD_BUTTON, v, 0);
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

void video_disc_mounted(void)
{
    video_get_deint(); /* main task: the setting is read from NVS before any playback */
    atapi_fs_handle_t fs = disc_fs_get();
    if (!fs) {
        return;
    }
    atapi_fs_stat_t st;
    bool dvd = atapi_fs_stat(fs, "/VIDEO_TS/VIDEO_TS.IFO", &st) == ESP_OK;
    disc_fs_put();
    if (dvd) {
        ctl_lock();
        dvd_ensure();
        ctl_unlock();
    }
}

const dvd_disc_t *video_dvd(void)
{
    return (V.disc && V.disc_gen && V.disc_gen == disc_fs_generation() && disc_fs_mounted()) ? V.disc : NULL;
}

void video_stop_wait(void)
{
    ctl_lock();
    if (V.running) {
        stop_and_wait();
    }
    ctl_unlock();
}

/** JSON: the disc's titles, the VM and menu state */
static esp_err_t dvd_json(httpd_req_t *req)
{
    esp_err_t err = dvd_ensure();
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No DVD");
    }
    httpd_resp_set_type(req, "application/json");
    char *line = malloc(2048);
    if (!line) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    snprintf(line, 2048, "{\"label\":\"%s\",\"titles\":[", V.disc->label);
    httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    for (int i = 0; i < V.disc->n_titles; i++) {
        const dvd_title_info_t *t = &V.disc->titles[i];
        snprintf(line, 2048, "%s{\"n\":%d,\"vts\":%u,\"duration_ms\":%"PRIu32",\"chapters\":%u,\"angles\":%u}",
                 i ? "," : "", i + 1, t->vts, t->duration_ms, t->chapters, t->angles);
        httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_send_chunk(req, "],\"vm\":", HTTPD_RESP_USE_STRLEN);
    dvd_vm_state_json(line, 2048);
    httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, ",\"menu\":", HTTPD_RESP_USE_STRLEN);
    dvd_menu_json(line, 2048);
    httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    snprintf(line, 2048, ",\"playing\":\"%s\",\"eos\":%s,\"still\":%s}\n", V.running ? V.path : "",
             V.eos ? "true" : "false", V.still_pending ? "true" : "false");
    httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
    free(line);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/**
 * GET /api/dvd: title list, VM and menu state. Remote control (queued like the UI's commands):
 *   ?first=1 (start with the disc's first play: menus), ?menu=title|root, ?resume=1, ?btn=N (activate),
 *   ?key=up|down|left|right|enter
 */
esp_err_t dvd_handler(httpd_req_t *req)
{
    char q[64] = "", v[12] = "";
    httpd_req_get_url_query_str(req, q, sizeof(q));
    esp_err_t err = ESP_OK;
    if (httpd_query_key_value(q, "first", v, sizeof(v)) == ESP_OK) {
        err = video_cmd(VCMD_FIRST_PLAY, 0, 0);
    } else if (httpd_query_key_value(q, "menu", v, sizeof(v)) == ESP_OK) {
        err = video_cmd(VCMD_MENU, strcmp(v, "title") == 0 ? DVD_MENU_TITLE : DVD_MENU_ROOT, 0);
    } else if (httpd_query_key_value(q, "resume", v, sizeof(v)) == ESP_OK) {
        err = video_cmd(VCMD_RESUME, 0, 0);
    } else if (httpd_query_key_value(q, "btn", v, sizeof(v)) == ESP_OK) {
        err = video_cmd(VCMD_BUTTON, atoi(v), 0);
    } else if (httpd_query_key_value(q, "key", v, sizeof(v)) == ESP_OK) {
        static const char *const keys[] = {"up", "down", "left", "right", "enter"};
        int k = -1;
        for (int i = 0; i < 5; i++) {
            if (!strcmp(v, keys[i])) {
                k = i;
            }
        }
        if (k < 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "key=up|down|left|right|enter");
        }
        err = video_cmd(VCMD_KEY, k, 0);
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    return dvd_json(req);
}

esp_err_t video_start(const char *path, bool fast)
{
    ctl_lock();
    stop_and_wait();
    V.title_mode = false;
    V.seamless = false;
    strlcpy(V.path, path, sizeof(V.path));
    esp_err_t err = start_common(fast);
    ctl_unlock();
    return err;
}

static esp_err_t start_common(bool fast)
{
    if (V.running) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = init_once();
    if (err != ESP_OK) {
        return err;
    }
    xSemaphoreTake(V.free_frames, 0); /* reset the pool: all frames free */
    while (uxSemaphoreGetCount(V.free_frames) < (UBaseType_t)V.pool_n) {
        xSemaphoreGive(V.free_frames);
    }
    for (int i = 0; i < V.pool_n; i++) {
        V.frames[i].refs = 0;
    }
    V.fast = fast;
    V.stop = false;
    V.css_stop = false;
    V.error[0] = '\0';
    memset(&V.st, 0, sizeof(V.st));
    memset(&V.last, 0, sizeof(V.last));
    V.lag = 0;
    V.dec_done = false;
    V.showing = false;
    V.paused = false;
    V.running = true;
    ESP_LOGI(TAG, "Playing %s (%s)", V.path, fast ? "as fast as possible" : "real time");
    xTaskCreatePinnedToCoreWithCaps(control_task, "vctl", 4096, NULL, 5, NULL, 0, MALLOC_CAP_SPIRAM);
    return ESP_OK;
}

void video_stop(void)
{
    V.stop = true;
}

int video_status_json(char *out, size_t cap)
{
    int64_t now = esp_timer_get_time();
    uint64_t us_worker;
    mpeg2_mt_stats(&V.st.sl_local, &V.st.sl_remote, &us_worker);
    V.st.us_worker = us_worker;
    stats_t s = V.st, l = V.last;
    int64_t dt = now - V.t_last;
    if (dt <= 0) {
        dt = 1;
    }
    V.last = s;
    V.t_last = now;
    uint32_t a_frames, a_starved, a_dec_us, a_buf;
    dvd_audio_stats(&a_frames, &a_starved, &a_dec_us, &a_buf);
    uint32_t rc = board_lcd_refresh_count();
    float refresh_meas = (rc - V.refresh_t0) * 1e6f / dt;
    V.refresh_t0 = rc;
    uint32_t dec = s.decoded - l.decoded, disp = s.displayed - l.displayed;
    const bool tm = V.title_mode && V.title;
    return snprintf(out, cap,
                    "{\"running\":%s,\"fast\":%s,\"path\":\"%s\",\"error\":\"%s\",\"w\":%u,\"h\":%u,\"aspect\":%d,"
                    "\"period_us\":%"PRIu32",\"decoded\":%"PRIu32",\"displayed\":%"PRIu32",\"late\":%"PRIu32","
                    "\"skipped\":%"PRIu32",\"resync\":%"PRIu32",\"bad_sectors\":%"PRIu32",\"queue\":%u,\"pool\":%d,\"preroll_ms\":%"PRIu32","
                    "\"title\":%d,\"chapter\":%d,\"chapters\":%d,\"pos_ms\":%"PRIu32",\"duration_ms\":%"PRIu32","
                    "\"audio\":%u,\"av_diff_ms\":%ld,\"av_hold\":%"PRIu32",\"av_advance\":%"PRIu32","
                    "\"a_frames\":%"PRIu32",\"a_starved\":%"PRIu32",\"a_decode_us\":%"PRIu32",\"a_buffered\":%"PRIu32","
                    "\"I\":%"PRIu32",\"P\":%"PRIu32",\"B\":%"PRIu32",\"window\":{\"s\":%.1f,\"dec_fps\":%.1f,"
                    "\"disp_fps\":%.1f,\"decoder_busy\":%.0f,\"demux_busy\":%.1f,\"repack_ms\":%.1f,\"ppa_ms\":%.1f,\"menu_ms\":%.1f,"
                    "\"read_kBps\":%.0f,\"css_busy\":%.1f,\"worker_busy\":%.0f,\"slices_on_worker\":%.0f,\"deinterlaced_pct\":%.0f,\"refresh_hz\":%.2f,\"refresh_set\":%.2f}}\n",
                    V.running ? "true" : "false", V.fast ? "true" : "false", V.path, V.error, V.w, V.h, V.aspect,
                    V.period_us, s.decoded, s.displayed, s.late, s.skipped, s.resync, s.bad_sectors,
                    V.display_q ? (unsigned)uxQueueMessagesWaiting(V.display_q) : 0, V.pool_n, s.preroll_ms,
                    tm ? V.title->title : 0, tm ? dvd_chapter_at(V.title, V.pos_ms) : 0,
                    tm ? V.title->n_chapters : 0, V.pos_ms, tm ? V.title->duration_ms : 0,
                    dvd_audio_substream(), (long)V.av_diff_ms, s.av_hold, s.av_advance,
                    a_frames, a_starved, a_dec_us, a_buf, s.n_type[1], s.n_type[2], s.n_type[3], dt / 1e6,
                    dec * 1e6 / dt, disp * 1e6 / dt, (s.us_decode - l.us_decode) * 100.0 / dt,
                    (s.us_demux - l.us_demux) * 100.0 / dt,
                    disp ? (s.us_repack - l.us_repack) / 1000.0 / disp : 0.0,
                    disp ? (s.us_ppa - l.us_ppa) / 1000.0 / disp : 0.0,
                    s.n_menu != l.n_menu ? (s.us_menu - l.us_menu) / 1000.0 / (s.n_menu - l.n_menu) : 0.0, (s.bytes - l.bytes) * 1e6 / 1024 / dt, (s.us_css - l.us_css) * 100.0 / dt,
                    (s.us_worker - l.us_worker) * 100.0 / dt,
                    (s.sl_local + s.sl_remote - l.sl_local - l.sl_remote) ?
                    (s.sl_remote - l.sl_remote) * 100.0 / (s.sl_local + s.sl_remote - l.sl_local - l.sl_remote) : 0.0,
                    disp ? (s.interlaced - l.interlaced) * 100.0 / disp : 0.0, refresh_meas, V.refresh_hz);
}

/* Test: libmpeg2's C versions instead of the PIE ones (pie=0/1) */
typedef void mc_fct(uint8_t *, const uint8_t *, int, int);
typedef struct { mc_fct *put[8]; mc_fct *avg[8]; } mc_table_t;
extern mc_table_t mpeg2_mc, mpeg2_mc_c;
extern void (*mpeg2_idct_copy)(int16_t *, uint8_t *, int);
extern void (*mpeg2_idct_add)(int, int16_t *, uint8_t *, int);
extern void (*const mpeg2_idct_copy_ref)(int16_t *, uint8_t *, int);
extern void (*const mpeg2_idct_add_ref)(int, int16_t *, uint8_t *, int);
extern void mpeg2_idct_copy_pie(int16_t *, uint8_t *, int);
extern void mpeg2_idct_add_pie(int, int16_t *, uint8_t *, int);
static mc_table_t s_mc_pie;

/* Verify mode: every IDCT runs in C on copies too; the first mismatches are logged with the input block */
static int s_idct_bad;

static void idct_check(bool add, int last, int16_t *block, uint8_t *dest, int stride)
{
    int16_t orig[64] __attribute__((aligned(16)));
    int16_t b2[64] __attribute__((aligned(16)));
    uint8_t ref[64];
    memcpy(orig, block, sizeof(orig));
    memcpy(b2, block, sizeof(b2));
    for (int r = 0; r < 8; r++) {
        memcpy(ref + 8 * r, dest + r * stride, 8);
    }
    if (add) {
        mpeg2_idct_add_ref(last, b2, ref, 8);
        mpeg2_idct_add_pie(last, block, dest, stride);
    } else {
        mpeg2_idct_copy_ref(b2, ref, 8);
        mpeg2_idct_copy_pie(block, dest, stride);
    }
    for (int r = 0; r < 8; r++) {
        if (memcmp(ref + 8 * r, dest + r * stride, 8) != 0) {
            if (s_idct_bad++ < 4) {
                char line[400];
                int n = snprintf(line, sizeof(line), "IDCT %s mismatch row %d, last %d, stride %d, dest %p: coeffs",
                                 add ? "add" : "copy", r, last, stride, dest);
                for (int i = 0; i < 64 && n < (int)sizeof(line) - 16; i++) {
                    if (orig[i]) {
                        n += snprintf(line + n, sizeof(line) - n, " [%d]=%d", i, orig[i]);
                    }
                }
                ESP_LOGW(TAG, "%s", line);
                ESP_LOGW(TAG, "  C   %3d %3d %3d %3d %3d %3d %3d %3d", ref[8 * r], ref[8 * r + 1], ref[8 * r + 2],
                         ref[8 * r + 3], ref[8 * r + 4], ref[8 * r + 5], ref[8 * r + 6], ref[8 * r + 7]);
                const uint8_t *d = dest + r * stride;
                ESP_LOGW(TAG, "  PIE %3d %3d %3d %3d %3d %3d %3d %3d", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            }
            break;
        }
    }
}

static void idct_copy_check(int16_t *block, uint8_t *dest, int stride)
{
    idct_check(false, 0, block, dest, stride);
}

static void idct_add_check(int last, int16_t *block, uint8_t *dest, int stride)
{
    idct_check(true, last, block, dest, stride);
}

static void set_pie(bool mc, bool idct)
{
    if (!s_mc_pie.put[0]) {
        s_mc_pie = mpeg2_mc; /* PIE table installed by mpeg2_mc_init() */
    }
    mpeg2_mc = mc ? s_mc_pie : mpeg2_mc_c;
    mpeg2_idct_copy = idct ? mpeg2_idct_copy_pie : mpeg2_idct_copy_ref;
    mpeg2_idct_add = idct ? mpeg2_idct_add_pie : mpeg2_idct_add_ref;
    ESP_LOGI(TAG, "Motion compensation %s, IDCT %s", mc ? "PIE" : "C", idct ? "PIE" : "C");
}

/** GET /api/video: status (and stats since the previous call); ?path=/VIDEO_TS/VTS_01_1.VOB[&fast=1]: start;
 *  ?stop=1: stop */
/** Debug (stopped only): raw dump of the last displayed frame: dump=packed (PPA input), fb (RGB565 1024x600) */
static esp_err_t dump(httpd_req_t *req, const char *what)
{
    const uint8_t *p = NULL;
    size_t n = 0;
    const frame_t *f = &V.frames[V.dbg_frame];
    uint8_t *snap = NULL;
    if (!strcmp(what, "screen") && D.fbs[0]) {
        /* the frame buffer on screen (while playing too). Copied first: sending takes ~1 s, and while playing the
         * buffer is drawn again 2 flips later (the capture was a stack of bands from successive pictures) */
        n = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;
        snap = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        if (!snap) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        }
        const uint8_t *fb = D.fbs[D.shown];
        esp_cache_msync((void *)fb, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        memcpy(snap, fb, n);
        p = snap;
    } else if (V.running || !V.w) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "stop first");
    } else if (!strcmp(what, "packed")) {
        p = f->buf[0], n = V.w * V.h * 3 / 2;
    } else if (!strcmp(what, "fb") && V.dbg_fb) {
        p = V.dbg_fb, n = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;
        esp_cache_msync((void *)p, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C); /* written by the PPA */
    } else {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "dump=packed|fb|screen");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = ESP_OK;
    for (size_t o = 0; o < n && err == ESP_OK; o += 16384) {
        err = httpd_resp_send_chunk(req, (const char *)p + o, MIN(16384, n - o));
    }
    heap_caps_free(snap);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

/** CPU load per task and per core over @p ms (FreeRTOS run time stats): JSON */
static esp_err_t cpu_report(httpd_req_t *req, int ms)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    UBaseType_t cap = uxTaskGetNumberOfTasks() + 8;
    TaskStatus_t *a = calloc(cap, sizeof(TaskStatus_t)), *b = calloc(cap, sizeof(TaskStatus_t));
    char *out = malloc(3072);
    if (!a || !b || !out) {
        free(a);
        free(b);
        free(out);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    configRUN_TIME_COUNTER_TYPE ta, tb;
    UBaseType_t na = uxTaskGetSystemState(a, cap, &ta);
    vTaskDelay(pdMS_TO_TICKS(ms));
    UBaseType_t nb = uxTaskGetSystemState(b, cap, &tb);
    double total = (double)(tb - ta); /* per core: the run time clock is wall time */
    double busy[3] = {0};             /* core 0, core 1, unpinned */
    int n = snprintf(out, 3072, "{\"ms\":%d,\"tasks\":[", ms);
    bool first = true;
    for (UBaseType_t i = 0; i < nb; i++) {
        configRUN_TIME_COUNTER_TYPE prev = 0;
        for (UBaseType_t k = 0; k < na; k++) {
            if (a[k].xHandle == b[i].xHandle) {
                prev = a[k].ulRunTimeCounter;
                break;
            }
        }
        double pct = total > 0 ? (b[i].ulRunTimeCounter - prev) * 100.0 / total : 0;
        BaseType_t core = xTaskGetCoreID(b[i].xHandle);
        bool idle = strncmp(b[i].pcTaskName, "IDLE", 4) == 0;
        if (!idle) {
            busy[core == 0 ? 0 : core == 1 ? 1 : 2] += pct;
        }
        if (pct >= 0.1 && n < 3000) {
            n += snprintf(out + n, 3072 - n, "%s{\"name\":\"%s\",\"core\":%d,\"prio\":%u,\"pct\":%.1f}",
                          first ? "" : ",", b[i].pcTaskName, core == tskNO_AFFINITY ? -1 : (int)core,
                          (unsigned)b[i].uxCurrentPriority, pct);
            first = false;
        }
    }
    snprintf(out + n, 3072 - n, "],\"core0_pinned\":%.1f,\"core1_pinned\":%.1f,\"unpinned\":%.1f}\n", busy[0],
             busy[1], busy[2]);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out);
    free(a);
    free(b);
    free(out);
    return err;
#else
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS is off");
#endif
}

esp_err_t video_handler(httpd_req_t *req)
{
    char q[200] = "", path[128] = "", fast[4] = "0", stop[4] = "0", nodisp[4] = "0", skip[4] = "1", mb[4] = "0";
    httpd_req_get_url_query_str(req, q, sizeof(q));
    httpd_query_key_value(q, "path", path, sizeof(path));
    httpd_query_key_value(q, "fast", fast, sizeof(fast));
    httpd_query_key_value(q, "stop", stop, sizeof(stop));
    httpd_query_key_value(q, "nodisp", nodisp, sizeof(nodisp)); /* test: decode only, no repack/PPA/flip */
    httpd_query_key_value(q, "skip", skip, sizeof(skip));       /* 0: don't skip B pictures when behind */
    char tnum[8] = "", chap[8] = "", tsec[12] = "0", aud[4] = "1", conv[4] = "";
    httpd_query_key_value(q, "audio", aud, sizeof(aud));
    V.no_audio = aud[0] == '0';
    if (httpd_query_key_value(q, "conv", conv, sizeof(conv)) == ESP_OK) {
        bool rp = conv[0] == '1';
        if (rp && !V.packed) {
            V.packed = heap_caps_aligned_alloc(128, MAX_W * MAX_H * 3 / 2, MALLOC_CAP_SPIRAM);
        }
        V.repack_mode = rp && V.packed;
        ESP_LOGI(TAG, "Conversion %s", V.repack_mode ? "on the display core (repack)" : "in the decoder");
    }
    httpd_query_key_value(q, "chapter", chap, sizeof(chap));
    httpd_query_key_value(q, "t", tsec, sizeof(tsec));
    if (httpd_query_key_value(q, "membench", mb, sizeof(mb)) == ESP_OK) {
        /* PSRAM memcpy throughput (CPU, through the cache), 1 MB x 16 */
        const size_t n = 1 << 20;
        uint8_t *a = heap_caps_malloc(n, MALLOC_CAP_SPIRAM), *b = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
        char out[96] = "{\"error\":\"no memory\"}\n";
        if (a && b) {
            memset(a, 1, n);
            int64_t t0 = esp_timer_get_time();
            for (int i = 0; i < 16; i++) {
                memcpy(b, a, n);
            }
            int64_t us = esp_timer_get_time() - t0;
            snprintf(out, sizeof(out), "{\"psram_memcpy_MBps\":%.1f}\n", 16.0 * n / us);
        }
        heap_caps_free(a);
        heap_caps_free(b);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, out);
    }
    char probe[4] = "";
    if (httpd_query_key_value(q, "probe", probe, sizeof(probe)) == ESP_OK) {
        extern void pie_selftest(void);
        mpeg2dec_t *tmp = mpeg2_init(); /* the C IDCT's clip table is set up by the first mpeg2_init() */
        mpeg2_close(tmp);
        extern void pie_selftest4(void);
        pie_selftest4();
        pie_selftest(); /* console output */
        return httpd_resp_sendstr(req, "see console\n");
    }
    char pie[4] = "";
    if (httpd_query_key_value(q, "pie", pie, sizeof(pie)) == ESP_OK) {
        mpeg2dec_t *tmp = mpeg2_init(); /* makes sure the tables are initialized */
        mpeg2_close(tmp);
        set_pie(pie[0] == '1' || pie[0] == 'm' || pie[0] == 'v', pie[0] == '1' || pie[0] == 'i'); /* 1 all, m MC only,
                                                                                      i IDCT only, v verify IDCT */
        if (pie[0] == 'v') {
            s_idct_bad = 0;
            mpeg2_idct_copy = idct_copy_check;
            mpeg2_idct_add = idct_add_check;
        }
    }
    char mfull[4] = "";
    if (httpd_query_key_value(q, "mfull", mfull, sizeof(mfull)) == ESP_OK) {
        V.menu_full = mfull[0] == '1'; /* at once */
    }
    char deint[4] = "";
    if (httpd_query_key_value(q, "deint", deint, sizeof(deint)) == ESP_OK) {
        video_set_deint(deint[0] != '0'); /* at once (a paused picture is drawn again), stored */
    }
    char pause[4] = "";
    if (httpd_query_key_value(q, "pause", pause, sizeof(pause)) == ESP_OK) {
        video_cmd(VCMD_PAUSE, 0, 0); /* toggle */
    }
    char mt[4] = "";
    if (httpd_query_key_value(q, "mt", mt, sizeof(mt)) == ESP_OK) {
        V.no_mt = mt[0] == '0'; /* from the next start */
    }
    char cpu[8] = "";
    if (httpd_query_key_value(q, "cpu", cpu, sizeof(cpu)) == ESP_OK) {
        int ms = atoi(cpu);
        return cpu_report(req, ms < 100 ? 100 : ms > 10000 ? 10000 : ms);
    }
    char what[8] = "";
    if (httpd_query_key_value(q, "dump", what, sizeof(what)) == ESP_OK) {
        return dump(req, what);
    }
    if (stop[0] == '1') {
        video_stop_wait(); /* under the control lock: a pending end-of-stream event can't restart it */
    } else if (httpd_query_key_value(q, "title", tnum, sizeof(tnum)) == ESP_OK) {
        V.nodisp = false;
        V.no_skip_b = skip[0] == '0';
        int title = atoi(tnum);
        esp_err_t err = chap[0] ? video_play_chapter(title, atoi(chap)) : video_play_title(title, atoi(tsec) * 1000);
        if (err != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        }
    } else if (path[0]) {
        V.nodisp = nodisp[0] == '1';
        V.no_skip_b = skip[0] == '0';
        esp_err_t err = video_start(path, fast[0] == '1' || V.nodisp);
        if (err != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        }
    }
    char out[1200];
    video_status_json(out, sizeof(out));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}
