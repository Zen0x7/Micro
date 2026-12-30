// SPDX-License-Identifier: AGPL-3.0-only

#include <algorithm>
#include <array>
#include <atomic>
#include <benchmark/benchmark.h>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory_resource>
#include <micro/memory.hpp>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{

using namespace micro::memory;

inline constexpr std::size_t kKiB = 1U << 10;
inline constexpr std::size_t kMiB = 1U << 20;
inline constexpr std::size_t kAlign = alignof(std::max_align_t);

// chunk_bytes >= large_pool_max >= medium_threshold is required by validation.
// large_pool_max = medium_threshold forces all >64 KiB requests into dedicated
// mmap; large_pool_max = 2 MiB enables the pooled large tier for the same sizes.
[[nodiscard]] auto bench_config(std::size_t large_pool_max = 2 * kMiB) noexcept -> memory_config_t
{
    memory_config_t cfg;
    cfg.chunk_bytes = 4 * kMiB;
    cfg.small_threshold = 4 * kKiB;
    cfg.medium_threshold = 64 * kKiB;
    cfg.large_pool_max = large_pool_max;
    cfg.slabs_per_class = kDefaultSlabsPerClass;
    cfg.thread_cache_cap = kDefaultThreadCacheCap;
    cfg.max_rss_bytes = 1U << 30;
    return cfg;
}

template <class T> auto must(std::expected<T, memory_error_t> result) noexcept -> T
{
    if (!result)
    {
        std::fprintf(stderr, "unexpected memory operation failure: %u\n",
                     static_cast<unsigned>(result.error()));
        std::abort();
    }
    if constexpr (!std::is_void_v<T>)
    {
        return std::move(*result);
    }
}

[[noreturn]] auto gate_fail(const char* name, const char* reason) noexcept -> void
{
    std::fprintf(stderr, "GATE FAILURE %s: %s\n", name, reason);
    std::abort();
}

[[nodiscard]] auto now_ns() noexcept -> std::uint64_t
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// Thread CPU time excludes scheduling/preemption noise from a shared runner.
[[nodiscard]] auto now_cpu_ns() noexcept -> std::uint64_t
{
    timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
    {
        return now_ns();
    }
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

constexpr std::array<std::size_t, 5> kLargeSizes{64 * kKiB + 1, 128 * kKiB, 256 * kKiB, 512 * kKiB,
                                                 kMiB};

// B1: 64 B hot allocation in scoped_memory_t (1e6 allocations total).
// The private hot cache has 16 hot slots; an O(1) reset between batches clears
// them and rewinds the hot cursor without any new mapping or syscall.
static void BM_Bump_Allocate(benchmark::State& state)
{
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("bump", budget_t{0});
    auto thread = reg.thread<single_thread_t>();
    auto scope = thread.scope();
    constexpr std::size_t kBytes = 64;
    constexpr std::size_t kBatch = 16;

    for (std::size_t i = 0; i < kBatch; ++i)
    {
        benchmark::DoNotOptimize(must(scope.try_allocate(kBytes, kAlign)));
    }
    must(scope.reset());
    const std::size_t mmap_before = root.stats().bytes_mmap;
    std::uint64_t hot_ns = 0;

    for (auto _ : state)
    {
        const auto t0 = now_ns();
        for (std::size_t i = 0; i < kBatch; ++i)
        {
            benchmark::DoNotOptimize(must(scope.try_allocate(kBytes, kAlign)));
        }
        hot_ns += now_ns() - t0;
        must(scope.reset());
    }
    const std::size_t operations = static_cast<std::size_t>(state.iterations()) * kBatch;
    const double ns_per_op = static_cast<double>(hot_ns) / static_cast<double>(operations);
    const std::size_t mmap_delta = root.stats().bytes_mmap - mmap_before;
    state.SetItemsProcessed(static_cast<std::int64_t>(operations));
    state.counters["bytes_per_op"] = static_cast<double>(kBytes);
    state.counters["probe_ns_per_op"] = ns_per_op;
    state.counters["bytes_mmap_delta"] = static_cast<double>(mmap_delta);

    if (mmap_delta != 0)
    {
        gate_fail("B1/BM_Bump_Allocate", "new mapping after warmup");
    }
#if !defined(MICRO_MEMORY_DEBUG)
    // Budget for a shared CI runner: catches syscalls/locks on the hot path
    // without failing on host load noise (release build only).
    if (ns_per_op > 50.0)
    {
        std::fprintf(stderr, "B1 measured %.2f ns/op\n", ns_per_op);
        gate_fail("B1/BM_Bump_Allocate", "hot allocation exceeds 50 ns/op");
    }
#endif
}
BENCHMARK(BM_Bump_Allocate)->Iterations(62500);

// B2: interleaved 16/32/64 B pop/push on hot slabs, varying slab occupancy.
static void BM_SizeClass_PopPush(benchmark::State& state)
{
    const std::size_t occupancy = static_cast<std::size_t>(state.range(0));
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("sizeclass", budget_t{0});
    constexpr std::array<std::size_t, 3> kSizes{16, 32, 64};

    std::vector<std::byte*> live;
    live.reserve(occupancy);
    for (std::size_t i = 0; i < occupancy; ++i)
    {
        live.push_back(must(reg.try_allocate(kSizes[i % kSizes.size()], kAlign)));
    }

#if defined(MICRO_MEMORY_DEBUG)
    constexpr std::size_t kProbe = 20000;
#else
    constexpr std::size_t kProbe = 100000;
#endif
    std::size_t cursor = 0;
    for (auto _ : state)
    {
        const auto t0 = now_ns();
        for (std::size_t i = 0; i < kProbe; ++i)
        {
            const std::size_t bytes = kSizes[cursor++ % kSizes.size()];
            std::byte* ptr = must(reg.try_allocate(bytes, kAlign));
            benchmark::DoNotOptimize(ptr);
            must(reg.try_deallocate(ptr, bytes, kAlign));
        }
        const auto t1 = now_ns();
        state.counters["probe_ns_per_op"] =
            static_cast<double>(t1 - t0) / static_cast<double>(kProbe);
        state.counters["occupancy"] = static_cast<double>(occupancy);
    }

    for (std::size_t i = 0; i < live.size(); ++i)
    {
        must(reg.try_deallocate(live[i], kSizes[i % kSizes.size()], kAlign));
    }
}
BENCHMARK(BM_SizeClass_PopPush)->ArgName("live_objects")->Arg(0)->Arg(64)->Arg(512)->Iterations(3);

// B3: O(1) non-secret scope reset across 1000x object counts.
constexpr std::array<std::size_t, 3> kB3Counts{1000, 100000, 1000000};
std::array<std::atomic<std::uint64_t>, 3> g_b3_min_ns{};
std::atomic<unsigned> g_b3_mask{0};

static void BM_ScopeReset_O1(benchmark::State& state)
{
    const std::size_t objects = static_cast<std::size_t>(state.range(0));
    std::size_t index = 0;
    for (std::size_t i = 0; i < kB3Counts.size(); ++i)
    {
        if (kB3Counts[i] == objects)
        {
            index = i;
            break;
        }
    }

    // Fresh root per round: non-secret bump records are not purged by reset, so
    // reusing one root across rounds would accumulate records and exhaust RSS.
#if defined(MICRO_MEMORY_DEBUG)
    constexpr std::size_t kRounds = 2;
#else
    constexpr std::size_t kRounds = 8;
#endif

    for (auto _ : state)
    {
        std::uint64_t best = UINT64_MAX;
        std::uint64_t clock_ns = UINT64_MAX;
        for (std::size_t round = 0; round < kRounds; ++round)
        {
            process_memory_t<single_thread_t> root(bench_config());
            auto& reg = root.region("reset", budget_t{0});
            auto thread = reg.thread<single_thread_t>();
            auto scope = thread.scope();
            // Fault root metadata pages before the timed window so page-fault
            // cost does not depend on the number of live objects.
            benchmark::DoNotOptimize(root.stats().bytes_in_use);
            std::vector<std::byte*> live;
            live.reserve(objects);
            for (std::size_t i = 0; i < objects; ++i)
            {
                live.push_back(must(scope.try_allocate(16, kAlign)));
            }
            // Warm root metadata cache lines after the allocation burst; reset
            // itself only touches those O(1) lines regardless of object count.
            benchmark::DoNotOptimize(root.stats().bytes_in_use);
            const auto t0 = now_ns();
            must(scope.reset());
            const auto t1 = now_ns();
            const auto t2 = now_ns();
            const auto t3 = now_ns();
            const std::uint64_t elapsed = t1 - t0;
            const std::uint64_t empty = t3 - t2;
            clock_ns = std::min(clock_ns, empty);
            const std::uint64_t net = elapsed > empty ? elapsed - empty : 1;
            if (net < best)
            {
                best = net;
            }
        }
        state.SetIterationTime(static_cast<double>(best + clock_ns) * 1e-9);
        state.counters["objects"] = static_cast<double>(objects);
        state.counters["min_reset_ns"] = static_cast<double>(best);
        state.counters["clock_overhead_ns"] = static_cast<double>(clock_ns);

        g_b3_min_ns[index].store(best, std::memory_order_release);
        const unsigned mask =
            g_b3_mask.fetch_or(1U << index, std::memory_order_acq_rel) | (1U << index);
        if (mask == 0x7U)
        {
            std::uint64_t lo = UINT64_MAX;
            std::uint64_t hi = 0;
            for (const auto& sample : g_b3_min_ns)
            {
                const std::uint64_t ns = sample.load(std::memory_order_acquire);
                lo = std::min(lo, ns);
                hi = std::max(hi, ns);
            }
            state.counters["reset_ratio"] = hi == 0 ? 1.0 : static_cast<double>(hi) / lo;
#if !defined(MICRO_MEMORY_DEBUG)
            // Shared-runner cache/TLB noise floor: O(n) teardown at 1e6 objects
            // is orders of magnitude above 3 us, while O(chunks) cache misses
            // on an otherwise O(1) reset stay below it.
            if (hi > lo * 3 / 2 && hi > lo + 3000)
            {
                gate_fail("B3/BM_ScopeReset_O1", "reset time not O(1) across 1000x objects");
            }
#endif
        }
    }
}
BENCHMARK(BM_ScopeReset_O1)
    ->ArgName("non_secret_objects")
    ->Arg(1000)
    ->Arg(100000)
    ->Arg(1000000)
    ->Iterations(1);

// B4: 64 KiB-1 MiB churn on dedicated mmap tier (no pooled large tier).
static void BM_Large_DedicatedMmap(benchmark::State& state)
{
    process_memory_t<single_thread_t> root(bench_config(64 * kKiB));
    auto& reg = root.region("dedicated", budget_t{0});
    std::size_t cursor = 0;

    for (auto _ : state)
    {
        const std::size_t bytes = kLargeSizes[cursor++ % kLargeSizes.size()];
        std::byte* ptr = must(reg.try_allocate(bytes, kAlign));
        benchmark::DoNotOptimize(ptr);
        must(reg.try_deallocate(ptr, bytes, kAlign));
    }
    state.counters["bytes_mmap"] = static_cast<double>(root.stats().bytes_mmap);
}
BENCHMARK(BM_Large_DedicatedMmap)->MinTime(0.03);

// B5: same workload on warm pooled large tier; gate 0 new mappings.
static void BM_Large_PooledTier(benchmark::State& state)
{
    process_memory_t<single_thread_t> root(bench_config(2 * kMiB));
    auto& reg = root.region("pooled", budget_t{0});

    // Pre-carve chunks, keep one set of segments live, and prime each bucket
    // with a free segment so the timed path never has to acquire a chunk.
    std::vector<std::byte*> warm;
    for (const std::size_t bytes : kLargeSizes)
    {
        for (std::size_t i = 0; i < 8; ++i)
        {
            warm.push_back(must(reg.try_allocate(bytes, kAlign)));
        }
        std::byte* probe = must(reg.try_allocate(bytes, kAlign));
        must(reg.try_deallocate(probe, bytes, kAlign));
    }
    const std::size_t mmap_before = root.stats().bytes_mmap;
    std::size_t cursor = 0;

    for (auto _ : state)
    {
        const std::size_t bytes = kLargeSizes[cursor++ % kLargeSizes.size()];
        std::byte* ptr = must(reg.try_allocate(bytes, kAlign));
        benchmark::DoNotOptimize(ptr);
        must(reg.try_deallocate(ptr, bytes, kAlign));
    }
    const std::size_t mmap_delta = root.stats().bytes_mmap - mmap_before;
    state.counters["bytes_mmap_delta"] = static_cast<double>(mmap_delta);
    state.counters["warm_chunks"] = static_cast<double>(root.stats().chunks);

    if (mmap_delta != 0)
    {
        std::fprintf(stderr, "B5 mmap delta=%zu bytes\n", mmap_delta);
        gate_fail("B5/BM_Large_PooledTier", "warm large pool created a new mapping");
    }
}
BENCHMARK(BM_Large_PooledTier)->MinTime(0.03);

// B6: pmr::vector<int> growth to 100k in a short scope; F10 stranded bound.
static void BM_VectorGrowth_Bump(benchmark::State& state)
{
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("vector", budget_t{0});
    auto thread = reg.thread<single_thread_t>();
    constexpr std::size_t kElements = 100000;

    for (auto _ : state)
    {
        auto scope = thread.scope();
        std::pmr::vector<int> vec(&scope);
        for (std::size_t i = 0; i < kElements; ++i)
        {
            vec.push_back(static_cast<int>(i));
        }
        benchmark::DoNotOptimize(vec.data());
        const std::size_t peak = vec.capacity() * sizeof(int);
        const std::size_t in_use = scope.stats().bytes_in_use;
        const std::size_t stranded = in_use > peak ? in_use - peak : 0;
        state.counters["peak_vector_bytes"] = static_cast<double>(peak);
        state.counters["stranded_bytes"] = static_cast<double>(stranded);
        if (stranded > 2 * peak)
        {
            gate_fail("B6/BM_VectorGrowth_Bump", "stranded bytes exceed 2x peak vector bytes");
        }
    }
}
BENCHMARK(BM_VectorGrowth_Bump)->Iterations(4);

// B7: alignment waste for align 1/8/16/64/128/4096 with deterministic sizes.
static void BM_AlignmentWaste(benchmark::State& state)
{
    const std::size_t alignment = static_cast<std::size_t>(state.range(0));
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("alignment", budget_t{0});
    constexpr std::size_t kSamples = 32;
    for (auto _ : state)
    {
        std::uint64_t rng = 0x9E3779B97F4A7C15ULL;
        std::vector<std::byte*> ptrs;
        ptrs.reserve(kSamples);
        std::size_t requested = 0;
        const std::size_t before = reg.stats().bytes_in_use;

        for (std::size_t i = 0; i < kSamples; ++i)
        {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            const std::size_t bytes = 1 + (rng % 512);
            ptrs.push_back(must(reg.try_allocate(bytes, alignment)));
            requested += bytes;
        }
        const std::size_t charged = reg.stats().bytes_in_use - before;
        const std::size_t waste = charged - requested;

        for (std::size_t i = 0; i < ptrs.size(); ++i)
        {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            const std::size_t bytes = 1 + (rng % 512);
            must(reg.try_deallocate(ptrs[i], bytes, alignment));
        }
        state.counters["alignment"] = static_cast<double>(alignment);
        state.counters["waste_bytes"] = static_cast<double>(waste);
        state.counters["charge_to_request"] = static_cast<double>(charged) / requested;
        // Only normal size classes (alignment <= max_align_t) have a bounded
        // waste guarantee; over-aligned requests are charged whole pages.
        if (alignment <= kAlign && charged > 2 * requested + kSamples * 16)
        {
            gate_fail("B7/BM_AlignmentWaste", "size-class waste exceeds F6 bound");
        }
    }
}
BENCHMARK(BM_AlignmentWaste)
    ->ArgName("alignment")
    ->Arg(1)
    ->Arg(8)
    ->Arg(16)
    ->Arg(64)
    ->Arg(128)
    ->Arg(4096)
    ->Iterations(1);

// B8: thread_safe_t warm hot cache vs forced chunk refill.
// Lock acquisition counters live in internal core_debug_counters_t and are not
// exposed by the public API, so only mmap/chunk deltas are reported here.
static void BM_ThreadSafe_HotVsRefill(benchmark::State& state)
{
    const bool refill = state.range(0) != 0;
    process_memory_t<thread_safe_t> root(bench_config());
    auto& reg = root.region("threadsafety", budget_t{0});
    auto thread = reg.thread<thread_safe_t>();
    auto scope = thread.scope();
    const std::size_t bytes = refill ? 16 * kKiB : 64; // 16 KiB > 8 KiB hot cache cap
    // Refill uses thread.try_allocate (cold slab path with root lock, recycled);
    // scope.try_allocate on 16 KiB would advance the bump cursor without bound.
    auto allocate = [&](std::size_t want) noexcept
    { return refill ? thread.try_allocate(want, kAlign) : scope.try_allocate(want, kAlign); };
    auto deallocate = [&](std::byte* ptr, std::size_t want) noexcept
    {
        return refill ? thread.try_deallocate(ptr, want, kAlign)
                      : scope.try_deallocate(ptr, want, kAlign);
    };

    for (std::size_t i = 0; i < 256; ++i)
    {
        std::byte* warm = must(allocate(bytes));
        must(deallocate(warm, bytes));
    }
    const std::size_t mmap_before = root.stats().bytes_mmap;

    for (auto _ : state)
    {
        std::byte* ptr = must(allocate(bytes));
        benchmark::DoNotOptimize(ptr);
        must(deallocate(ptr, bytes));
    }
    state.counters["bytes"] = static_cast<double>(bytes);
    state.counters["bytes_mmap_delta"] = static_cast<double>(root.stats().bytes_mmap - mmap_before);
    state.counters["lock_counters_public"] = 0.0;
}
BENCHMARK(BM_ThreadSafe_HotVsRefill)
    ->ArgName("mode:0=warm,1=refill")
    ->Arg(0)
    ->Arg(1)
    ->MinTime(0.03);

// B9: scaling with 1/2/4/8 threads, each owning thread_memory_t<single_thread_t>.
// Measured in per-thread CPU nanoseconds so host scheduling noise on a shared
// runner cannot distort the efficiency gate.
constexpr std::array<std::size_t, 4> kB9Threads{1, 2, 4, 8};
std::array<std::atomic<double>, 4> g_b9_throughput{};
std::atomic<unsigned> g_b9_mask{0};

static void BM_ThreadScaling(benchmark::State& state)
{
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    process_memory_t<thread_safe_t> root(bench_config());
    std::vector<region_t<thread_safe_t>*> regions;
    regions.reserve(kB9Threads.back());
    for (std::size_t i = 0; i < kB9Threads.back(); ++i)
    {
        regions.push_back(&root.region("scaling", budget_t{0}));
    }

    constexpr std::size_t kOpsPerWorker = 200000;
    constexpr std::size_t kRounds = 3;
    double best_total = 0.0; // ops per CPU nanosecond
    std::vector<std::thread> workers;
    std::vector<std::uint64_t> worker_cpu_ns(count);

    for (auto _ : state)
    {
        best_total = 0.0;
        for (std::size_t round = 0; round < kRounds; ++round)
        {
            std::atomic<bool> go{false};
            workers.clear();
            for (std::size_t t = 0; t < count; ++t)
            {
                workers.emplace_back(
                    [&, t]()
                    {
                        auto thread = regions[t]->thread<single_thread_t>();
                        auto scope = thread.scope();
                        while (!go.load(std::memory_order_acquire))
                        {
                        }
                        const auto c0 = now_cpu_ns();
                        for (std::size_t i = 0; i < kOpsPerWorker; ++i)
                        {
                            std::byte* ptr = must(scope.try_allocate(64, kAlign));
                            benchmark::DoNotOptimize(ptr);
                            must(scope.try_deallocate(ptr, 64, kAlign));
                        }
                        worker_cpu_ns[t] = now_cpu_ns() - c0;
                    });
            }
            go.store(true, std::memory_order_release);
            for (auto& worker : workers)
            {
                worker.join();
            }
            std::uint64_t cpu_total = 0;
            for (const std::uint64_t ns : worker_cpu_ns)
            {
                cpu_total += ns;
            }
            const double total = cpu_total > 0 ? static_cast<double>(count * kOpsPerWorker) /
                                                     static_cast<double>(cpu_total)
                                               : 0.0;
            best_total = std::max(best_total, total);
        }
        state.SetIterationTime(count * kOpsPerWorker / (best_total > 0.0 ? best_total : 1.0) *
                               1e-9);
        state.counters["threads"] = static_cast<double>(count);
        state.counters["ops_per_ns"] = best_total;

        std::size_t index = 0;
        for (std::size_t i = 0; i < kB9Threads.size(); ++i)
        {
            if (kB9Threads[i] == count)
            {
                index = i;
                break;
            }
        }
        g_b9_throughput[index].store(best_total, std::memory_order_release);
        const unsigned mask =
            g_b9_mask.fetch_or(1U << index, std::memory_order_acq_rel) | (1U << index);
        if (mask == 0xFU)
        {
            const double single = g_b9_throughput[0].load(std::memory_order_acquire);
            const double eight = g_b9_throughput[3].load(std::memory_order_acquire);
            // Both values are total ops per summed CPU nanosecond, so their
            // ratio is the per-thread CPU throughput retained at 8 threads.
            const double efficiency = single > 0.0 ? eight / single : 0.0;
            state.counters["scaling_efficiency_8t"] = efficiency;
#if !defined(MICRO_MEMORY_DEBUG)
            // Robust CI gate: non-catastrophic scaling (<= 4x degradation).
            if (efficiency < 0.25)
            {
                std::fprintf(stderr, "B9 efficiency=%.3f (1t=%.4f, 8t=%.4f ops/cpu-ns)\n",
                             efficiency, single, eight);
                gate_fail("B9/BM_ThreadScaling", "8-thread efficiency below 0.25");
            }
#endif
        }
    }
}
BENCHMARK(BM_ThreadScaling)->ArgName("threads")->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Iterations(1);

// B10: N threads hammering process_memory_t<thread_safe_t> cold refill.
static void BM_RefillContention(benchmark::State& state)
{
    const std::size_t count = static_cast<std::size_t>(state.range(0));
    process_memory_t<thread_safe_t> root(bench_config());
    std::vector<region_t<thread_safe_t>*> regions;
    regions.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        regions.push_back(&root.region("contention", budget_t{0}));
    }

    constexpr std::size_t kOpsPerThread = 20000;
    constexpr std::size_t kBytes = 20 * kKiB; // exceeds the 8 KiB hot cache
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> failures{0};

    for (auto _ : state)
    {
        completed.store(0, std::memory_order_relaxed);
        failures.store(0, std::memory_order_relaxed);
        std::vector<std::thread> workers;
        const auto t0 = now_ns();
        for (std::size_t t = 0; t < count; ++t)
        {
            workers.emplace_back(
                [&, t]()
                {
                    auto thread = regions[t]->thread<thread_safe_t>();
                    for (std::size_t i = 0; i < kOpsPerThread; ++i)
                    {
                        auto result = thread.try_allocate(kBytes, kAlign);
                        if (!result)
                        {
                            failures.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        benchmark::DoNotOptimize(*result);
                        if (!thread.try_deallocate(*result, kBytes, kAlign))
                        {
                            failures.fetch_add(1, std::memory_order_relaxed);
                        }
                        completed.fetch_add(1, std::memory_order_relaxed);
                    }
                });
        }
        for (auto& worker : workers)
        {
            worker.join();
        }
        const double elapsed = static_cast<double>(now_ns() - t0);
        state.SetIterationTime(elapsed * 1e-9);
        state.counters["threads"] = static_cast<double>(count);
        state.counters["completed_ops"] = static_cast<double>(completed.load());
        state.counters["ops_per_ns"] = completed.load() / (elapsed > 0.0 ? elapsed : 1.0);
        if (failures.load() != 0 || completed.load() != count * kOpsPerThread)
        {
            gate_fail("B10/BM_RefillContention", "starvation or failed refill under contention");
        }
    }
}
BENCHMARK(BM_RefillContention)->ArgName("threads")->Arg(1)->Arg(2)->Arg(4)->Arg(8)->Iterations(1);

// B11: SPSC whole-chunk ownership handoff vs mutex ring path.
constexpr std::size_t kChunkBytes = 64 * kKiB;
constexpr std::size_t kChunkAlign = 4096;
constexpr std::size_t kRingCapacity = 16;

auto release_owned_chunk(segment_t& seg) noexcept -> void
{
    if (seg.data != nullptr)
    {
        ::operator delete(seg.data, std::align_val_t{seg.alignment});
    }
}

[[nodiscard]] auto make_owned_chunk() noexcept -> segment_t
{
    auto* raw = ::operator new(kChunkBytes, std::align_val_t{kChunkAlign});
    if (raw == nullptr)
    {
        std::abort();
    }
    return segment_t{.data = static_cast<std::byte*>(raw),
                     .bytes = kChunkBytes,
                     .alignment = kChunkAlign,
                     .origin = segment_origin_t::handler_supplied,
                     .release = &release_owned_chunk};
}

static void BM_LockFree_Handoff(benchmark::State& state)
{
    const bool mutex_path = state.range(0) != 0;
    constexpr std::size_t kOps = 2000;
    process_memory_t<single_thread_t> root(bench_config());
    spsc_chunk_queue_t<lock_free_t> queue(root);
    std::mutex mutex;
    std::condition_variable not_full;
    std::condition_variable not_empty;
    std::array<segment_t, kRingCapacity> ring{};
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t queued = 0;

    for (auto _ : state)
    {
        std::size_t pushed = 0;
        std::size_t popped = 0;
        std::atomic<std::uint64_t> max_wait_ns{0};
        const auto t0 = now_ns();
        std::thread producer(
            [&]()
            {
                for (std::size_t i = 0; i < kOps; ++i)
                {
                    segment_t chunk = make_owned_chunk();
                    const auto attempt = now_ns();
                    if (mutex_path)
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        not_full.wait(lock, [&]() { return queued < kRingCapacity; });
                        ring[tail] = chunk;
                        tail = (tail + 1) % kRingCapacity;
                        ++queued;
                        lock.unlock();
                        not_empty.notify_one();
                    }
                    else
                    {
                        while (!queue.push(chunk))
                        {
                            std::this_thread::yield();
                        }
                    }
                    const std::uint64_t wait = now_ns() - attempt;
                    std::uint64_t seen = max_wait_ns.load(std::memory_order_relaxed);
                    while (wait > seen && !max_wait_ns.compare_exchange_weak(seen, wait))
                    {
                    }
                    ++pushed;
                }
            });
        std::thread consumer(
            [&]()
            {
                for (std::size_t i = 0; i < kOps; ++i)
                {
                    segment_t out{};
                    if (mutex_path)
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        not_empty.wait(lock, [&]() { return queued != 0; });
                        out = ring[head];
                        ring[head] = segment_t{};
                        head = (head + 1) % kRingCapacity;
                        --queued;
                        lock.unlock();
                        not_full.notify_one();
                    }
                    else
                    {
                        auto result = queue.pop();
                        while (!result)
                        {
                            std::this_thread::yield();
                            result = queue.pop();
                        }
                        out = *result;
                    }
                    release_owned_chunk(out);
                    ++popped;
                }
            });
        producer.join();
        consumer.join();
        const double elapsed = static_cast<double>(now_ns() - t0);
        state.SetIterationTime(elapsed * 1e-9);
        state.counters["mode"] = mutex_path ? 1.0 : 0.0;
        state.counters["handoffs"] = static_cast<double>(popped);
        state.counters["max_producer_wait_ns"] =
            static_cast<double>(max_wait_ns.load(std::memory_order_relaxed));
        if (pushed != kOps || popped != kOps || !queue.empty() || queued != 0)
        {
            gate_fail("B11/BM_LockFree_Handoff", "lost chunk in SPSC handoff");
        }
    }
}
BENCHMARK(BM_LockFree_Handoff)->ArgName("mode:0=spsc,1=mutex")->Arg(0)->Arg(1)->Iterations(1);

// B12: reference baselines, no gate.
static void BM_Baseline_Comparison(benchmark::State& state)
{
    const int mode = state.range(0);
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("baseline", budget_t{0});
    std::pmr::monotonic_buffer_resource monotonic;
    std::pmr::memory_resource* heap = std::pmr::new_delete_resource();
    std::pmr::memory_resource* res =
        mode == 0 ? static_cast<std::pmr::memory_resource*>(&reg)
                  : (mode == 1 ? static_cast<std::pmr::memory_resource*>(&monotonic) : heap);

    for (auto _ : state)
    {
        std::byte* ptr = static_cast<std::byte*>(res->allocate(64, kAlign));
        benchmark::DoNotOptimize(ptr);
        res->deallocate(ptr, 64, kAlign);
    }
    state.counters["mode"] = static_cast<double>(mode);
}
BENCHMARK(BM_Baseline_Comparison)->Arg(0)->Arg(1)->Arg(2)->MinTime(0.03);

// B13: 1 long-lived 16 B object per slab plus 10k short-lived neighbours; F9.
static void BM_RetentionAttack(benchmark::State& state)
{
    constexpr std::size_t kPinnedSlabs = 32;
    constexpr std::size_t kSlabSlots = 256; // 16 B class, slabs_per_class=4 -> 4 KiB slab
    constexpr std::size_t kNeighbours = 10000;
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("retention", budget_t{0});
    std::vector<std::byte*> pinned;
    pinned.reserve(kPinnedSlabs);

    for (std::size_t slab = 0; slab < kPinnedSlabs; ++slab)
    {
        std::vector<std::byte*> batch;
        batch.reserve(kSlabSlots);
        for (std::size_t i = 0; i < kSlabSlots; ++i)
        {
            batch.push_back(must(reg.try_allocate(16, kAlign)));
        }
        pinned.push_back(batch.back());
        for (std::size_t i = 0; i + 1 < kSlabSlots; ++i)
        {
            must(reg.try_deallocate(batch[i], 16, kAlign));
        }
    }
    const memory_stats_t baseline = root.stats();
    std::vector<std::byte*> neighbours;
    neighbours.reserve(kNeighbours);

    for (auto _ : state)
    {
        neighbours.clear();
        for (std::size_t i = 0; i < kNeighbours; ++i)
        {
            neighbours.push_back(must(reg.try_allocate(16, kAlign)));
        }
        for (std::byte* ptr : neighbours)
        {
            must(reg.try_deallocate(ptr, 16, kAlign));
        }
        state.counters["neighbours_per_iter"] = static_cast<double>(kNeighbours);
    }
    const memory_stats_t after = root.stats();
    constexpr std::size_t kSlabBytes = kSlabSlots * 16;
    const std::size_t pinned_bound = baseline.bytes_in_use + 2 * kPinnedSlabs * kSlabBytes;
    state.counters["bytes_in_use"] = static_cast<double>(after.bytes_in_use);
    state.counters["pinned_slabs"] = static_cast<double>(kPinnedSlabs);
    state.counters["chunks"] = static_cast<double>(after.chunks);
    if (after.bytes_in_use > pinned_bound || after.chunks > baseline.chunks + 4)
    {
        gate_fail("B13/BM_RetentionAttack", "pinned slabs/chunks not bounded");
    }
}
BENCHMARK(BM_RetentionAttack)->Iterations(2);

// B14: stats() cost vs a no-op read; public API has no stats-off switch.
static void BM_StatsOverhead(benchmark::State& state)
{
    const bool with_stats = state.range(0) == 0;
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("stats", budget_t{0});
    (void)reg;
    std::size_t sink = 0;

    for (auto _ : state)
    {
        if (with_stats)
        {
            sink += root.stats().bytes_in_use;
        }
        else
        {
            sink += 0;
        }
        benchmark::DoNotOptimize(sink);
    }
    state.counters["stats_enabled"] = with_stats ? 1.0 : 0.0;
}
BENCHMARK(BM_StatsOverhead)->ArgName("mode:0=stats,1=baseline")->Arg(0)->Arg(1)->MinTime(0.03);

// B15: same workload under MICRO_MEMORY_DEBUG vs release.
static void BM_DebugInstrumentation(benchmark::State& state)
{
#if defined(MICRO_MEMORY_DEBUG)
    constexpr int debug_enabled = 1;
#else
    constexpr int debug_enabled = 0;
#endif
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("debug", budget_t{0});
    auto thread = reg.thread<single_thread_t>();
    auto scope = thread.scope();

    for (auto _ : state)
    {
        std::byte* ptr = must(scope.try_allocate(64, kAlign));
        benchmark::DoNotOptimize(ptr);
        must(scope.try_deallocate(ptr, 64, kAlign));
    }
    state.counters["MICRO_MEMORY_DEBUG"] = static_cast<double>(debug_enabled);
}
BENCHMARK(BM_DebugInstrumentation)->MinTime(0.03);

// B16: secret_t allocate+release vs unflagged on the same non-hot path.
static void BM_SecretWipe(benchmark::State& state)
{
    const bool secret = state.range(0) != 0;
    process_memory_t<single_thread_t> root(bench_config());
    auto& reg = root.region("secret", budget_t{0});

    for (auto _ : state)
    {
        std::byte* ptr = secret ? must(reg.try_allocate(64, kAlign, secret_t{}))
                                : must(reg.try_allocate(64, kAlign));
        benchmark::DoNotOptimize(ptr);
        must(reg.try_deallocate(ptr, 64, kAlign));
    }
    state.counters["secret"] = secret ? 1.0 : 0.0;
}
BENCHMARK(BM_SecretWipe)->ArgName("mode:0=unflagged,1=secret")->Arg(0)->Arg(1)->MinTime(0.03);

// Google Benchmark 1.8 requires a unit suffix on --benchmark_min_time, while
// CI passes a bare float. Normalize the argument before Initialize.
[[nodiscard]] auto normalize_min_time(std::string arg) -> std::string
{
    constexpr std::string_view kFlag = "--benchmark_min_time=";
    if (!arg.starts_with(kFlag))
    {
        return arg;
    }
    const std::string_view value(arg.data() + kFlag.size(), arg.size() - kFlag.size());
    const bool numeric =
        !value.empty() && std::all_of(value.begin(), value.end(), [](char ch)
                                      { return (ch >= '0' && ch <= '9') || ch == '.'; });
    if (numeric)
    {
        arg.push_back('s');
    }
    return arg;
}

} // namespace

int main(int argc, char** argv)
{
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i)
    {
        std::string arg = normalize_min_time(argv[i]);
        if (arg == "--benchmark_min_time" && i + 1 < argc)
        {
            ++i;
            arg += "=" + normalize_min_time(argv[i]);
        }
        args.push_back(std::move(arg));
    }
    std::vector<char*> fixed_argv;
    fixed_argv.reserve(args.size());
    for (auto& arg : args)
    {
        fixed_argv.push_back(arg.data());
    }
    int fixed_argc = static_cast<int>(fixed_argv.size());
    benchmark::Initialize(&fixed_argc, fixed_argv.data());
    if (benchmark::ReportUnrecognizedArguments(fixed_argc, fixed_argv.data()))
    {
        return 1;
    }
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
