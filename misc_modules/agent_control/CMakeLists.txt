cmake_minimum_required(VERSION 3.13)
project(agent_control)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(agent_control PRIVATE "src/")
target_include_directories(agent_control PRIVATE "../../decoder_modules/radio/src")
target_include_directories(agent_control PRIVATE "../../source_modules/sdrpp_server_source/src")
