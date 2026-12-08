cmake_minimum_required(VERSION 3.13)
project(vip_workbench)

set(SRC "src/main.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(vip_workbench PRIVATE
    "src/"
    "../../decoder_modules/radio/src"
    "../../source_modules/sdrpp_server_source/src"
)
