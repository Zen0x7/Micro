# SPDX-License-Identifier: AGPL-3.0-only
add_executable(micro_tests test_version.cpp test_memory.cpp)

target_link_libraries(micro_tests PRIVATE micro::micro GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(micro_tests)