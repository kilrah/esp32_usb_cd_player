# DVD-Video playback (experiment, `dvd` branch, ESP32-P4)

Plays DVD-Video discs on the Guition JC1060P470-V2 (1024x600 panel) with sound: the disc's menus, title list,
chapters, seeking, a transport bar over the video. It links **libmpeg2** and **liba52**, both GPL-2.0-or-later
([components/libmpeg2/README.md](../components/libmpeg2/README.md),
[components/liba52/README.md](../components/liba52/README.md)): the firmware built from this branch is GPL. Keep
it off `main` until the licensing is decided. The CSS code ([main/dvd_css.c](../main/dvd_css.c),
[main/dvd_csstables.h](../main/dvd_csstables.h)) is adapted from libdvdcss, GPL-2.0-or-later too. Only P4 builds
include it (`HAVE_DVD_VIDEO`).

Developed on a rev 1.x P4 (`p4` preset) and mostly a rev 3.2 P4 (`p4v3`, 400 MHz), which is the one that keeps up
with heavy content.

## Pipeline

| Task (core, priority) | Work |
|---|---|
| reader `vread` (0, 7) | Reads the title's cells (sector ranges from the IFO) with `atapi_host_read_data`, 64 KB chunks, 24 chunks (1.5 MB) ahead. Takes the selected audio stream out of the packs right away (so the sound always has ~1.5 s buffered). Unreadable sectors (medium error 03/xx) are skipped: the chunk is read again by 16-sector ECC block and the blocks that fail are zero-filled (the demux skips them, picture and sound resync), as a player skips a bad spot; playback stops after 10 s without a single MPEG pack (an unwritten area of a recordable disc reads blank in places). Counted as `bad_sectors` in `api/video` and the stop log |
| decoder `vdec` (1, **1**) | Demux (video PES, navigation packs: title time; PTS), libmpeg2 with the PIE motion compensation and IDCT. Priority below LVGL (2): the UI stays responsive. Created at boot and kept. Stack 4 KB (~1.1 KB used) in PSRAM: it holds the PIE IDCT's scratch data, and PIE can't store to LP SRAM (which a plain internal allocation may return); DMA-capable internal RAM, used before, is what the USB host, Ethernet and ESP-Hosted need, and it ran out ("no internal RAM for the decoder task", the drive not re-claimed after a disc change). Measured as fast in PSRAM |
| slice worker `vdec2` (0, 2) | Part of each picture's slices ([components/libmpeg2/libmpeg2/slice_mt.c](../components/libmpeg2/libmpeg2/slice_mt.c)): MPEG-2 slices are independent within a picture. The decoder gives the worker a slice while it has fewer than 2 waiting and decodes the others itself (the split follows the load; ~40 % on the worker on heavy content), the worker decodes with its own copy of the decoder state (taken at its first slice of each picture), and the decoder waits for it when the picture's slices are over (a hook in `mpeg2_parse()`), before the picture is reported. Repack mode only (the convert hook needs the rows in order). 4 KB stack and 3 x 64 KB slice slots in PSRAM |
| display `vdisp` (0, 6) | Repacks the planar picture to the PPA's packed YUV420 (interlaced pictures with a linear blend deinterlace, see below), PPA scale + RGB565 into a hidden panel frame buffer (triple buffering), blends the transport bar, flips on the panel refresh (50 Hz for PAL, 59.94 for NTSC, via `board_lcd_set_refresh()`), pictures held for 2 (or 3: pulldown) refreshes |
| audio `dvd_audio` (0, 7) | AC-3 frames (liba52, stereo downmix, player volume, no DRC) or MPEG audio frames (minimp3, CC0: [components/minimp3](../components/minimp3/README.md); Layer I/II/III, mono doubled) to I2S at the stream's rate (48 kHz); the playback clock. AC-3 is a sub-stream of private stream 1 (0x80-0x87), MPEG audio a PES stream of its own (0xC0-0xC7) |
| `vcmd` (0, 4) | UI commands (play, seek, chapter, stop, menu keys and buttons) and the end-of-stream events, in order: runs the VM; start/stop paths share one lock (web API and UI) |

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

## Menus and navigation

- **Opening a disc** reads only `VIDEO_TS.IFO` (title list, the title sets' start sectors), the CSS disc key and the
  VMG menu key: a disc with 32 title sets (57 titles) took 39 s to open when all the IFOs (~0.5 s of drive access
  each, 31 s) and the 65 CSS title keys (~130 ms each) were read up front; now 0.6 s. A background task
  (`dvd_load`) loads the title sets one by one (IFO, the titles' durations: "-" until then, CSS keys) while no
  stream reads the disc (stopped, or a still at the end of a stream), holding the control lock for each step (no
  playback starts during an authentication). What the VM needs earlier is loaded on demand: the IFOs by sector, not
  through the file system (which the video reader holds), and a missing CSS key just before the stream starts
  (`dvd_pgc_key()`, the pipeline stopped).
- **Memory:** every task of the pipeline (decoder, worker, reader, display, control, commands, background loader)
  has its stack in PSRAM, and LVGL allocates from PSRAM (see AGENTS.md: DMA-capable internal RAM ran out and the
  drive couldn't be re-claimed after a disc change). Idle with a 57-title DVD: 77 KB of it free in a 70 KB block,
  75 KB during playback.
- **Streams that start at a seek point or a cell** drop the pictures whose references weren't decoded (pictures
  before the first I picture; B pictures of an open GOP until two references). With our frame buffers a missing
  reference is a NULL pointer: the motion compensation crashed on them (MINUSCULE S2 title 2 from 60 s).
- **IFOs** ([main/dvd_ifo.c](../main/dvd_ifo.c)): any program chain (PGC) loads, first play, VMG menus
  (`VIDEO_TS.VOB`), title set menus (`VTS_nn_0.VOB`) and titles, with its pre/post/cell commands, cell still times
  and commands, palette, audio and subpicture stream control. The IFOs stay cached (up to 4 MB; 32 title sets:
  608 KB). The video reader holds `disc_fs` (a mutex, not a reference count) for as long as a stream plays: discs
  hop between title sets (title 3 -> its menu -> VMG -> VTS 1 menu), and a title set IFO read through the file
  system then blocked the VM's command task for the rest of the title. They are read by sector instead (start
  sectors from the title table, relative to `VIDEO_TS.IFO`'s own sector: taken as absolute, every such read
  missed and fell back to the busy file system, and titles not loaded yet failed from a menu), through the file
  system only for title sets no title refers to, if `disc_fs` is
  free within 1 s. `api/cd/ls` and `api/cd/get` answer 503 while a video plays instead of blocking the server.
- **VM** ([main/dvd_vm.c](../main/dvd_vm.c)): 16 GPRMs (counter mode too), 24 SPRMs, all 7 command types (field
  layouts as in libdvdnav's decoder), links, jumps, CallSS with a resume point, RSM. Each entry point (first play,
  title, menu key, resume, button, cell end) runs until there is something to play, a still or the end. The VM loads
  PGCs into a second buffer, so the playing one is untouched until the pipeline has stopped (a button that only sets
  a register doesn't interrupt anything). Links (LinkPTTN, LinkPGN, LinkCN) go to a program / cell without the PGC's
  pre commands, jumps run them (as libdvdnav): FIREFLY_D1's title 10 links from its pre commands to its own chapter
  2, and running them again looped. Links are followed recursively, at most 64 (then playback stops); the VM only
  runs on the `vcmd` task (24 KB stack in PSRAM: ~19 links overflowed the 4 KB it had, a stack protection fault
  instead of the depth limit), also for `api/video?title=` (queued, no longer run on the web server's 6 KB).
- **Playback by cells:** a stream plays up to the next cell that needs the VM (still time or cell command) or the
  end of the PGC. At the end of the stream the display keeps the last picture (the overlays still follow) and the
  VM decides: still (255 = until a button), cell command, next cell, PGC still, post commands. A new PGC continues
  seamlessly on the last picture. Short streams (a menu's few pictures) end the pre-roll when the decoder is done.
- **Still picture with sound** (a menu with music: one I-frame, then a cell of audio): the pre-roll also ends when the
  audio buffer is 3/4 full; the full buffer then paces the reader (the feed waits up to 1 s, then drops), and the end
  of a stream waits until the sound has played out before the VM continues (also no more cut-off title endings).
  The audio stop log counts dropped bytes and frames discarded before the first picture.
- **Subpictures and buttons** ([main/dvd_menu.c](../main/dvd_menu.c)): in menu domains, the PGC's subpicture
  stream (wide number for 16:9, else 4:3) is assembled from the demux and RLE-decoded; the navigation packs' PCI
  gives the buttons (the button group for the display type), their highlight colors and commands. The subpicture
  with the selected button's highlight (or action colors once activated) is rendered into an ARGB8888 sprite at
  screen scale and blended over the picture by the PPA (per-pixel alpha). Forced selected button, auto-action
  buttons, up/down/left/right navigation, SPRM 8.
- Tested with a DVDStyler-style disc (NTSC 16:9 menus, PAL title): first play -> title menu -> chapter menu pages
  (`LinkPGCN`) -> `JumpVTS_PTT`; menu key and resume; end of title -> `CallSS` root menu.

## Deinterlacing

Interlaced pictures (MPEG-2 `progressive_frame` = 0) are deinterlaced while they are repacked for the PPA, on the
display core: each output line = 1/4 the line above + 1/2 the line + 1/4 the line below (a linear blend; the
neighbours belong to the other field). The chroma rows (which alternate between the fields too in interlaced 4:2:0)
are blended the same way. 4 pixels per 32-bit word, rounding down then up (no bias). The neighbour lines are in
cache: PSRAM traffic is unchanged, it adds ~5 ms of ALU work per frame (12.6 -> 17.8 ms). Progressive pictures
(film) are repacked as before. Not in the conversion-in-the-decoder mode (`conv=0`).

Measured on 120_PALEO (all titles flagged interlaced), title 1 at 50:00, paused: a line-alternation score of the
picture fell 92 % (74732 -> 6098); fine vertical detail gets a little softer, motion keeps a faint ghost. Core 0
runs at ~95 % with it, but the slice worker has the lowest priority there: when the display needs more time, the
worker finishes fewer slices and the decoder (core 1, ~26 % idle) decodes more itself. Playback stayed at 25 fps.

## CSS (scrambled discs)

[main/dvd_css.c](../main/dvd_css.c), adapted from libdvdcss's `css.c` (its `csstables.h` is
[main/dvd_csstables.h](../main/dvd_csstables.h), unchanged): the drive commands go through
`atapi_host_execute_cdb()` as raw MMC CDBs (REPORT KEY, SEND KEY, READ DVD STRUCTURE; fixed reply sizes, so the
allocation length is exact, as the JMicron bridge needs).

- When the disc is opened (`dvd_open`, with all the IFOs): copyright info; if CSS, authentication (bus key), the
  disc key block decrypted with one of libdvdcss's 31 public player keys, then a new authentication and the title
  key for each VOB set (VMG menus, each title set's menus and titles; all zeros: not scrambled). Each PGC carries
  its VOB set's key; the reader descrambles the sectors whose PES scrambling flag is set, before the demux.
- Without authentication the drive refuses scrambled sectors: sense 05/6F/03 ("read of scrambled sector without
  authentication") on the first one. A region mismatch shows as no title key / ASF 0 (logged with the disc's and
  the drive's region masks and the drive's user changes / vendor resets left); changing the drive's region is left
  to the user (it has a limited number of changes).
- **Region refusals: title keys cracked** (as libdvdcss / VLC). A drive with no region set (RPC state 0, mask
  ff) or set to another region gives the disc key, but refuses every title key (sense 05/6F/04), and the refusal
  resets the authentication: from then on every scrambled sector read fails with 05/6F/03. So after the first
  refusal (`css.refused`): read sector 0, authenticate again with the disc key (ASF 1: the drive reads scrambled
  sectors again, whatever its region), never ask for a title key again, and crack each VOB set's key from its
  sectors (`dvd_css_crack_key()`, libdvdcss's `CrackTitleKey`/`AttackPattern`/`RecoverTitleKey`: a repeating
  pattern before the scrambled part at 0x80 is taken as plain text). Stops at the first key found, at a non-MPEG
  sector (end of the VOB set), or after 2000 sectors without a scrambled one (not scrambled). FIREFLY_D1 (region
  1) in a drive with no region set: 15 VOB sets, all cracked in ~6 s (most within 3-425 sectors, the two big menu
  sets ~1.5 s each), menus and titles play cleanly. The reader also authenticates again once per stream if a read
  fails with 05/6F.
- **When CSS fails anyway** (no ASF after the disc key, no disc key, a key not cracked within 16384 sectors):
  `dvd_css_problem()` gives the reason ("A CSS title key couldn't be recovered (the drive has no DVD region set)",
  "The drive won't read scrambled sectors: region 2 disc, the drive is set to region 1"), shown on the DVD screen
  (under Play), in the web UI's DVD card and as `dvd.error` in `/api/status`. A read refused with 05/6F, or a
  scrambled sector in a VOB set without a key (fed to the decoder, they gave a few garbage frames), stops playback
  with that message instead of ending the cell: the VM then looped on a menu whose cell command links back to
  itself, twice a second, forever (seen as a lock-up).
- Tested with a region 2 disc (all 3 VOB sets scrambled) in a drive set to region 2: keys at boot in ~0.4 s,
  descrambling ~3 % of core 0 at 1 MB/s.

## UI ([main/ui_dvd.c](../main/ui_dvd.c))

- DVD in the drive: a DVD screen over the player (label, title count, main title = longest, Play = the disc's first
  play and menus, the title list = a title directly, eject, settings).
- Menus: a tap on a button activates it; a tap elsewhere does nothing (a long press shows the bar, for stop and
  volume). The bar hides when a menu starts. Button rectangles are often only the highlight (FIREFLY_D1's episode
  menus: a ~43x40 arrow beside each line of text), so a tap outside every button takes the one on the same row
  (`dvd_menu_hit()`: tap within its height ±8 video pixels and 240 to the side; nearest vertical centre, then
  nearest horizontally).
- Playing: LVGL runs on its own screen, its flush callback swapped so the bar's rows go into an overlay buffer
  instead of the panel; the display task blends it (alpha 215) over the video while shown. A tap shows / hides
  it, it hides after 4 s (not while paused). Previous chapter (restarts the chapter after 3 s), -30 s, play/pause,
  +30 s, next chapter, stop, menu (in a title: the root menu; in a menu: resume), seek bar, volume.

## Web UI ([main/web/index.html](../main/web/index.html))

With a DVD in the drive, a DVD card replaces the CD card and track list: label, state (Stopped / Menu / Title n,
chapter), seek bar, transport (previous / next chapter, -30 / +30 s, Play = the disc's first play, then play / pause,
stop, eject), Menu (root), Title menu and Resume, and while a menu with buttons is up, arrows and OK. The title list
(the longest one labelled "Main title") starts a title directly. Settings has "Deinterlace video" (also in the
on-screen settings, Player page; stored in NVS, namespace `video`, default on).

`/api/status` has a `dvd` object on builds with DVD video (the page hides the DVD parts without it):
`{"disc", "label", "titles", "active", "menu", "paused", "title", "chapter", "chapters", "pos", "len"` (s)`,
"buttons", "resume", "deint"}`. Commands (`POST /api/cmd?c=...&v=...`, queued like the screen's): `dvd_play`
(first play, or play / pause), `dvd_stop`, `dvd_title&v=n`, `dvd_chapter&v=n`, `dvd_prev`, `dvd_next`,
`dvd_seek&v=s`, `dvd_skip&v=±s`, `dvd_menu&v=3|2` (root / title), `dvd_resume`, `dvd_key&v=0-4` (up, down, left,
right, OK), `dvd_btn&v=n`, `deint&v=0|1`. Chapter and seek commands answer 400 in a menu or when stopped.

## Web API (test / debug)

| Request | |
|---|---|
| `GET /api/dvd` | Title list `{"label", "titles": [{"n", "vts", "duration_ms", "chapters", "angles"}], "vm": {domain, PGC, cell, button, registers}, "menu": {subpicture, sprite, buttons}, "playing", "eos", "still"}` |
| `GET /api/dvd?first=1` | Start the disc with its first play PGC (menus) |
| `GET /api/dvd?key=up\|down\|left\|right\|enter`, `?btn=N`, `?menu=root\|title`, `?resume=1` | Remote control: move the highlight, activate a button, menu key, back to the title |
| `GET /api/video?title=N[&chapter=M\|&t=<s>]` | Play (also `skip=0`: no B skipping (it is on by default, also for playback started by the menus), `audio=0`: video only) |
| `GET /api/video?stop=1` | Stop |
| `GET /api/video` | Status and the counters since the previous call: decoded/displayed/late/skipped, queue, A/V offset and corrections, audio frames/underruns/buffered, decoder load, conversion and PPA time, refresh rate |
| `GET /api/video?path=/VIDEO_TS/VTS_01_1.VOB[&fast=1\|&nodisp=1]` | Play a VOB file without navigation (as fast as possible / decode only) |
| `GET /api/video?pie=0\|1\|m\|i\|v` | C or PIE (all / MC only / IDCT only); `v` checks every IDCT against the C one and logs mismatches |
| `GET /api/video?probe=1` | PIE instruction probes and the IDCT unit test on the chip (console) |
| `GET /api/video?dump=packed\|fb` | After a stop: the last picture (PPA input) or the frame buffer |
| `GET /api/video?dump=screen` | The frame buffer on screen, also while playing (RGB565 1024x600). Copied first: streaming the buffer itself took ~1 s while the display redrew it, so captures were stacks of bands from successive pictures (not a decoding fault) |
| `GET /api/video?mt=0\|1` | Slices on one core / both cores (default), from the next start; the stats show `worker_busy` and `slices_on_worker` |
| `GET /api/video?deint=0\|1` | Interlaced pictures woven / deinterlaced (default), at once (a paused picture is drawn again), stored like the setting; the stats show `deinterlaced_pct` |
| `GET /api/video?pause=1` | Play / pause toggle (test: compare a paused picture with `deint=0` and `deint=1`) |
| `GET /api/video?membench=1` | PSRAM memcpy throughput |
| `GET /api/video?cpu=<ms>` | CPU load per task and per core over the window (FreeRTOS run time stats, enabled in `sdkconfig.defaults.esp32p4`) |

## Measurements

| | rev 1.x, 360 MHz | rev 3.2, 400 MHz |
|---|---|---|
| Heavy interlaced clip, decoder alone (C -> PIE + IRAM) | 18.1 -> 28.9 fps | ~37 ms/frame incl. conversion |
| PPA, 720x576 YUV420 -> 990x576 RGB565 | 22.5 ms | 11.5 ms |
| AC-3, downmixed to stereo | | 1.8 ms per 32 ms frame (core 0); was 10.3 ms with liba52's `double` FFT temporaries (software on the single-precision FPU, see [components/liba52/README.md](../components/liba52/README.md)) |
| MPEG-1 Layer II stereo | | 1.6 ms per 24 ms frame (core 0) |
| CSS descrambling | | ~3 % of core 0 at 1 MB/s |
| Repack 720x576, woven / with the blend deinterlace | | 12.6 / 17.8 ms per frame (core 0) |

CPU load per core (V3, `api/video?cpu=10000`, ALPS_FLYING title 1 at 2:45, heavy interlaced, AC-3):

| | one core | slices on both cores |
|---|---|---|
| Decoding without B skipping (`skip=0`) | 23.1 fps (falls behind, A/V -0.4 s) | 25.0 fps (real time) |
| B pictures skipped (default), 10 s | 21 | 0 |
| Core 1: decoder / idle | 94 % / 2 % | 77 % / 19 % |
| Core 0: slice worker / idle | - / 60 % | 46 % (39 % of the slices) / 12 % |
| Decode only (`nodisp=1`, start of the VOB) | 45.5 fps | 53.4 fps |

The worker takes up to half of the slices, but decoding only gets ~17 % faster: both cores read reference pictures and
write frames through the same PSRAM and L2 cache.

The PSRAM bandwidth is the shared limit (panel scan-out ~61 MB/s at 50 Hz, PPA, decoder, conversion). Easy content
plays without skipping; heavy content (fast motion, high bitrate) runs the decoder at ~97 % and skips ~0.5 B
pictures per second on the V3 with the conversion on core 0.

## Not done

- CSS with drives that won't authenticate at all, or won't read scrambled sectors after the disc key (ASF 0): an
  RPC-2 drive set to another region may do that, where one with no region set doesn't. Title keys are cracked
  from the sectors, but the sectors have to be readable.
- Subtitles (subpictures are only shown in menus), angle selection (angle 1 is played),
  audio / subtitle stream selection from the UI (the VM's audio stream, else the first available one, is played).
- VM: navigation timer (SPRM 9/10, logged), parental management, VOBU stills, highlight time windows (a button
  table holds until the next one), forced-activate buttons, menu languages other than the first / English,
  chapters spanning several PGCs.
- LPCM, DTS.
- Better deinterlacing: the blend softens vertical detail everywhere and leaves a faint ghost on motion. Bob (each
  field on its own at 50 Hz) would need two PPA scalings per frame and per-field repacking (the packed format has U
  on even and V on odd lines); motion-adaptive blending would keep static areas sharp for more CPU.
- The app slot is ~96 % full: the partition table needs bigger app slots before more goes in (needs a cable flash).
