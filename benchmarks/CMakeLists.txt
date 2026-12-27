# SPDX-License-Identifier: AGPL-3.0-only
add_executable(micro_bench bench_version.cpp)

target_link_libraries(micro_bench PRIVATE micro::micro benchmark::benchmark)