# libmpeg2 0.5.1 (GPL-2.0-or-later, see COPYING), C reference paths only
set(pie_srcs "")
if(IDF_TARGET STREQUAL "esp32p4")
    set(pie_srcs "libmpeg2/motion_comp_pie.S" "libmpeg2/idct_pie.S" # PIE SIMD (ESP32-P4)
                 "libmpeg2/slice_mt.c")                               # slices on both cores
endif()
idf_component_register(SRCS "libmpeg2/alloc.c" "libmpeg2/cpu_accel.c" "libmpeg2/cpu_state.c" "libmpeg2/decode.c"
                            "libmpeg2/header.c" "libmpeg2/idct.c" "libmpeg2/motion_comp.c" "libmpeg2/slice.c"
                            ${pie_srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "." "libmpeg2"
                       PRIV_REQUIRES esp_timer
                       LDFRAGMENTS "linker.lf") # decoder code and tables in internal RAM: +5 %
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-but-set-variable -Wno-implicit-fallthrough
                       -Wno-sign-compare -Wno-unused-variable -Wno-maybe-uninitialized -Wno-old-style-declaration)
