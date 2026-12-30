# SPDX-License-Identifier: AGPL-3.0-only
add_executable(micro_bench bench_version.cpp)

target_link_libraries(micro_bench PRIVATE micro::micro benchmark::benchmark)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench_memory.cpp")
  add_executable(micro_bench_memory bench_memory.cpp)
  target_link_libraries(micro_bench_memory PRIVATE micro::micro benchmark::benchmark)
endif()
