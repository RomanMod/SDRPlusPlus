cmake_minimum_required(VERSION 3.13)
project(band_ranker)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

target_include_directories(band_ranker PRIVATE "src/")
