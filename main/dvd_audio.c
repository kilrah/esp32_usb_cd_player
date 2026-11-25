/*
 * DVD audio (DVD video experiment): AC-3 with liba52 (GPL), downmixed to stereo, to the I2S DAC at 48 kHz.
 *
 * The demux (video decoder task) copies the selected stream into a byte ring, with the PES PTS of each packet as a
 * marker at its position. The audio task (core 0) finds AC-3 frames (sync word 0x0B77), decodes them (6 blocks of
 * 256 samples) and writes them to I2S, which blocks at the DMA's pace. A frame takes the PTS of the first marker at
 * or before its start that no earlier frame used (a PES PTS belongs to the first frame starting in the packet);
 * others continue from the previous frame (+ 32 ms).
 *
 * Clock: when a write returns, the DMA queue (8 x 512 frames) is about full, so the DAC is 4096 samples behind the
 * end of the frame just written. Between writes the clock is interpolated with esp_timer.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <string.h>
#include <math.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "a52.h"
#include "audio_out.h"
#include "player.h"
#include "dvd_audio.h"

static const char *TAG = "dvd_audio";

#define RATE         48000
#define RING_SIZE    (256 * 1024)   /* 5 s at 448 kbit/s */
#define N_MARKS      128
#define FRAME_SAMPLES 1536
#define FRAME_TICKS  (FRAME_SAMPLES * 90000 / RATE)   /* 2880 */
#define DMA_SAMPLES  (8 * 512)                         /* audio_out's DMA queue */
#define DMA_TICKS    (DMA_SAMPLES * 90000 / RATE)
#define MAX_FRAME    3840

static struct {
    uint8_t *ring;
    volatile uint32_t wr, rd;           /* byte counters (monotonic, wrap) */
    struct {
        uint32_t pos, pts;
    } marks[N_MARKS];
    volatile uint32_t mw, mr;
    volatile bool active, go, paused, idle;
    volatile uint8_t sub;
    uint32_t go_pts;
    bool started;
    uint32_t last_pts;
    volatile uint32_t clock_pts;
    volatile int64_t clock_us;
    volatile bool clock_valid;
    TaskHandle_t task;
    a52_state_t *a52;
    uint8_t frame[MAX_FRAME];
    int16_t out[FRAME_SAMPLES * 2];
    uint32_t frames, resyncs;
    uint64_t us_decode, us_write;
    uint32_t starved;   /* writes that returned at once: the DMA queue had run dry (underrun) */
} A;

static inline uint32_t avail(void)
{
    return A.wr - A.rd;
}

static void ring_copy(uint8_t *dst, uint32_t pos, uint32_t n)
{
    uint32_t i = pos % RING_SIZE, first = RING_SIZE - i < n ? RING_SIZE - i : n;
    memcpy(dst, A.ring + i, first);
    memcpy(dst + first, A.ring, n - first);
}

void dvd_audio_feed(const uint8_t *data, size_t len, bool has_pts, uint32_t pts)
{
    if (!A.active || !len) {
        return;
    }
    for (int i = 0; RING_SIZE - avail() < len; i++) {
        if (i > 100 || !A.active) {
            return; /* not draining (paused for long, or stopped): drop */
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (has_pts) {
        if (A.mw - A.mr >= N_MARKS) {
            A.mr++; /* oldest marker lost */
        }
        A.marks[A.mw % N_MARKS].pos = A.wr;
        A.marks[A.mw % N_MARKS].pts = pts;
        __sync_synchronize();
        A.mw++;
    }
    uint32_t i = A.wr % RING_SIZE, first = RING_SIZE - i < len ? RING_SIZE - i : len;
    memcpy(A.ring + i, data, first);
    memcpy(A.ring, data + first, len - first);
    __sync_synchronize();
    A.wr += len;
    if (A.task) {
        xTaskNotifyGive(A.task);
    }
}

static int16_t clip16(float v)
{
    return v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int16_t)lrintf(v);
}

static void write_silence(uint32_t samples)
{
    memset(A.out, 0, sizeof(A.out));
    while (samples) {
        uint32_t n = samples < FRAME_SAMPLES ? samples : FRAME_SAMPLES;
        audio_out_write(A.out, n * 4, portMAX_DELAY);
        samples -= n;
    }
}

/** Decode one AC-3 frame into A.out (stereo, volume applied); false if it's corrupt */
static bool decode_frame(int volume)
{
    int flags = A52_STEREO | A52_ADJUST_LEVEL;
    sample_t level = 32767.0f * volume * volume / 10000.0f; /* the player's volume curve (volume: 0..100) */
    if (a52_frame(A.a52, A.frame, &flags, &level, 0) != 0) {
        return false;
    }
    a52_dynrng(A.a52, NULL, NULL); /* no dynamic range compression */
    for (int b = 0; b < 6; b++) {
        if (a52_block(A.a52) != 0) {
            return false;
        }
        const sample_t *s = a52_samples(A.a52); /* 256 left, then 256 right */
        int16_t *o = A.out + b * 256 * 2;
        for (int i = 0; i < 256; i++) {
            o[2 * i] = clip16(s[i]);
            o[2 * i + 1] = clip16(s[256 + i]);
        }
    }
    return true;
}

static void audio_task(void *arg)
{
    A.a52 = a52_init(0);
    for (;;) {
        if (!A.active || !A.go || A.paused) {
            A.idle = true;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        A.idle = false;
        if (avail() < 7) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        uint8_t hdr[7];
        ring_copy(hdr, A.rd, 7);
        int flags, rate, bitrate;
        int len = (hdr[0] == 0x0B && hdr[1] == 0x77) ? a52_syncinfo(hdr, &flags, &rate, &bitrate) : 0;
        if (len <= 0 || len > MAX_FRAME) {
            A.rd++; /* look for the next sync word */
            A.resyncs++;
            continue;
        }
        if (avail() < (uint32_t)len) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        uint32_t start = A.rd;
        ring_copy(A.frame, start, len);
        A.rd += len;

        /* PTS: the last unused marker at or before the frame's start */
        bool marked = false;
        uint32_t pts = A.last_pts + FRAME_TICKS;
        while (A.mr != A.mw && (int32_t)(A.marks[A.mr % N_MARKS].pos - start) <= 0) {
            pts = A.marks[A.mr % N_MARKS].pts;
            marked = true;
            A.mr++;
        }
        if (!marked && !A.started && A.frames == 0) {
            continue; /* no time reference yet */
        }
        A.last_pts = pts;

        if (!A.started) {
            if ((int32_t)(pts + FRAME_TICKS - A.go_pts) <= 0) {
                continue; /* before the first picture */
            }
            if ((int32_t)(pts - A.go_pts) > 90 * 20) {
                write_silence((uint32_t)(pts - A.go_pts) * (RATE / 1000) / 90); /* gap until the first frame */
            }
            A.started = true;
        }
        player_status_t st;
        player_get_status(&st);
        int64_t t0 = esp_timer_get_time();
        if (!decode_frame(st.volume)) {
            memset(A.out, 0, sizeof(A.out)); /* keep the timing */
        }
        int64_t t1 = esp_timer_get_time();
        A.frames++;
        audio_out_write(A.out, sizeof(A.out), portMAX_DELAY);
        int64_t t2 = esp_timer_get_time();
        A.us_decode += t1 - t0;
        A.us_write += t2 - t1;
        if (A.frames > 8 && t2 - t1 < 2000) {
            A.starved++;
        }
        A.clock_pts = pts + FRAME_TICKS - DMA_TICKS;
        A.clock_us = esp_timer_get_time();
        A.clock_valid = true;
    }
}

esp_err_t dvd_audio_start(uint8_t substream)
{
    if (!A.ring) {
        A.ring = heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM);
        if (!A.ring) {
            return ESP_ERR_NO_MEM;
        }
    }
    dvd_audio_stop(true);
    A.wr = A.rd = 0;
    A.mw = A.mr = 0;
    A.go = A.started = A.paused = false;
    A.clock_valid = false;
    A.frames = A.resyncs = A.starved = 0;
    A.us_decode = A.us_write = 0;
    A.last_pts = 0;
    A.sub = substream;
    if (!A.task) {
        /* core 0 (mostly idle during video), above the display task: the DAC must never starve */
        /* stack in PSRAM: internal RAM is short during video, and this task never writes to flash */
        if (xTaskCreatePinnedToCoreWithCaps(audio_task, "dvd_audio", 6144, NULL, 7, &A.task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "No memory for the audio task");
            return ESP_ERR_NO_MEM;
        }
    }
    audio_out_set_rate(RATE);
    A.active = true;
    ESP_LOGI(TAG, "AC-3 stream 0x%02x", substream);
    return ESP_OK;
}

void dvd_audio_stop(bool keep_rate)
{
    if (!A.active) {
        return;
    }
    A.active = false;
    for (int i = 0; i < 50 && !A.idle; i++) {
        vTaskDelay(pdMS_TO_TICKS(10)); /* a write in progress */
    }
    A.clock_valid = false;
    A.sub = 0;
    ESP_LOGI(TAG, "Stopped: %"PRIu32" frames, %"PRIu32" resync bytes", A.frames, A.resyncs);
    if (!keep_rate) {
        audio_out_set_rate(AUDIO_SAMPLE_RATE); /* back to CD audio */
    }
}

void dvd_audio_go(uint32_t pts)
{
    A.go_pts = pts;
    A.go = true;
    if (A.task) {
        xTaskNotifyGive(A.task);
    }
}

void dvd_audio_pause(bool paused)
{
    A.paused = paused;
    if (paused) {
        A.clock_valid = false;
    }
}

bool dvd_audio_clock(uint32_t *pts)
{
    if (!A.active || !A.clock_valid || A.paused) {
        return false;
    }
    int64_t us = esp_timer_get_time() - A.clock_us;
    *pts = A.clock_pts + (uint32_t)(us * 9 / 100);
    return true;
}

void dvd_audio_stats(uint32_t *frames, uint32_t *starved, uint32_t *us_decode_avg, uint32_t *buffered)
{
    *frames = A.frames;
    *starved = A.starved;
    *us_decode_avg = A.frames ? (uint32_t)(A.us_decode / A.frames) : 0;
    *buffered = avail();
}

uint8_t dvd_audio_substream(void)
{
    return A.active ? A.sub : 0;
}
