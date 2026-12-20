# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The Nimbus Recompilation Project.
#
add_library(hashi_gc_cheats STATIC src/gc_cheats.c)
add_library(hashi::gc_cheats ALIAS hashi_gc_cheats)
target_include_directories(hashi_gc_cheats PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(hashi_gc_cheats PRIVATE -Wall -Wextra)

if(HASHI_BUILD_TESTS)
  add_executable(test_hashi_gc_cheats tests/contract_check.c)
  target_include_directories(test_hashi_gc_cheats PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
  hashi_configure_test(test_hashi_gc_cheats)
  add_test(NAME hashi_gc_cheats
    COMMAND test_hashi_gc_cheats
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/handler.ini
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/encrypted.ini
  )
endif()
