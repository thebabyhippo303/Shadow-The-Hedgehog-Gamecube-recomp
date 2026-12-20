# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The Nimbus Recompilation Project.
#
add_library(hashi_gc_dev STATIC src/gc_dev.c)
add_library(hashi::gc_dev ALIAS hashi_gc_dev)
target_include_directories(hashi_gc_dev PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(hashi_gc_dev PRIVATE -Wall -Wextra)

if(HASHI_BUILD_TESTS)
  add_executable(test_hashi_gc_dev tests/test_gc_dev.c)
  target_link_libraries(test_hashi_gc_dev PRIVATE hashi::gc_dev)
  hashi_configure_test(test_hashi_gc_dev)
  add_test(NAME hashi_gc_dev COMMAND test_hashi_gc_dev)
endif()
