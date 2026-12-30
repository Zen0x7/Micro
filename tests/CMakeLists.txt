# SPDX-License-Identifier: AGPL-3.0-only
include(GoogleTest)

# Annex §6: one binary per component over consolidated TUs; leaves run via
# --gtest_filter. A single PCH owner is shared by all test targets via REUSE_FROM.
function(micro_add_test_target _name)
  add_executable(${_name} ${ARGN})
  target_link_libraries(${_name} PRIVATE micro::micro GTest::gtest_main)

  # Annex §5: section GC and --as-needed on consolidated test TUs only, never on
  # the libmicro archives.
  target_compile_options(${_name} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-ffunction-sections>
    $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-fdata-sections>
  )
  target_link_options(${_name} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wl,--gc-sections>
    $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wl,--as-needed>
  )

  if(NOT MICRO_EMULATED)
    target_compile_definitions(${_name} PRIVATE MICRO_NATIVE_ARCH)
  endif()

  if(MICRO_TSAN)
    # Clang does not predefine __SANITIZE_THREAD__; the death-test guards in
    # test_memory.cpp rely on it to skip death tests under TSan.
    target_compile_definitions(${_name} PRIVATE __SANITIZE_THREAD__)
  endif()

  if(CMAKE_CXX_FLAGS MATCHES "fsanitize=address" OR CMAKE_CXX_FLAGS MATCHES "fsanitize=leak")
    # Clang does not always predefine __SANITIZE_ADDRESS__; ASan runtime mappings
    # pollute /proc/self/maps deltas, so L7 uses core counters instead.
    target_compile_definitions(${_name} PRIVATE MICRO_TESTS_ASAN)
  endif()

  if(CMAKE_CXX_FLAGS MATCHES "--coverage")
    target_compile_definitions(${_name} PRIVATE MICRO_TESTS_GCOV)
  endif()

  if(CMAKE_CXX_FLAGS MATCHES "fsanitize=" OR CMAKE_CXX_FLAGS MATCHES "--coverage")
    # Instrumented builds on shared CI runners cannot enforce wall-clock scaling
    # or stable absolute allocation layout; structural invariants still apply.
    target_compile_definitions(${_name} PRIVATE MICRO_TESTS_INSTRUMENTED)
  endif()

  get_property(_pch_owner GLOBAL PROPERTY MICRO_TEST_PCH_OWNER)
  if(_pch_owner)
    target_precompile_headers(${_name} PRIVATE REUSE_FROM ${_pch_owner})
  else()
    target_precompile_headers(${_name} PRIVATE <gtest/gtest.h> <micro/micro.hpp>)
    set_property(GLOBAL PROPERTY MICRO_TEST_PCH_OWNER ${_name})
  endif()
endfunction()

micro_add_test_target(micro_tests fault_injection.cpp test_version.cpp test_memory.cpp)
target_link_options(micro_tests PRIVATE
  $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wl,--wrap=mmap>
  $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wl,--wrap=mmap64>
  $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-Wl,--wrap=abort>
)

# Annex §5: TSan on arm64 fails in gtest_discover_tests even natively.
if(MICRO_TSAN AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  add_test(NAME micro_tests COMMAND micro_tests)
else()
  gtest_discover_tests(micro_tests)
endif()
