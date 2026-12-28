# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.20)

project(micro VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MICRO_BUILD_TESTS "Build the test suite" OFF)
option(MICRO_BUILD_BENCHMARKS "Build the benchmark suite" OFF)
option(MICRO_MEMORY_DEBUG "Enable out-of-line memory debug instrumentation" OFF)

set(MICRO_MEMORY_SOURCES
    src/memory/types.cpp
    src/memory/detail/side_table.cpp
    src/memory/detail/core.cpp
    src/memory/process_memory.cpp
    src/memory/region.cpp
    src/memory/thread_memory.cpp
    src/memory/scoped_memory.cpp
    src/memory/helpers.cpp
)

add_library(micro STATIC src/micro.cpp ${MICRO_MEMORY_SOURCES})
add_library(micro_shared SHARED src/micro.cpp ${MICRO_MEMORY_SOURCES})
set_target_properties(micro_shared PROPERTIES OUTPUT_NAME micro)
add_library(micro::micro ALIAS micro)
add_library(micro::micro_shared ALIAS micro_shared)

foreach(_t micro micro_shared)
  target_include_directories(${_t}
    PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
      $<INSTALL_INTERFACE:include>
  )
  target_compile_options(${_t} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-fno-exceptions>
  )
  if(MICRO_MEMORY_DEBUG)
    target_compile_definitions(${_t} PRIVATE MICRO_MEMORY_DEBUG)
  endif()
endforeach()

find_program(CLANG_TIDY_EXE NAMES clang-tidy)
if(CLANG_TIDY_EXE)
  set_target_properties(micro PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
endif()

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/micro/version.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/micro/version.hpp
    @ONLY
)

include(GNUInstallDirs)

if(MICRO_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.14.0
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    if(TARGET gtest)
      target_compile_options(gtest PRIVATE -w)
    endif()
    if(TARGET gtest_main)
      target_compile_options(gtest_main PRIVATE -w)
    endif()
    enable_testing()
    add_subdirectory(tests)
endif()

if(MICRO_BUILD_BENCHMARKS)
    include(FetchContent)
    FetchContent_Declare(
        googlebenchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG v1.8.3
    )
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)
    if(TARGET benchmark)
      target_compile_options(benchmark PRIVATE -w)
    endif()
    if(TARGET benchmark_main)
      target_compile_options(benchmark_main PRIVATE -w)
    endif()
    add_subdirectory(benchmarks)
endif()

install(TARGETS micro micro_shared
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/micro
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/micro/version.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/micro)

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
        DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/micro)

# CPack
set(CPACK_PACKAGE_NAME "micro")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VENDOR "Micro - Ian Torres")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "micro C++23 library")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_GENERATOR "DEB;RPM;TGZ;ZIP;TXZ;TBZ2;7Z")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Ian Torres")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
               ${CMAKE_CURRENT_BINARY_DIR}/copyright COPYONLY)
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA "${CMAKE_CURRENT_BINARY_DIR}/copyright")
set(CPACK_RPM_PACKAGE_LICENSE "AGPL-3.0-only")
include(CPack)