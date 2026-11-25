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

static const char *TAG = "video";

#define PACK          2048
#define CHUNK_PACKS   32
#define N_CHUNKS      8
/* Decode-ahead buffer: as many converted frames as PSRAM allows (622 KB each), keeping POOL_RESERVE free. The decoder
 * is well ahead of real time on most content; the buffer absorbs heavy scenes, and B pictures are only skipped when
 * it runs low. */
#define MAX_POOL      40
#define POOL_RESERVE  (4 * 1024 * 1024)
#define FRAMES_HELD   5      /* not in the display queue: 3 held by libmpeg2, 1 deferred B, 1 being shown */
#define LOW_WATER     4      /* queued frames below which B pictures are skipped */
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
} chunk_t;

typedef struct {
    uint8_t *buf[3];
    uint8_t refs;     /* REF_DEC | REF_DISP */
    uint8_t fields;   /* display duration in fields (2, or 3 with repeat_first_field) */
    bool skipped;     /* B picture not decoded (decoder behind): not shown, the previous one stays longer */
} frame_t;
#define REF_DEC  1
#define REF_DISP 2

typedef struct {
    int64_t us_decode, us_demux, us_repack, us_ppa;
    uint32_t decoded, displayed, late, skipped, resync, bytes, n_type[4], preroll_ms;
    int64_t us_type[4];
} stats_t;

static struct {
    bool running, stop, fast, nodisp, skip_b;
    char path[128];
    uint8_t *chunk_mem;
    QueueHandle_t free_chunks, full_chunks, display_q;
    SemaphoreHandle_t free_frames, frame_lock, done;
    frame_t frames[MAX_POOL];
    int pool_n;             /* frames allocated */
    int preroll;            /* queued frames before playback starts */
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

static void reader_task(void *arg)
{
    atapi_fs_handle_t fs = disc_fs_get();
    atapi_fs_file_t *f = NULL;
    esp_err_t err = fs ? atapi_fs_open(fs, V.path, &f) : ESP_ERR_NOT_FOUND;
    if (err != ESP_OK) {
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
        V.st.bytes += n;
        if (n == 0) {
            break;
        }
        xQueueSend(V.full_chunks, &c, portMAX_DELAY);
    }
    chunk_t end = {.data = NULL, .len = 0};
    xQueueSend(V.full_chunks, &end, portMAX_DELAY);
    if (f) {
        atapi_fs_close(f);
    }
    if (fs) {
        disc_fs_put();
    }
    xSemaphoreGive(V.done);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------ */
/* Decoder                                                                  */
/* ------------------------------------------------------------------------ */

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
            if (mpeg2_convert(d, conv_packed, NULL) != 0) {
                snprintf(V.error, sizeof(V.error), "unsupported chroma format / width");
                return false;
            }
            mpeg2_custom_fbuf(d, 1); /* our frames hold the converted (packed) pictures */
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
            /* Behind schedule: don't decode B pictures (nothing refers to them) until the display has caught up */
            bool skip = (p->flags & PIC_MASK_CODING_TYPE) == PIC_FLAG_CODING_TYPE_B && !V.fast && V.skip_b && V.showing &&
                        (V.lag >= LAG_SKIP || uxQueueMessagesWaiting(V.display_q) < LOW_WATER);
            mpeg2_skip(d, skip);
            V.frames[idx].skipped = skip;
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

static void decoder_task(void *arg)
{
    mpeg2dec_t *d = mpeg2_init();
    s_defer_disp = s_defer_disc = -1;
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
    int end = -1;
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
    vTaskDelete(NULL);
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

static float floor16(float s)
{
    return (float)(int)(s * 16) / 16;
}

static void show(const frame_t *f, void *fb)
{
    int64_t t1 = esp_timer_get_time();

    float sy = floor16(MIN((float)BOARD_LCD_V_RES / V.h, 4.0f));
    unsigned out_h = V.h * sy;
    float ar = V.aspect == 3 ? 16.0f / 9 : 4.0f / 3;
    float sx = floor16(out_h * ar / V.w);
    if (V.w * sx > BOARD_LCD_H_RES) {
        sx = floor16((float)BOARD_LCD_H_RES / V.w);
    }
    unsigned out_w = V.w * sx;
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = f->buf[0], .pic_w = V.w, .pic_h = V.h, .block_w = V.w, .block_h = V.h,
            .srm_cm = PPA_SRM_COLOR_MODE_YUV420, .yuv_range = PPA_COLOR_RANGE_LIMIT, .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
        },
        .out = {
            .buffer = fb, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2,
            .pic_w = BOARD_LCD_H_RES, .pic_h = BOARD_LCD_V_RES,
            .block_offset_x = (BOARD_LCD_H_RES - out_w) / 2 & ~1u, .block_offset_y = (BOARD_LCD_V_RES - out_h) / 2 & ~1u,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = sx,
        .scale_y = sy,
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

static void display_task(void *arg)
{
    esp_lcd_panel_handle_t panel = board_lcd_panel();
    void *fbs[3] = {NULL, NULL, NULL};
    esp_lcd_dpi_panel_get_frame_buffer(panel, 3, &fbs[0], &fbs[1], &fbs[2]);
    for (int i = 0; i < 3; i++) {
        clear_screen(fbs[i]);
    }
    board_lcd_refresh_notify(xTaskGetCurrentTaskHandle());
    /*
     * Triple buffering: the panel scans one buffer, the next may be waiting to be flipped in, the PPA draws into
     * the third. The refresh counter counts frames the panel has received; while it is N, frame N+1 is being sent.
     * A flip (draw_bitmap with a frame buffer) takes effect when the frame being sent ends. So a picture due to be
     * on screen from count S is flipped in while the count is S-1. free_at[i]: count from which buffer i is
     * certainly not scanned any more.
     */
    /* pre-roll: let the decoder fill the queue first (it ends early at the end of the stream: the end marker counts) */
    int64_t t_pre = esp_timer_get_time();
    while (!V.stop && !V.fast && uxQueueMessagesWaiting(V.display_q) < (UBaseType_t)V.preroll &&
           esp_timer_get_time() - t_pre < PREROLL_MAX_MS * 1000LL) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    V.st.preroll_ms = (esp_timer_get_time() - t_pre) / 1000;
    V.showing = true;
    int shown = 0;
    uint32_t free_at[3] = {0, 0, 0};
    uint32_t show_at = 0;
    bool started = false;
    for (;;) {
        int idx;
        xQueueReceive(V.display_q, &idx, portMAX_DELAY);
        if (idx < 0) {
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
        if (f->skipped) {
            V.st.skipped++;
            show_at += f->fields; /* the previous picture stays on for this one's time */
        } else if (!V.stop && !V.nodisp) {
            int back = (shown + 1) % 3;
            wait_refresh(free_at[back]);
            show(f, fbs[back]);
            if (!V.fast) {
                if ((int32_t)(board_lcd_refresh_count() - (show_at - 1)) > 0) {
                    V.st.late++;
                    if (!V.skip_b) {
                        /* without skipping: flip now and continue the cadence from here (the video falls behind) */
                        show_at = board_lcd_refresh_count() + 1;
                    } /* with skipping: flip now, the timeline stays; skipped B pictures catch up */
                }
                wait_refresh(show_at - 1);
            }
            uint32_t c0 = board_lcd_refresh_count();
            esp_lcd_panel_draw_bitmap(panel, 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, fbs[back]);
            uint32_t c1 = board_lcd_refresh_count();
            free_at[shown] = c0 + (c1 == c0 ? 1 : 2);
            shown = back;
            show_at = (V.fast ? c0 + 1 : show_at) + f->fields;
        }
        V.st.displayed++;
        frame_unref(idx, REF_DISP);
    }
    board_lcd_refresh_notify(NULL);
    board_lcd_set_refresh(0); /* panel default */
    xSemaphoreGive(V.done);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------ */
/* Control                                                                  */
/* ------------------------------------------------------------------------ */

static void control_task(void *arg)
{
    lvgl_port_lock(0);
    lvgl_port_stop();
    lvgl_port_unlock();
    vTaskDelay(pdMS_TO_TICKS(50)); /* a flush in progress */

    for (int i = 0; i < N_CHUNKS; i++) {
        chunk_t c = {.data = V.chunk_mem + i * CHUNK_PACKS * PACK};
        xQueueSend(V.free_chunks, &c, 0);
    }
    V.t_start = V.t_last = esp_timer_get_time();
    xTaskCreatePinnedToCore(display_task, "vdisp", 4096, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCore(decoder_task, "vdec", 8192, NULL, 4, NULL, 1);
    xTaskCreatePinnedToCore(reader_task, "vread", 4096, NULL, 7, NULL, 0);
    for (int i = 0; i < 3; i++) {
        xSemaphoreTake(V.done, portMAX_DELAY);
    }
    int64_t secs = (esp_timer_get_time() - V.t_start) / 1000000;
    ESP_LOGI(TAG, "Stopped after %"PRId64" s: %"PRIu32" frames decoded, %"PRIu32" displayed, %"PRIu32" late%s%s",
             secs, V.st.decoded, V.st.displayed, V.st.late, V.error[0] ? ", error: " : "", V.error);

    xQueueReset(V.free_chunks);
    xQueueReset(V.full_chunks);
    xQueueReset(V.display_q);
    lvgl_port_lock(0);
    lvgl_port_resume();
    lv_obj_invalidate(lv_screen_active());
    lvgl_port_unlock();
    V.running = false;
    vTaskDelete(NULL);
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
    V.done = xSemaphoreCreateCounting(3, 0);
    return ESP_OK;
}

esp_err_t video_start(const char *path, bool fast)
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
    strlcpy(V.path, path, sizeof(V.path));
    V.fast = fast;
    V.stop = false;
    V.error[0] = '\0';
    memset(&V.st, 0, sizeof(V.st));
    memset(&V.last, 0, sizeof(V.last));
    V.lag = 0;
    V.showing = false;
    V.running = true;
    ESP_LOGI(TAG, "Playing %s (%s)", path, fast ? "as fast as possible" : "real time");
    xTaskCreatePinnedToCore(control_task, "vctl", 4096, NULL, 5, NULL, 0);
    return ESP_OK;
}

void video_stop(void)
{
    V.stop = true;
}

int video_status_json(char *out, size_t cap)
{
    int64_t now = esp_timer_get_time();
    stats_t s = V.st, l = V.last;
    int64_t dt = now - V.t_last;
    if (dt <= 0) {
        dt = 1;
    }
    V.last = s;
    V.t_last = now;
    uint32_t rc = board_lcd_refresh_count();
    float refresh_meas = (rc - V.refresh_t0) * 1e6f / dt;
    V.refresh_t0 = rc;
    uint32_t dec = s.decoded - l.decoded, disp = s.displayed - l.displayed;
    return snprintf(out, cap,
                    "{\"running\":%s,\"fast\":%s,\"path\":\"%s\",\"error\":\"%s\",\"w\":%u,\"h\":%u,\"aspect\":%d,"
                    "\"period_us\":%"PRIu32",\"decoded\":%"PRIu32",\"displayed\":%"PRIu32",\"late\":%"PRIu32","
                    "\"skipped\":%"PRIu32",\"resync\":%"PRIu32",\"queue\":%u,\"pool\":%d,\"preroll_ms\":%"PRIu32","
                    "\"I\":%"PRIu32",\"P\":%"PRIu32",\"B\":%"PRIu32",\"window\":{\"s\":%.1f,\"dec_fps\":%.1f,"
                    "\"disp_fps\":%.1f,\"decoder_busy\":%.0f,\"demux_busy\":%.1f,\"repack_ms\":%.1f,\"ppa_ms\":%.1f,"
                    "\"read_kBps\":%.0f,\"refresh_hz\":%.2f,\"refresh_set\":%.2f}}\n",
                    V.running ? "true" : "false", V.fast ? "true" : "false", V.path, V.error, V.w, V.h, V.aspect,
                    V.period_us, s.decoded, s.displayed, s.late, s.skipped, s.resync,
                    V.display_q ? (unsigned)uxQueueMessagesWaiting(V.display_q) : 0, V.pool_n, s.preroll_ms, s.n_type[1], s.n_type[2], s.n_type[3], dt / 1e6,
                    dec * 1e6 / dt, disp * 1e6 / dt, (s.us_decode - l.us_decode) * 100.0 / dt,
                    (s.us_demux - l.us_demux) * 100.0 / dt,
                    disp ? (s.us_repack - l.us_repack) / 1000.0 / disp : 0.0,
                    disp ? (s.us_ppa - l.us_ppa) / 1000.0 / disp : 0.0, (s.bytes - l.bytes) * 1e6 / 1024 / dt, refresh_meas, V.refresh_hz);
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
    if (V.running || !V.w) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "stop first");
    }
    if (!strcmp(what, "packed")) {
        p = f->buf[0], n = V.w * V.h * 3 / 2;
    } else if (!strcmp(what, "fb") && V.dbg_fb) {
        p = V.dbg_fb, n = BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;
        esp_cache_msync((void *)p, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C); /* written by the PPA */
    } else {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "dump=packed|fb");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    for (size_t o = 0; o < n; o += 16384) {
        esp_err_t err = httpd_resp_send_chunk(req, (const char *)p + o, MIN(16384, n - o));
        if (err != ESP_OK) {
            return err;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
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
    char what[8] = "";
    if (httpd_query_key_value(q, "dump", what, sizeof(what)) == ESP_OK) {
        return dump(req, what);
    }
    if (stop[0] == '1') {
        video_stop();
    } else if (path[0]) {
        V.nodisp = nodisp[0] == '1';
        V.skip_b = skip[0] != '0';
        esp_err_t err = video_start(path, fast[0] == '1' || V.nodisp);
        if (err != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        }
    }
    char out[900];
    video_status_json(out, sizeof(out));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}
