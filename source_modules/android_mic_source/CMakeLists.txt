cmake_minimum_required(VERSION 3.13)
project(android_mic_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_link_libraries(android_mic_source PRIVATE aaudio)
