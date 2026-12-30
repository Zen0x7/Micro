<!-- SPDX-License-Identifier: AGPL-3.0-only -->
<h1 align="center">Micro</h1>

<p align="center">
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=alert_status" alt="Quality gate status"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=coverage" alt="Coverage"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=duplicated_lines_density" alt="Duplicated Lines (%)"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=ncloc" alt="Lines of code"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=reliability_rating" alt="Reliability Rating"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=security_rating" alt="Security Rating"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=sqale_rating" alt="Maintainability Rating"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=sqale_index" alt="Technical Debt"></a>
</p>

<p align="center">
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=software_quality_maintainability_issues" alt="Maintainability issues"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=software_quality_reliability_issues" alt="Reliability issues"></a>
<a href="https://sonarcloud.io/summary/new_code?id=Zen0x7_Micro"><img src="https://sonarcloud.io/api/project_badges/measure?project=Zen0x7_Micro&metric=software_quality_security_issues" alt="Security issues"></a>
</p>

<p align="center">
<a href="https://codecov.io/gh/Zen0x7/Micro"><img src="https://codecov.io/gh/Zen0x7/Micro/branch/master/graph/badge.svg?token=7XJAM16WDR" alt="codecov"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/ci.yml"><img src="https://github.com/Zen0x7/Micro/actions/workflows/ci.yml/badge.svg?branch=master" alt="ci (native amd64)"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/ci-arm64.yml"><img src="https://github.com/Zen0x7/Micro/actions/workflows/ci-arm64.yml/badge.svg?branch=master" alt="ci (native arm64)"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/ci-qemu.yml"><img src="https://github.com/Zen0x7/Micro/actions/workflows/ci-qemu.yml/badge.svg?branch=master" alt="ci (QEMU multi-arch)"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/codeql.yml"><img src="https://github.com/Zen0x7/Micro/actions/workflows/codeql.yml/badge.svg?branch=master" alt="codeql"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/dependabot/dependabot-updates"><img src="https://github.com/Zen0x7/Micro/actions/workflows/dependabot/dependabot-updates/badge.svg?branch=master" alt="Dependabot Updates"></a>
<a href="https://github.com/Zen0x7/Micro/actions/workflows/release.yml"><img src="https://github.com/Zen0x7/Micro/actions/workflows/release.yml/badge.svg?branch=master" alt="release"></a>
</p>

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