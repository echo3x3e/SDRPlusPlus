cmake_minimum_required(VERSION 3.13)
project(kiwisdr_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)

target_include_directories(kiwisdr_source PRIVATE "${CMAKE_SOURCE_DIR}/decoder_modules/radio/src")
target_link_libraries(kiwisdr_source PRIVATE OpenSSL::SSL OpenSSL::Crypto CURL::libcurl)
if (WIN32)
    target_link_libraries(kiwisdr_source PRIVATE ws2_32 shell32)
endif ()
