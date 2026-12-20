# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.25)
project(ShadowGcRecomp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE=Release)
endif()

add_library(hashi_gc_dev STATIC third_party/hashi/components/gc-dev/src/gc_dev.c)
target_include_directories(hashi_gc_dev PUBLIC third_party/hashi/components/gc-dev/include)
target_compile_options(hashi_gc_dev PRIVATE -Wall -Wextra)

add_library(hashi_gc_cheats STATIC third_party/hashi/components/gc-cheats/src/gc_cheats.c)
target_include_directories(hashi_gc_cheats PUBLIC third_party/hashi/components/gc-cheats/include)
target_compile_options(hashi_gc_cheats PRIVATE -Wall -Wextra -Wno-unused-parameter)

add_executable(shadow-gc
  host/gc_ax.cpp
  host/gc_host.cpp
  host/gc_disc.cpp
  host/gc_lan.cpp)
target_include_directories(shadow-gc PRIVATE host)
if(WIN32)
  # Windows x64 (LLVM-MinGW): sockets for LAN play; the C++ runtime linked in, so the host is one file
  target_link_libraries(shadow-gc PRIVATE hashi_gc_dev hashi_gc_cheats ws2_32)
  target_link_options(shadow-gc PRIVATE -static)
else()
  target_link_libraries(shadow-gc PRIVATE hashi_gc_dev hashi_gc_cheats dl pthread m)
endif()
target_compile_options(shadow-gc PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)

enable_testing()
add_executable(test_hashi_gc_dev third_party/hashi/components/gc-dev/tests/test_gc_dev.c)
target_link_libraries(test_hashi_gc_dev PRIVATE hashi_gc_dev)
add_test(NAME hashi_gc_dev COMMAND test_hashi_gc_dev)
