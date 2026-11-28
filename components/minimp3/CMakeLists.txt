# minimp3 (CC0): MPEG-1/2 audio Layer I/II/III decoder, for the MPEG audio of DVD-Video (P4 only)
idf_component_register(SRCS "minimp3.c"
                       INCLUDE_DIRS "include")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-function -Wno-sign-compare)
