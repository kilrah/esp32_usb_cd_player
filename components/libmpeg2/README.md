# libmpeg2 0.5.1 (GPL-2.0-or-later) — DVD video experiment

**License:** libmpeg2 is GPL-2.0-or-later (see [COPYING](COPYING)). Linking it makes the firmware GPL. It is only
used by the DVD video experiment (`main/video.c`, P4 only) on the `dvd` branch; the rest of the player is
Apache-2.0 / Unlicense. Decide on the licensing before merging any of this into `main`.

Source: Debian's `mpeg2dec_0.5.1.orig.tar.gz` (SHA-256 dee22e893cb5fc2b2b6ebd60b88478ab8556cb3b93f9a0d7ce8f3b61851871d4),
`libmpeg2/` C sources only (no architecture-specific files, no `convert/`).

Changes for the ESP32-P4:

- `motion_comp_pie.S`: all 16 motion compensation cases with the PIE (128-bit SIMD), bit-exact with the C versions.
- `idct_pie.S`: IDCT column pass + clip + store/add with the PIE (the C row pass stays: it is faster on sparse
  blocks), bit-exact; also a PIE row pass (unused). Doesn't use `esp.vsl.32`: on rev 3.x it returns -1 for
  negative lanes.
- `idct.c`, `motion_comp.c`: select the PIE versions on the P4; C references exported for tests.
- `header.c`: clears the ids of the 3 frame buffer slots (custom frame buffers reported garbage ids before).
- `linker.lf`: decoder code and tables in internal RAM (+5 %).
- `slice_mt.c` (new), `decode.c`, `mpeg2.h`: slices on both cores. `mpeg2_parse()` calls `mpeg2_slice_dispatch`
  instead of `mpeg2_slice()` when it is set, and `mpeg2_slices_sync` when a picture's slices are over; the worker
  task decodes the slices it is given with its own copy of the decoder state. On heavy content: 23 -> 25 fps
  (real time) on a rev 3.2 P4, ~40 % of the slices on the worker (see `docs/DVD.md`).

Heavy interlaced DVD content (7.6 Mbit/s, fast motion): 18 fps in plain C, 29 fps with the PIE and internal RAM on
a rev 1.x P4 at 360 MHz (decoder alone).
