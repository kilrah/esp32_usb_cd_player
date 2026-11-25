# DVD-Video playback (experiment, `dvd` branch, ESP32-P4)

Plays DVD-Video discs on the Guition JC1060P470-V2 (1024x600 panel) with sound: title list, chapters, seeking,
a transport bar over the video. It links **libmpeg2** and **liba52**, both GPL-2.0-or-later
([components/libmpeg2/README.md](../components/libmpeg2/README.md),
[components/liba52/README.md](../components/liba52/README.md)): the firmware built from this branch is GPL. Keep
it off `main` until the licensing is decided. Only P4 builds include it (`HAVE_DVD_VIDEO`); unencrypted discs only
(no CSS), no menus.

Developed on a rev 1.x P4 (`p4` preset) and mostly a rev 3.2 P4 (`p4v3`, 400 MHz), which is the one that keeps up
with heavy content.

## Pipeline

| Task (core, priority) | Work |
|---|---|
| reader `vread` (0, 7) | Reads the title's cells (sector ranges from the IFO) with `atapi_host_read_data`, 64 KB chunks, 24 chunks (1.5 MB) ahead. Takes the selected audio stream out of the packs right away (so the sound always has ~1.5 s buffered) |
| decoder `vdec` (1, **1**) | Demux (video PES, navigation packs: title time; PTS), libmpeg2 with the PIE motion compensation and IDCT. Priority below LVGL (2): the UI stays responsive. Stack in DMA-capable internal RAM (PIE can't store to LP SRAM) |
| display `vdisp` (0, 6) | Repacks the planar picture to the PPA's packed YUV420, PPA scale + RGB565 into a hidden panel frame buffer (triple buffering), blends the transport bar, flips on the panel refresh (50 Hz for PAL, 59.94 for NTSC, via `board_lcd_set_refresh()`), pictures held for 2 (or 3: pulldown) refreshes |
| audio `dvd_audio` (0, 7) | AC-3 frames (liba52, stereo downmix, player volume, no DRC) to I2S at 48 kHz; the playback clock |
| `vcmd` (0, 4) | UI commands (play, seek, chapter, stop) in order; start/stop paths share one lock (web API and UI) |

- **Decode-ahead:** as many converted frames as PSRAM allows (~30 x 622 KB), pre-roll of 3/4 of the queue (~1 s)
  before the first picture; B pictures are skipped (never I/P) when the queue runs low, the display had to wait,
  or the picture is > 60 ms behind the sound.
- **A/V sync:** the sound is the master. The first sound starts with the first picture (earlier audio dropped, a
  gap filled with silence). Each picture's PTS is compared with the audio clock at its refresh: > 30 ms early ->
  one refresh later, late -> one earlier if possible. Typical offset -20 ms.
- **Position:** the title time comes from the navigation packs (DSI cell elapsed time + cell start), tagged on the
  next picture; the seek bar and chapter display use it.
- **Seeking / chapters:** restart the pipeline at the time map entry (3 s granularity on the test discs), keeping
  the video screen and the last picture up during the pre-roll (no black flash).
- **Conversion on core 0** (default): the decoder's core is the bottleneck; converting there cost 7.8 ms of its
  40 ms. Moved to core 0: 4x fewer skipped pictures on heavy content (V3). `api/video?conv=0` puts it back in the
  decoder (libmpeg2's convert hook; B pictures then never write a full planar frame).

## UI ([main/ui_dvd.c](../main/ui_dvd.c))

- DVD in the drive: a DVD screen over the player (label, title count, main title = longest, Play, the title list,
  eject, settings).
- Playing: LVGL runs on its own screen, its flush callback swapped so the bar's rows go into an overlay buffer
  instead of the panel; the display task blends it (alpha 215) over the video while shown. A tap shows / hides
  it, it hides after 4 s (not while paused). Previous chapter (restarts the chapter after 3 s), -30 s, play/pause,
  +30 s, next chapter, stop, seek bar, volume.

## Web API (test / debug)

| Request | |
|---|---|
| `GET /api/dvd` | Title list `{"label", "titles": [{"n", "vts", "duration_ms", "chapters", "angles"}]}` |
| `GET /api/video?title=N[&chapter=M\|&t=<s>]` | Play (also `skip=0`: no B skipping, `audio=0`: video only) |
| `GET /api/video?stop=1` | Stop |
| `GET /api/video` | Status and the counters since the previous call: decoded/displayed/late/skipped, queue, A/V offset and corrections, audio frames/underruns/buffered, decoder load, conversion and PPA time, refresh rate |
| `GET /api/video?path=/VIDEO_TS/VTS_01_1.VOB[&fast=1\|&nodisp=1]` | Play a VOB file without navigation (as fast as possible / decode only) |
| `GET /api/video?pie=0\|1\|m\|i\|v` | C or PIE (all / MC only / IDCT only); `v` checks every IDCT against the C one and logs mismatches |
| `GET /api/video?probe=1` | PIE instruction probes and the IDCT unit test on the chip (console) |
| `GET /api/video?dump=packed\|fb` | After a stop: the last picture (PPA input) or the frame buffer |
| `GET /api/video?membench=1` | PSRAM memcpy throughput |

## Measurements

| | rev 1.x, 360 MHz | rev 3.2, 400 MHz |
|---|---|---|
| Heavy interlaced clip, decoder alone (C -> PIE + IRAM) | 18.1 -> 28.9 fps | ~37 ms/frame incl. conversion |
| PPA, 720x576 YUV420 -> 990x576 RGB565 | 22.5 ms | 11.5 ms |
| AC-3 stereo, 320 kbit/s | | 10.3 ms per 32 ms frame (core 0) |

The PSRAM bandwidth is the shared limit (panel scan-out ~61 MB/s at 50 Hz, PPA, decoder, conversion). Easy content
plays without skipping; heavy content (fast motion, high bitrate) runs the decoder at ~97 % and skips ~0.5 B
pictures per second on the V3 with the conversion on core 0.

## Not done

- CSS (encrypted discs), menus / VM commands, subtitles, angle selection (angle 1 is played), audio / subtitle
  stream selection (the first AC-3 stream is played).
- MPEG audio, LPCM, DTS.
- Deinterlacing (interlaced content is shown woven).
- The app slot is ~96 % full: the partition table needs bigger app slots before more goes in (needs a cable flash).
