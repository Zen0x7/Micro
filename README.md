<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# micro

`micro` is a C++23 library published as `libmicro` (linked with `-lmicro`).

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

### Options

- `MICRO_BUILD_TESTS=ON` — build the test suite.
- `MICRO_BUILD_BENCHMARKS=ON` — build the benchmark suite.

## Install

```sh
cmake --install build --prefix /tmp/micro-install
```

The default install layout follows GNUInstallDirs. Headers are installed under
`include/micro/` and the generated `version.hpp` alongside them.

## Library usage

### CMake (recommended)

```cmake
find_package(micro REQUIRED)
target_link_libraries(your_target PRIVATE micro::micro)        # static
# or
target_link_libraries(your_target PRIVATE micro::micro_shared)  # shared
```

### Direct linking

```sh
g++ -std=c++23 main.cpp -I/tmp/micro-install/include -L/tmp/micro-install/lib -lmicro
```

### Headers

```cpp
#include <micro/micro.hpp>   // umbrella header
#include <micro/version.hpp> // version macros
```

## Static vs shared

The project builds two targets from the same sources:

- `micro` (alias `micro::micro`) — static library, archive `libmicro.a`.
- `micro_shared` (alias `micro::micro_shared`) — shared library, `libmicro.so`
  (output name `micro`).

Both targets expose the same public include directories and version macros.

## Version macros

Version information is generated at configure time from `CMakeLists.txt`
(`project(micro VERSION x.y.z)`). The generated header defines:

```cpp
#define MICRO_MAJOR 1
#define MICRO_MINOR 0
#define MICRO_PATCH 0
```

Access them via:

```cpp
#include <micro/version.hpp>
// MICRO_MAJOR, MICRO_MINOR, MICRO_PATCH
```

The version lives only in `CMakeLists.txt`; do not edit the generated
`version.hpp`.

## License

AGPL-3.0-only. See `LICENSE`.