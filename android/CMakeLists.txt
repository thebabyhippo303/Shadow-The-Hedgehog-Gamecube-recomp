# SPDX-License-Identifier: GPL-3.0-only
# Android arm64: the host as libmain.so, which SDL's Java side loads and starts (SDL_main in android_main.cpp).
# Built by android/build.sh with the Android NDK; the renderer (Eye of Providence) and SDL3 come from its Android build.
cmake_minimum_required(VERSION 3.25)
project(ShadowAndroidHost LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(HASHI "${ROOT}/third_party/hashi/components")

add_library(main SHARED
  android_main.cpp
  ${ROOT}/host/gc_host.cpp
  ${ROOT}/host/gc_ax.cpp
  ${ROOT}/host/gc_disc.cpp
  ${ROOT}/host/gc_lan.cpp
  ${HASHI}/gc-dev/src/gc_dev.c
  ${HASHI}/gc-cheats/src/gc_cheats.c)
set_source_files_properties(${ROOT}/host/gc_host.cpp PROPERTIES COMPILE_DEFINITIONS "main=shadow_host_main")
target_include_directories(main PRIVATE ${ROOT}/host ${HASHI}/gc-dev/include ${HASHI}/gc-cheats/include)
target_compile_options(main PRIVATE -O3 -Wno-unused-parameter -Wno-unused-function)
target_link_libraries(main PRIVATE log android dl)
target_link_options(main PRIVATE "LINKER:-z,defs" "LINKER:-z,max-page-size=16384")
