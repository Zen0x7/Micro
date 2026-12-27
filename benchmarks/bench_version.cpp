// SPDX-License-Identifier: AGPL-3.0-only
#include <benchmark/benchmark.h>
#include <micro/version.hpp>

static void BM_VersionMajor(benchmark::State& state)
{
    for (auto _ : state)
    {
        benchmark::DoNotOptimize(MICRO_MAJOR);
    }
}

BENCHMARK(BM_VersionMajor);

BENCHMARK_MAIN();