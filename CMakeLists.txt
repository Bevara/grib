cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(GRIB_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_grib.c
        ${CMAKE_CURRENT_SOURCE_DIR}/tile_pipe.c
        ${CMAKE_CURRENT_SOURCE_DIR}/grib_draw.c
)

# The messages are read in grib_draw.c. libaec decodes the fields packed in CCSDS,
# and those in JPEG 2000 go to another filter. inflate(), for those in PNG, is in
# the solver: zlib only gives its header here.
SET(GRIB_LIBS
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libaec.a
)

SET(GRIB_INC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/include/libaec
)

set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/grib_draw.c PROPERTIES COMPILE_FLAGS "-sUSE_ZLIB=1")

add_filter(grib
        "${GRIB_SRC}"
        "${GRIB_LIBS}"
        []
        ""
        "${GRIB_INC}"
        ""
        "1")
