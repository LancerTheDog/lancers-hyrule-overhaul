cmake_minimum_required(VERSION 3.26)
project(lancers_hyrule_overhaul CXX)
# The game headers need C++23.
set(CMAKE_CXX_STANDARD 23)
if (NOT DUSKLIGHT_VERSION)
    set(DUSKLIGHT_VERSION "v2.0.4")
endif ()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchDusklight.cmake")
add_subdirectory("${DUSKLIGHT_DIR}/sdk" dusklight-sdk EXCLUDE_FROM_ALL)
add_mod(lancers_hyrule_overhaul
        FEATURES game webgpu
        SOURCES src/mod.cpp
        MOD_JSON mod.json
        RES_DIR res)
