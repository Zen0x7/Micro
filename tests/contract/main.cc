// SPDX-License-Identifier: AGPL-3.0-only
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <micro/micro.hpp>

int main()
{
    const auto version = micro::get_version();
    if (version.major != MICRO_MAJOR)
    {
        return 1;
    }

    using namespace micro::memory;
    memory_config_t cfg;
    cfg.chunk_bytes = 64 << 10;
    cfg.small_threshold = 1 << 12;
    cfg.medium_threshold = 16 << 10;
    cfg.large_pool_max = 64 << 10;
    cfg.slabs_per_class = 2;
    cfg.thread_cache_cap = 4;
    cfg.max_rss_bytes = 4 << 20;
    process_memory_t<single_thread_t> root(cfg);
    auto& test = root.region("test", budget_t{1 << 20});

    {
        auto thread = test.thread<single_thread_t>();
        auto scope = thread.scope(budget_t{64 << 10});

        constexpr std::size_t bytes = 64;
        constexpr std::size_t alignment = alignof(std::max_align_t);
        const auto r = scope.try_allocate(bytes, alignment);
        if (!r)
        {
            return 2;
        }
        if (reinterpret_cast<std::uintptr_t>(*r) % alignment != 0U)
        {
            return 3;
        }
        static_cast<volatile std::byte*>(*r)[0] = std::byte{0x5A};
        if (!scope.try_deallocate(*r, bytes, alignment))
        {
            return 4;
        }
        const auto s = root.stats();
        if (s.bytes_in_use != 0 || s.total_resident > cfg.max_rss_bytes)
        {
            return 5;
        }
        (void)scope.reset();
    }

    root.close();
    root.shutdown();
    std::puts("contract-check: ok");
    return 0;
}
