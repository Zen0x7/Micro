# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.20)

project(micro VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# CMake < 3.30 does not map CXX_STANDARD 23 to a compiler flag, which leaves
# QEMU images (CMake 3.28) compiling in C++17 and hiding <expected>.
if(CMAKE_VERSION VERSION_LESS 3.30)
  # Unset CMAKE_CXX_STANDARD so CMake does not append its own -std= flag after
  # ours; -std=c++23 becomes the single, authoritative dialect flag.
  unset(CMAKE_CXX_STANDARD)
  unset(CMAKE_CXX_STANDARD_REQUIRED)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-std=c++23>)
endif()

option(MICRO_BUILD_TESTS "Build the test suite" OFF)
option(MICRO_BUILD_BENCHMARKS "Build the benchmark suite" OFF)
option(MICRO_MEMORY_DEBUG "Enable out-of-line memory debug instrumentation" OFF)
option(MICRO_EMULATED "Build under QEMU user-mode emulation" OFF)

include(CheckCXXCompilerFlag)

# Annex §5: compact debug info in non-Release builds, symbolizable by ASan/UBSan.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(
    $<$<NOT:$<CONFIG:Release>>:-g1>
    $<$<NOT:$<CONFIG:Release>>:-gz=zlib>
  )
endif()

# Annex §5: mold everywhere except TSAN builds (bfd), only when mold is available.
set(MICRO_TSAN OFF)
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=thread")
  set(MICRO_TSAN ON)
  set(MICRO_LINKER "bfd")
else()
  check_cxx_compiler_flag("-fuse-ld=mold" MICRO_SUPPORTS_MOLD)
  find_program(MOLD_EXECUTABLE NAMES mold)
  if(MICRO_SUPPORTS_MOLD AND MOLD_EXECUTABLE)
    set(MICRO_LINKER "mold")
  endif()
endif()
if(MICRO_LINKER)
  foreach(_flag CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS)
    string(REGEX REPLACE "(^| )-fuse-ld=[^ \t]+" "" _clean "${${_flag}}")
    string(STRIP "${_clean}" _clean)
    set(${_flag} "${_clean} -fuse-ld=${MICRO_LINKER}" CACHE STRING "" FORCE)
  endforeach()
endif()

# Annex §5: per-TU compile timing printed in build logs (CMake 3.21+).
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.21)
  set_property(DIRECTORY PROPERTY RULE_LAUNCH_COMPILE "${CMAKE_COMMAND} -E time")
endif()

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
    target_compile_definitions(${_t} PUBLIC MICRO_MEMORY_DEBUG)
  endif()
endforeach()

option(MICRO_ENABLE_CLANG_TIDY "Run clang-tidy on the library target" ON)
if(MICRO_ENABLE_CLANG_TIDY)
  find_program(CLANG_TIDY_EXE NAMES clang-tidy)
  if(CLANG_TIDY_EXE)
    set_target_properties(micro PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
  endif()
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
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)
    if(TARGET benchmark)
      target_compile_options(benchmark PRIVATE -w)
    endif()
    if(TARGET benchmark_main)
      target_compile_options(benchmark_main PRIVATE -w)
    endif()
    add_subdirectory(benchmarks)
endif()

install(TARGETS micro micro_shared EXPORT microTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(EXPORT microTargets
    FILE microTargets.cmake
    NAMESPACE micro::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/micro
)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/microConfig.cmake"
"# SPDX-License-Identifier: AGPL-3.0-only\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/microTargets.cmake\")\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/microConfig.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/micro)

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
