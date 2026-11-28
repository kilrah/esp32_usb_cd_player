# liba52 0.7.4 (GPL-2.0-or-later) — DVD video experiment

**License:** GPL-2.0-or-later (see [COPYING](COPYING)); linking it makes the firmware GPL. Used only by the DVD
audio of the video experiment on the `dvd` branch (like `components/libmpeg2`).

Source: Debian's `a52dec_0.7.4.orig.tar.gz` (SHA-256 a21d724ab3b3933330194353687df82c475b5dfb997513eef4c25de6c865ec33),
`liba52/` C sources only. Float samples; runs from flash (internal RAM is short; audio needs little CPU).

One local change: the FFT butterflies in `liba52/imdct.c` (`ifft2`, `ifft4`, `ifft8`, `ifft_pass`) used `double`
temporaries, which the ESP32-P4 (single-precision FPU) computes in software; they are `sample_t` (float) now. Also
compiled with `-fsingle-precision-constant` (unsuffixed constants like `LEVEL_3DB` in the per-coefficient code).
Together: AC-3 decoding went from ~10 ms to ~1.8 ms per 32 ms frame (downmixed to stereo; rev 3.2 P4 at 400 MHz).
