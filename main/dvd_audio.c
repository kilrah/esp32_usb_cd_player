/*
 * DVD audio (DVD video experiment): AC-3 with liba52 (GPL), downmixed to stereo, or MPEG audio (Layer I/II/III)
 * with minimp3 (CC0), to the I2S DAC at the stream's rate (48 kHz on DVD).
 *
 * The demux (video reader task) copies the selected stream into a byte ring, with the PES PTS of each packet as a
 * marker at its position. The audio task (core 0) finds the frames (AC-3: sync word 0x0B77, 1536 samples; MPEG:
 * 12-bit sync, 1152 samples for Layer II), decodes them and writes them to I2S, which blocks at the DMA's pace. A
 * frame takes the PTS of the first marker at or before its start that no earlier frame used (a PES PTS belongs to
 * the first frame starting in the packet); others continue from the previous frame.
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
#include "minimp3.h"
#include "audio_out.h"
#include "player.h"
#include "dvd_audio.h"

static const char *TAG = "dvd_audio";

#define RATE         48000
#define RING_SIZE    (256 * 1024)   /* 5 s at 448 kbit/s */
#define N_MARKS      128
#define FRAME_SAMPLES 1536          /* the largest frame (AC-3); MPEG: 1152 at most */
#define DMA_SAMPLES  (8 * 512)      /* audio_out's DMA queue */
#define MAX_FRAME    3840
#define HDR_BYTES    7              /* enough of a frame to know its length (AC-3: 7, MPEG: 4) */

static struct {
    uint8_t *ring;
    volatile uint32_t wr, rd;           /* byte counters (monotonic, wrap) */
    struct {
        uint32_t pos, pts;
    } marks[N_MARKS];
    volatile uint32_t mw, mr;
    volatile bool active, go, paused, idle;
    volatile uint8_t sub;
    dvd_audio_codec_t codec;
    int rate;                       /* output sample rate (the stream's) */
    mp3dec_t *mp3;
    uint32_t go_pts;
    bool started;
    uint32_t last_pts, last_ticks;
    volatile uint32_t clock_pts;
    volatile int64_t clock_us;
    volatile bool clock_valid;
    TaskHandle_t task;
    a52_state_t *a52;
    uint8_t frame[MAX_FRAME];
    int16_t out[FRAME_SAMPLES * 2];
    uint32_t frames, resyncs, dropped, early, first_pts;
    uint64_t us_decode, us_write;
    uint32_t starved;   /* writes that returned at once: the DMA queue had run dry (underrun) */
    volatile int64_t progress_us; /* when the audio task last consumed data */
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
    /* Full: wait for the sound to drain (a still picture with music: the sound paces the reader). At 100 Hz a
     * pdMS_TO_TICKS(5) delay is 0 ticks, which only yields: wait whole ticks, up to a second of time */
    for (int64_t t0 = esp_timer_get_time(); RING_SIZE - avail() < len;) {
        if (esp_timer_get_time() - t0 > 1000000 || !A.active) {
            A.dropped += len;
            return; /* not draining (paused for long, or stopped): drop */
        }
        vTaskDelay(1);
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

/** Frame length and sample count of an MPEG audio frame header (0: not a header) */
static int mpeg_frame(const uint8_t *h, int *samples, int *rate)
{
    static const uint16_t kbps[2][3][15] = {
        { /* MPEG-1: Layer I, II, III */
            {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},
        },
        { /* MPEG-2 / 2.5 */
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
        },
    };
    static const uint16_t rates[3] = {44100, 48000, 32000};
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) {
        return 0;
    }
    int ver = (h[1] >> 3) & 3, layer = 4 - ((h[1] >> 1) & 3), br = h[2] >> 4, sr = (h[2] >> 2) & 3;
    int pad = (h[2] >> 1) & 1;
    if (ver == 1 || layer == 4 || br == 0 || br == 15 || sr == 3) {
        return 0; /* reserved values; free format isn't supported */
    }
    bool mpeg1 = ver == 3;
    *rate = rates[sr] >> (mpeg1 ? 0 : ver == 2 ? 1 : 2);
    int bitrate = kbps[mpeg1 ? 0 : 1][layer - 1][br] * 1000;
    if (layer == 1) {
        *samples = 384;
        return (12 * bitrate / *rate + pad) * 4;
    }
    *samples = (layer == 3 && !mpeg1) ? 576 : 1152;
    return (layer == 3 && !mpeg1 ? 72 : 144) * bitrate / *rate + pad;
}

/** Length and samples of the frame starting with @p h in the stream's coding (0: no frame starts there) */
static int frame_info(const uint8_t *h, int *samples, int *rate)
{
    if (A.codec == DVD_AUDIO_MPEG) {
        return mpeg_frame(h, samples, rate);
    }
    int flags, bitrate;
    *samples = FRAME_SAMPLES;
    return (h[0] == 0x0B && h[1] == 0x77) ? a52_syncinfo((uint8_t *)h, &flags, rate, &bitrate) : 0;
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

/** Decode one MPEG audio frame of @p len bytes into A.out (stereo, volume applied); false if it's corrupt */
static bool decode_mpeg(int len, int volume)
{
    mp3dec_frame_info_t info;
    int n = mp3dec_decode_frame(A.mp3, A.frame, len, A.out, &info); /* 16-bit, interleaved */
    if (n <= 0 || n > FRAME_SAMPLES) {
        return false;
    }
    const int32_t g = volume * volume; /* the player's volume curve, / 10000 */
    if (info.channels == 1) {
        for (int i = n - 1; i >= 0; i--) { /* in place, from the end: mono -> both channels */
            int16_t v = (int32_t)A.out[i] * g / 10000;
            A.out[2 * i] = v;
            A.out[2 * i + 1] = v;
        }
    } else {
        for (int i = 0; i < 2 * n; i++) {
            A.out[i] = (int32_t)A.out[i] * g / 10000;
        }
    }
    return true;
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
        if (avail() < HDR_BYTES) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        uint8_t hdr[HDR_BYTES];
        ring_copy(hdr, A.rd, HDR_BYTES);
        int samples = 0, rate = RATE;
        int len = frame_info(hdr, &samples, &rate);
        if (len <= 0 || len > MAX_FRAME || rate < 8000) {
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
        A.progress_us = esp_timer_get_time();

        if (rate != A.rate) {
            audio_out_set_rate(rate);
            A.rate = rate;
        }
        const uint32_t ticks = (uint32_t)samples * 90000 / rate;

        /* PTS: the last unused marker at or before the frame's start */
        bool marked = false;
        uint32_t pts = A.last_pts + A.last_ticks;
        while (A.mr != A.mw && (int32_t)(A.marks[A.mr % N_MARKS].pos - start) <= 0) {
            pts = A.marks[A.mr % N_MARKS].pts;
            marked = true;
            A.mr++;
        }
        if (!marked && !A.started && A.frames == 0) {
            continue; /* no time reference yet */
        }
        A.last_pts = pts;
        A.last_ticks = ticks;

        if (!A.started) {
            if (!A.early) {
                A.first_pts = pts;
            }
            if ((int32_t)(pts + ticks - A.go_pts) <= 0) {
                A.early++;
                continue; /* before the first picture */
            }
            if ((int32_t)(pts - A.go_pts) > 90 * 20) {
                write_silence((uint64_t)(pts - A.go_pts) * rate / 90000); /* gap until the first frame */
            }
            A.started = true;
        }
        player_status_t st;
        player_get_status(&st);
        int64_t t0 = esp_timer_get_time();
        bool ok = A.codec == DVD_AUDIO_MPEG ? decode_mpeg(len, st.volume) : decode_frame(st.volume);
        if (!ok) {
            memset(A.out, 0, samples * 4); /* keep the timing */
        }
        int64_t t1 = esp_timer_get_time();
        A.frames++;
        audio_out_write(A.out, samples * 4, portMAX_DELAY);
        int64_t t2 = esp_timer_get_time();
        A.us_decode += t1 - t0;
        A.us_write += t2 - t1;
        if (A.frames > 8 && t2 - t1 < 2000) {
            A.starved++;
        }
        A.clock_pts = pts + ticks - (uint32_t)((uint64_t)DMA_SAMPLES * 90000 / rate);
        A.clock_us = esp_timer_get_time();
        A.clock_valid = true;
    }
}

esp_err_t dvd_audio_start(uint8_t substream, dvd_audio_codec_t codec)
{
    if (!A.ring) {
        A.ring = heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM);
        if (!A.ring) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (codec == DVD_AUDIO_MPEG && !A.mp3) {
        A.mp3 = heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM);
        if (!A.mp3) {
            return ESP_ERR_NO_MEM;
        }
    }
    dvd_audio_stop(true);
    A.wr = A.rd = 0;
    A.mw = A.mr = 0;
    A.go = A.started = A.paused = false;
    A.clock_valid = false;
    A.frames = A.resyncs = A.starved = A.dropped = A.early = 0;
    A.us_decode = A.us_write = 0;
    A.last_pts = 0;
    A.last_ticks = 0;
    A.sub = substream;
    A.codec = codec;
    if (A.mp3) {
        mp3dec_init(A.mp3);
    }
    if (!A.task) {
        /* core 0 (mostly idle during video), above the display task: the DAC must never starve */
        /* stack in PSRAM: internal RAM is short during video, and this task never writes to flash. minimp3 keeps
         * ~17 KB of scratch data on it */
        if (xTaskCreatePinnedToCoreWithCaps(audio_task, "dvd_audio", 6144 + 20480, NULL, 7, &A.task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "No memory for the audio task");
            return ESP_ERR_NO_MEM;
        }
    }
    audio_out_set_rate(RATE);
    A.rate = RATE;
    A.active = true;
    ESP_LOGI(TAG, "%s stream 0x%02x", codec == DVD_AUDIO_MPEG ? "MPEG audio" : "AC-3", substream);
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
    ESP_LOGI(TAG, "Stopped: %"PRIu32" frames, %"PRIu32" resync bytes, %"PRIu32" bytes dropped, %"PRIu32
             " frames before the picture (go %"PRIu32", first %"PRIu32")", A.frames, A.resyncs, A.dropped, A.early,
             A.go_pts, A.first_pts);
    if (!keep_rate) {
        audio_out_set_rate(AUDIO_SAMPLE_RATE); /* back to CD audio */
    }
}

void dvd_audio_go(uint32_t pts)
{
    A.progress_us = esp_timer_get_time();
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

bool dvd_audio_nearly_full(void)
{
    return A.active && avail() > RING_SIZE * 3 / 4;
}

bool dvd_audio_playing_out(void)
{
    if (!A.active || !A.go || avail() < HDR_BYTES) {
        return false;
    }
    /* paused: still to play; otherwise as long as it makes progress (a broken tail never ends) */
    return A.paused || esp_timer_get_time() - A.progress_us < 300000;
}

uint8_t dvd_audio_substream(void)
{
    return A.active ? A.sub : 0;
}
