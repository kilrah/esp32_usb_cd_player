# liba52 0.7.4 (GPL-2.0-or-later, see COPYING): AC-3 decoder for the DVD video experiment (P4 only)
idf_component_register(SRCS "liba52/bitstream.c" "liba52/imdct.c" "liba52/bit_allocate.c" "liba52/parse.c"
                            "liba52/downmix.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "." "liba52")
# Runs from flash: audio needs a few % of a core, and internal RAM is needed elsewhere (decoder stack, DMA)
# -fsingle-precision-constant: the P4's FPU is single precision only, and constants like LEVEL_3DB (0.7071...,
# unsuffixed) made the per-coefficient dither and coupling products double-precision software calls
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -fsingle-precision-constant -Wno-unused-but-set-variable -Wno-implicit-fallthrough
                       -Wno-sign-compare -Wno-unused-variable -Wno-maybe-uninitialized -Wno-old-style-declaration
                       -Wno-unused-function
                       # 2002 idioms: ifft_pass() gets "roots16 - 4" but only reads weight[n..] (in bounds); the tables
                       # shift negative constants
                       -Wno-array-bounds -Wno-shift-negative-value)
