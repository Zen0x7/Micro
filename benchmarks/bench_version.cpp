// SPDX-License-Identifier: AGPL-3.0-only
#include <benchmark/benchmark.h>
#include <micro/micro.hpp>

static void BM_GetVersion(benchmark::State& state)
{
    for (auto _ : state)
    {
        benchmark::DoNotOptimize(micro::get_version());
    }
}

BENCHMARK(BM_GetVersion);

BENCHMARK_MAIN();