cmake_minimum_required(VERSION 3.13)
project(dab_decoder)

set(SRC "src/main.cpp")

set(WELLE_SRC_DIR "" CACHE PATH "Path to welle.io src directory")
set(WELLE_LIB "" CACHE FILEPATH "Path to libwelle.a")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(dab_decoder PRIVATE
    "src/"
    "${WELLE_SRC_DIR}/backend"
    "${WELLE_SRC_DIR}/input"
    "${WELLE_SRC_DIR}/various"
    "${WELLE_SRC_DIR}/libs/fec"
)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFTW3F REQUIRED fftw3f)

target_include_directories(dab_decoder PRIVATE ${FFTW3F_INCLUDE_DIRS})

target_link_libraries(dab_decoder PRIVATE
    "${WELLE_LIB}"
    ${FFTW3F_LIBRARIES}
    faad
    mpg123
    airspy
    pthread
)
