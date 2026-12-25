cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(GRIB_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_grib.c
        ${CMAKE_CURRENT_SOURCE_DIR}/grib_draw.c
)

# The messages are read in grib_draw.c. OpenJPEG decodes the fields packed in
# JPEG 2000, libaec those in CCSDS, zlib (emscripten's port) those in PNG.
# grib_draw.c comes first: it has the allocator of OpenJPEG, opj_malloc() and
# the others, in place of the one of the archive.
SET(GRIB_LIBS
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libopenjp2.a
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libaec.a
)

SET(GRIB_INC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/include/openjpeg
        ${CMAKE_CURRENT_SOURCE_DIR}/include/libaec
)

add_filter(grib
        "${GRIB_SRC}"
        "${GRIB_LIBS}"
        []
        ""
        "${GRIB_INC}"
        "-s USE_ZLIB=1 -lz"
        "1")
