cmake_minimum_required(VERSION 3.13)
project(websdr_source)

set(SRC
    "src/main.cpp"
    "../kiwisdr_source/src/ws_client.cpp"
)

include(${SDRPP_MODULE_CMAKE})

find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)

target_include_directories(websdr_source PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/source_modules/kiwisdr_source/src"
    "${CMAKE_SOURCE_DIR}/decoder_modules/radio/src"
)
target_link_libraries(websdr_source PRIVATE OpenSSL::SSL OpenSSL::Crypto CURL::libcurl)
if (WIN32)
    target_link_libraries(websdr_source PRIVATE ws2_32 shell32)
endif ()
