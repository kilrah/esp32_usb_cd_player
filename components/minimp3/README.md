# minimp3 (CC0)

MPEG-1/2 audio decoder (Layers I, II and III) by lieff: https://github.com/lieff/minimp3, `minimp3.h` and
`LICENSE` from commit 48e3a085f0e1a99446b34614e1e7f17f09dc2e82, unchanged. Public domain (CC0 1.0, see
[LICENSE](LICENSE)), so unlike `liba52` and `libmpeg2` it adds no license obligation.

Used by `main/dvd_audio.c` for DVD-Video MPEG audio (usually MPEG-1 Layer II, 48 kHz): `dvd_audio.c` finds the frames
itself and hands `mp3dec_decode_frame()` exactly one frame at a time. The decoder keeps a ~17 KB scratch area on the
stack of the caller (the `dvd_audio` task, stack in PSRAM).
