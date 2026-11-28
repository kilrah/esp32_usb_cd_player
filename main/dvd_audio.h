/*
 * DVD audio (DVD video experiment): AC-3 with liba52 (GPL), downmixed to stereo, or MPEG audio with minimp3, to the
 * I2S DAC at 48 kHz.
 * Also the playback clock: video follows the audio.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    DVD_AUDIO_AC3,      /* in private stream 1, sub-stream id 0x80-0x87 */
    DVD_AUDIO_MPEG,     /* MPEG-1/2 audio: its own PES stream, id 0xC0-0xC7 */
} dvd_audio_codec_t;

/** Start a stream (AC-3: sub-stream id; MPEG: PES stream id); clears what was buffered */
esp_err_t dvd_audio_start(uint8_t stream, dvd_audio_codec_t codec);

/** Stop: output stops, buffered data is dropped */
void dvd_audio_stop(bool keep_rate);

/** From the demux: elementary stream bytes of the selected stream, with the PES PTS if it had one (90 kHz) */
void dvd_audio_feed(const uint8_t *data, size_t len, bool has_pts, uint32_t pts);

/** Video starts showing at @p pts: audio starts there (earlier audio is dropped, a gap is filled with silence) */
void dvd_audio_go(uint32_t pts);

void dvd_audio_pause(bool paused);

/** The PTS of the sound at the DAC now (90 kHz); false if the clock isn't running (no audio, not started) */
bool dvd_audio_clock(uint32_t *pts);

/** Frames decoded, writes that found the DMA queue empty, average decode time (us), bytes buffered */
void dvd_audio_stats(uint32_t *frames, uint32_t *starved, uint32_t *us_decode_avg, uint32_t *buffered);

/** The buffer is nearly full: the stream carries more sound than pictures (a still with music) */
bool dvd_audio_nearly_full(void);

/** Started and still has buffered sound to play (the end of a stream waits for it) */
bool dvd_audio_playing_out(void);

/** Selected stream (as given to dvd_audio_start), 0 if none */
uint8_t dvd_audio_substream(void);
