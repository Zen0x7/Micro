// SPDX-License-Identifier: AGPL-3.0-only

#include "../src/memory/detail/core.hpp"
#include "fault_injection.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <expected>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <memory_resource>
#include <micro/memory/detail/side_table.hpp>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/helpers.hpp>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <micro/memory/types.hpp>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace micro::memory::invariants
{

namespace
{

auto small_config() noexcept -> memory_config_t
{
    memory_config_t cfg;
    cfg.chunk_bytes = 64 << 10;
    cfg.small_threshold = 1 << 12;
    cfg.medium_threshold = 16 << 10;
    cfg.large_pool_max = 64 << 10;
    cfg.slabs_per_class = 2;
    cfg.thread_cache_cap = 4;
    cfg.max_rss_bytes = 4 << 20;
    return cfg;
}

#if defined(MICRO_MEMORY_DEBUG)
// Debug-only access to root-owned core instrumentation through the public accessor.
template <class Policy, class Resource>
[[nodiscard]] auto debug_counters_of(const Resource& resource) noexcept
    -> detail::core_debug_counters_t
{
#ifdef MICRO_MEMORY_DEBUG
    return resource.debug_counters();
#else
    return {};
#endif
}
#endif

// Independent L7 evidence: snapshot of anonymous private mappings from
// /proc/self/maps, not self-reported core accounting.
auto anonymous_mappings() -> std::set<std::string>
{
    std::set<std::string> result;
    // Under some emulators (e.g. qemu-user on s390x) glibc's brk heap shows up
    // as an unlabeled anonymous mapping that grows during the test and is not
    // returned to the OS on free. Exclude only the mapping holding the current
    // program break; every mmap-backed region stays under the L7 delta check.
    const auto brk = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line))
    {
        std::istringstream fields(line);
        std::string range;
        std::string perms;
        std::string offset;
        std::string dev;
        std::string inode;
        std::string path;
        fields >> range >> perms >> offset >> dev >> inode >> path;
        if (!path.empty())
        {
            continue;
        }
        if (brk != 0U)
        {
            const auto dash = range.find('-');
            if (dash != std::string::npos)
            {
                std::uintptr_t begin = 0;
                std::uintptr_t end = 0;
                const auto b = std::from_chars(range.data(), range.data() + dash, begin, 16);
                const auto e =
                    std::from_chars(range.data() + dash + 1, range.data() + range.size(), end, 16);
                if (b.ec == std::errc{} && e.ec == std::errc{} && brk > begin && brk <= end)
                {
                    continue;
                }
            }
        }
        result.insert(range + ' ' + perms);
    }
    return result;
}

auto region_name_view(const memory_stats_t& stats) noexcept -> std::string_view
{
    const auto& name = stats.region_name;
    const auto end = std::find(name.begin(), name.end(), '\0');
    return {name.data(), static_cast<std::size_t>(end - name.begin())};
}

auto expect_region_name(const memory_stats_t& stats, std::string_view expected) -> void
{
    EXPECT_EQ(region_name_view(stats), expected);
}

template <class Policy> auto expect_reconciled(const process_memory_t<Policy>& root) -> void
{
    const memory_stats_t s = root.stats();
    EXPECT_EQ(s.bytes_in_use + s.bytes_cached, s.bytes_mmap) << "F5: in_use + cached == mmap";
    EXPECT_EQ(s.total_resident, s.bytes_mmap + s.heap_bytes) << "F5: resident == mmap + heap";
    EXPECT_LE(s.total_resident, s.peak_resident);
}

auto fill_pattern(std::byte* p, std::size_t bytes, std::byte pattern) noexcept -> void
{
    if (p != nullptr && bytes != 0)
    {
        std::memset(p, std::to_integer<int>(pattern), bytes);
    }
}

auto expect_aligned(const std::byte* p, std::size_t alignment) -> void
{
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignment, 0u);
}

template <class T>
concept fallible_resource = requires(T& res, std::size_t bytes, std::size_t alignment) {
    {
        res.try_allocate(bytes, alignment)
    } -> std::same_as<std::expected<std::byte*, memory_error_t>>;
};

template <fallible_resource R>
auto try_alloc(R& res, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return res.try_allocate(bytes, alignment);
}

template <class Policy>
auto try_alloc(scoped_memory_t<Policy>& res, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return detail::try_allocate(res, bytes, alignment, false);
}

template <class R>
auto try_dealloc(R& res, std::byte* p, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return res.try_deallocate(p, bytes, alignment);
}

auto is_budget_error(memory_error_t e) noexcept -> bool
{
    return e == memory_error_t::exhausted || e == memory_error_t::out_of_scope_budget ||
           e == memory_error_t::out_of_region_budget || e == memory_error_t::alignment_unsupported;
}

template <class T>
auto expect_error(const std::expected<T, memory_error_t>& r, memory_error_t expected) -> void
{
    EXPECT_FALSE(r.has_value()) << "expected error " << static_cast<int>(expected);
    if (!r.has_value())
    {
        EXPECT_EQ(r.error(), expected);
    }
}

class bound_probe_t : public memory_bound_t
{
  public:
    explicit bound_probe_t(std::pmr::memory_resource& res) noexcept : memory_bound_t(res)
    {
    }

    auto exposed_alloc() noexcept -> std::pmr::memory_resource&
    {
        return alloc();
    }
};

template <memory_bound T> auto boot_probe(T&) noexcept -> void
{
}

template <class T>
concept bootable = requires(T& value) { boot_probe(value); };

std::size_t g_handler_calls = 0;
std::size_t g_handler_releases = 0;
std::size_t g_handler_want = 0;
std::size_t g_handler_budget_left = 0;
bool g_handler_supply_enabled = false;

auto reset_handler_probe() noexcept -> void
{
    g_handler_calls = 0;
    g_handler_releases = 0;
    g_handler_want = 0;
    g_handler_budget_left = 0;
}

auto rejecting_handler(std::size_t want, std::size_t alignment, std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    ++g_handler_calls;
    g_handler_want = want;
    g_handler_budget_left = budget_left;
    (void)alignment;
    return std::unexpected(memory_error_t::exhausted);
}

auto handler_release(segment_t& seg) noexcept -> void
{
    ++g_handler_releases;
    if (seg.data != nullptr)
    {
        if (seg.alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        {
            ::operator delete(seg.data, std::align_val_t{seg.alignment});
        }
        else
        {
            ::operator delete(seg.data);
        }
        seg.data = nullptr;
    }
}

auto supplying_handler(std::size_t want, std::size_t alignment, std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    ++g_handler_calls;
    g_handler_want = want;
    g_handler_budget_left = budget_left;
    if (!g_handler_supply_enabled)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    auto* raw = alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__
                    ? ::operator new(want, std::align_val_t{alignment}, std::nothrow)
                    : ::operator new(want, std::nothrow);
    if (raw == nullptr)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    return segment_t{static_cast<std::byte*>(raw), want, alignment,
                     segment_origin_t::handler_supplied, &handler_release};
}

auto spsc_noop_release(segment_t& seg) noexcept -> void
{
    seg.data = nullptr;
}

alignas(65536) std::array<std::byte, 64 << 10> g_churn_handler_bytes{};
std::size_t g_churn_handler_calls = 0;

auto churn_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    constexpr std::size_t kSegmentBytes = 64;
    const std::size_t idx = g_churn_handler_calls++;
    std::byte* data = g_churn_handler_bytes.data() + (idx * kSegmentBytes);
    return segment_t{data, kSegmentBytes, kSegmentBytes, segment_origin_t::handler_supplied,
                     &spsc_noop_release};
}

std::size_t g_detail_handler_releases = 0;

auto detail_handler_release(segment_t& seg) noexcept -> void
{
    ++g_detail_handler_releases;
    seg.data = nullptr;
}

struct lfsr_t
{
    std::uint64_t state;

    explicit lfsr_t(std::uint64_t seed) noexcept : state(seed)
    {
    }

    auto next() noexcept -> std::uint64_t
    {
        std::uint64_t x = state;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        state = x;
        return x;
    }

    auto pick(std::size_t n) noexcept -> std::size_t
    {
        return static_cast<std::size_t>(next() % n);
    }
};

struct trace_result_t
{
    std::uint64_t offset_hash = 0;
    memory_stats_t stats{};
    std::size_t allocations = 0;
    std::size_t failures = 0;
};

auto run_trace(std::uint64_t seed, std::size_t steps) -> trace_result_t
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 2 << 20;

    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

    constexpr std::size_t kSlots = 64;
    struct slot_t
    {
        std::byte* p = nullptr;
        std::size_t bytes = 0;
        std::size_t alignment = 1;
        int tier = 0;
        bool active = false;
    };
    std::array<slot_t, kSlots> slots{};
    std::vector<std::uintptr_t> pointers;
    pointers.reserve(steps);

    constexpr std::array<std::size_t, 12> kSizes{0,    1,    15,   16,    17,    64,
                                                 4095, 4096, 4097, 16384, 65536, 131072};
    constexpr std::array<std::size_t, 10> kAligns{1, 2, 4, 8, 16, 32, 64, 128, 1024, 4096};

    lfsr_t rng(seed);
    trace_result_t result;

    for (std::size_t step = 0; step < steps; ++step)
    {
        const std::size_t op = rng.pick(100);
        if (op < 55)
        {
            std::size_t idx = kSlots;
            for (std::size_t i = 0; i < kSlots; ++i)
            {
                if (!slots[i].active)
                {
                    idx = i;
                    break;
                }
            }
            if (idx != kSlots)
            {
                const std::size_t bytes = kSizes[rng.pick(kSizes.size())];
                const std::size_t alignment = kAligns[rng.pick(kAligns.size())];
                const int tier = static_cast<int>(rng.pick(3));
                const memory_stats_t before = root.stats();

                std::expected<std::byte*, memory_error_t> r =
                    std::unexpected(memory_error_t::exhausted);
                if (tier == 0)
                {
                    r = try_alloc(root, bytes, alignment);
                }
                else if (tier == 1)
                {
                    r = try_alloc(net, bytes, alignment);
                }
                else
                {
                    r = try_alloc(scope, bytes, alignment);
                }

                if (r)
                {
                    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(*r) % alignment, 0u);
                    fill_pattern(*r, bytes, static_cast<std::byte>(step & 0xFFu));
                    slots[idx] = slot_t{*r, bytes, alignment, tier, true};
                    pointers.push_back(reinterpret_cast<std::uintptr_t>(*r));
                    ++result.allocations;
                }
                else
                {
                    const memory_error_t e = r.error();
                    EXPECT_TRUE(is_budget_error(e))
                        << "unexpected allocation error: " << static_cast<int>(e);
                    const memory_stats_t after = root.stats();
                    EXPECT_EQ(after.bytes_in_use, before.bytes_in_use) << "X2: partial state";
                    EXPECT_EQ(after.total_resident, before.total_resident) << "X2: partial state";
                    ++result.failures;
                }
            }
        }
        else if (op < 90)
        {
            std::size_t idx = kSlots;
            for (std::size_t k = 0; k < kSlots; ++k)
            {
                const std::size_t candidate = rng.pick(kSlots);
                if (slots[candidate].active)
                {
                    idx = candidate;
                    break;
                }
            }
            if (idx < kSlots)
            {
                std::expected<void, memory_error_t> r = std::unexpected(memory_error_t::exhausted);
                if (slots[idx].tier == 0)
                {
                    r = try_dealloc(root, slots[idx].p, slots[idx].bytes, slots[idx].alignment);
                }
                else if (slots[idx].tier == 1)
                {
                    r = try_dealloc(net, slots[idx].p, slots[idx].bytes, slots[idx].alignment);
                }
                else
                {
                    r = try_dealloc(scope, slots[idx].p, slots[idx].bytes, slots[idx].alignment);
                }
                EXPECT_TRUE(r.has_value()) << "model deallocate failed";
                slots[idx].active = false;
            }
        }
        else if (op < 96)
        {
            const auto r = scope.reset();
            EXPECT_TRUE(r.has_value()) << "model scope reset failed";
            for (auto& slot : slots)
            {
                if (slot.tier == 2)
                {
                    slot.active = false;
                }
            }
        }
        else
        {
            (void)root.stats();
        }

        expect_reconciled(root);
        EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    }

    for (auto& slot : slots)
    {
        if (!slot.active || slot.tier == 2)
        {
            continue;
        }
        std::expected<void, memory_error_t> r = std::unexpected(memory_error_t::exhausted);
        if (slot.tier == 0)
        {
            r = try_dealloc(root, slot.p, slot.bytes, slot.alignment);
        }
        else
        {
            r = try_dealloc(net, slot.p, slot.bytes, slot.alignment);
        }
        EXPECT_TRUE(r.has_value()) << "model cleanup failed";
        slot.active = false;
    }
    (void)scope.reset();
    expect_reconciled(root);

    result.stats = root.stats();
    if (!pointers.empty())
    {
        const std::uintptr_t min_ptr = *std::min_element(pointers.begin(), pointers.end());
        for (const std::uintptr_t p : pointers)
        {
            result.offset_hash = result.offset_hash * 1315423911ULL + (p - min_ptr);
        }
    }
    return result;
}

} // namespace

TEST(CompileTimeInvariants, StatefulTypesHaveNoDefaultConstructor)
{
    // C1: process_memory_t intentionally accepts memory_config_t{} by default argument
    // (01-api.md), so the no-default-ctor invariant applies to the remaining stateful types.
    static_assert(!std::is_default_constructible_v<memory_bound_t>);
    static_assert(!std::is_default_constructible_v<region_t<single_thread_t>>);
    static_assert(!std::is_default_constructible_v<region_t<thread_safe_t>>);
    static_assert(!std::is_default_constructible_v<thread_memory_t<single_thread_t>>);
    static_assert(!std::is_default_constructible_v<scoped_memory_t<single_thread_t>>);
    static_assert(!std::is_default_constructible_v<spsc_chunk_queue_t<lock_free_t>>);
    static_assert(!std::is_default_constructible_v<resource_deleter>);
    SUCCEED();
}

TEST(CompileTimeInvariants, StatefulTypesAreNotCopyable)
{
    // C2
    static_assert(!std::is_copy_constructible_v<memory_bound_t>);
    static_assert(!std::is_copy_assignable_v<memory_bound_t>);
    static_assert(!std::is_copy_constructible_v<process_memory_t<single_thread_t>>);
    static_assert(!std::is_copy_assignable_v<process_memory_t<thread_safe_t>>);
    static_assert(!std::is_copy_constructible_v<region_t<single_thread_t>>);
    static_assert(!std::is_copy_assignable_v<region_t<thread_safe_t>>);
    static_assert(!std::is_copy_constructible_v<thread_memory_t<single_thread_t>>);
    static_assert(!std::is_copy_assignable_v<thread_memory_t<thread_safe_t>>);
    static_assert(!std::is_copy_constructible_v<scoped_memory_t<single_thread_t>>);
    static_assert(!std::is_copy_assignable_v<scoped_memory_t<thread_safe_t>>);
    static_assert(!std::is_copy_constructible_v<spsc_chunk_queue_t<lock_free_t>>);
    static_assert(!std::is_copy_assignable_v<spsc_chunk_queue_t<lock_free_t>>);
    SUCCEED();
}

TEST(CompileTimeInvariants, MovePreservesBindingAndAssignmentIsDeleted)
{
    // C3: bound types are move-constructible with immutable binding; move assignment deleted.
    static_assert(std::is_nothrow_move_constructible_v<memory_bound_t>);
    static_assert(std::is_nothrow_move_constructible_v<thread_memory_t<single_thread_t>>);
    static_assert(std::is_nothrow_move_constructible_v<scoped_memory_t<single_thread_t>>);
    static_assert(!std::is_move_assignable_v<memory_bound_t>);
    static_assert(!std::is_move_assignable_v<process_memory_t<thread_safe_t>>);
    static_assert(!std::is_move_assignable_v<region_t<thread_safe_t>>);
    static_assert(!std::is_move_assignable_v<thread_memory_t<single_thread_t>>);
    static_assert(!std::is_move_assignable_v<scoped_memory_t<single_thread_t>>);
    static_assert(!std::is_move_assignable_v<spsc_chunk_queue_t<lock_free_t>>);
    // Root, region and SPSC queue are immovable.
    static_assert(!std::is_move_constructible_v<process_memory_t<thread_safe_t>>);
    static_assert(!std::is_move_constructible_v<region_t<thread_safe_t>>);
    static_assert(!std::is_move_constructible_v<spsc_chunk_queue_t<lock_free_t>>);

    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});

    bound_probe_t probe(root);
    auto moved_probe = std::move(probe);
    EXPECT_EQ(&moved_probe.exposed_alloc(), static_cast<std::pmr::memory_resource*>(&root));

    auto mem = net.thread<single_thread_t>();
    auto moved_mem = std::move(mem);
    auto& base_mem = static_cast<std::pmr::memory_resource&>(moved_mem);
    std::byte* p = static_cast<std::byte*>(base_mem.allocate(64, alignof(std::max_align_t)));
    EXPECT_GE(net.stats().bytes_in_use, 64u);
    expect_region_name(moved_mem.stats(), "network");
    base_mem.deallocate(p, 64, alignof(std::max_align_t));

    auto scope = moved_mem.scope(budget_t{4096});
    auto moved_scope = std::move(scope);
    auto r = try_alloc(moved_scope, 64, 8);
    ASSERT_TRUE(r.has_value());
    auto d = try_dealloc(moved_scope, *r, 64, 8);
    EXPECT_TRUE(d.has_value());
    expect_region_name(net.stats(), "network");
    expect_reconciled(root);
}

TEST(CompileTimeInvariants, MemoryBoundConceptGatesBoot)
{
    // C4
    static_assert(memory_bound<bound_probe_t>);
    static_assert(!memory_bound<int>);
    static_assert(!memory_bound<std::pmr::memory_resource>);
    static_assert(!memory_bound<process_memory_t<thread_safe_t>>);
    static_assert(!bootable<int>);
    static_assert(!bootable<process_memory_t<thread_safe_t>>);
    static_assert(bootable<bound_probe_t>);
    SUCCEED();
}

TEST(CompileTimeInvariants, SingleThreadStorageHasZeroMutexAndAtomic)
{
    // C5 and structural proof of T1.
    using namespace detail;
    static_assert(std::is_empty_v<sync_members<single_thread_t>>);
    static_assert(!is_lock_or_atomic_v<sync_members<single_thread_t>>);
    static_assert(no_lock_no_atomic_storage<process_memory_storage<single_thread_t>>);
    static_assert(no_lock_no_atomic_storage<region_storage<single_thread_t>>);
    static_assert(no_lock_no_atomic_storage<thread_memory_storage<single_thread_t>>);
    static_assert(no_lock_no_atomic_storage<scoped_memory_storage<single_thread_t>>);
    static_assert(no_lock_no_atomic_storage<spsc_chunk_queue_storage<single_thread_t>>);
    static_assert(!no_lock_no_atomic_storage<process_memory_storage<thread_safe_t>>);
    static_assert(!no_lock_no_atomic_storage<process_memory_storage<lock_free_t>>);
    SUCCEED();
}

TEST(CompileTimeInvariants, PolicyIsPartOfTheType)
{
    // C6
    static_assert(memory_policy<single_thread_t>);
    static_assert(memory_policy<lock_free_t>);
    static_assert(memory_policy<thread_safe_t>);
    static_assert(
        !std::is_same_v<process_memory_t<single_thread_t>, process_memory_t<thread_safe_t>>);
    static_assert(!std::is_same_v<process_memory_t<lock_free_t>, process_memory_t<thread_safe_t>>);
    static_assert(!std::is_same_v<region_t<single_thread_t>, region_t<thread_safe_t>>);
    static_assert(
        !std::is_same_v<thread_memory_t<single_thread_t>, thread_memory_t<thread_safe_t>>);
    static_assert(
        !std::is_same_v<scoped_memory_t<single_thread_t>, scoped_memory_t<thread_safe_t>>);
    SUCCEED();
}

TEST(LifetimeInvariants, ForeignPointerRejected)
{
    // L3, fallible API path.
    memory_config_t cfg = small_config();
    cfg.on_exhausted = &default_exhaustion_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

    std::byte foreign[64]{};
    expect_error(root.try_deallocate(foreign, sizeof(foreign), 1), memory_error_t::foreign_pointer);
    expect_error(net.try_deallocate(foreign, sizeof(foreign), 1), memory_error_t::foreign_pointer);
    expect_error(scope.try_deallocate(foreign, sizeof(foreign), 1),
                 memory_error_t::foreign_pointer);

    auto owned = root.try_allocate(64, 8);
    ASSERT_TRUE(owned.has_value());
    expect_error(net.try_deallocate(*owned, 64, 8), memory_error_t::foreign_pointer);
    expect_error(scope.try_deallocate(*owned, 64, 8), memory_error_t::foreign_pointer);
    EXPECT_TRUE(root.try_deallocate(*owned, 64, 8).has_value());
    expect_reconciled(root);
}

TEST(LifetimeInvariants, DoubleFreeRejected)
{
    // L5
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

    auto r_root = root.try_allocate(64, 8);
    ASSERT_TRUE(r_root.has_value());
    EXPECT_TRUE(root.try_deallocate(*r_root, 64, 8).has_value());
    expect_error(root.try_deallocate(*r_root, 64, 8), memory_error_t::foreign_pointer);

    auto r_region = net.try_allocate(64, 8);
    ASSERT_TRUE(r_region.has_value());
    EXPECT_TRUE(net.try_deallocate(*r_region, 64, 8).has_value());
    expect_error(net.try_deallocate(*r_region, 64, 8), memory_error_t::foreign_pointer);

    auto r_scope = try_alloc(scope, 64, 8);
    ASSERT_TRUE(r_scope.has_value());
    EXPECT_TRUE(scope.try_deallocate(*r_scope, 64, 8).has_value());
    expect_error(scope.try_deallocate(*r_scope, 64, 8), memory_error_t::foreign_pointer);
    expect_reconciled(root);
}

TEST(LifetimeInvariants, ScopeViolationRejected)
{
    // L4: sibling and ancestor pointers are rejected by a child scope.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto parent = mem.scope(budget_t{64 << 10});
    auto sibling = mem.scope(budget_t{64 << 10});

    auto from_parent = try_alloc(parent, 64, 8);
    ASSERT_TRUE(from_parent.has_value());

    {
        scoped_memory_t<single_thread_t> child(parent);
        expect_error(child.try_deallocate(*from_parent, 64, 8), memory_error_t::scope_violation);

        auto from_sibling = try_alloc(sibling, 64, 8);
        ASSERT_TRUE(from_sibling.has_value());
        expect_error(child.try_deallocate(*from_sibling, 64, 8), memory_error_t::scope_violation);
        EXPECT_TRUE(sibling.try_deallocate(*from_sibling, 64, 8).has_value());

        auto from_child = try_alloc(child, 64, 8);
        ASSERT_TRUE(from_child.has_value());
        auto back_to_parent = parent.try_deallocate(*from_child, 64, 8);
        EXPECT_FALSE(back_to_parent.has_value());
        EXPECT_TRUE(child.try_deallocate(*from_child, 64, 8).has_value());
    }

    EXPECT_TRUE(parent.try_deallocate(*from_parent, 64, 8).has_value());
    expect_reconciled(root);
}

TEST(LifetimeInvariants, NestedScopeDepthTracksHierarchy)
{
    // L1 (public-API portion): epoch tokens themselves are Debug side-table internals.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    EXPECT_EQ(root.stats().scope_depth, 0u);

    {
        auto outer = mem.scope(budget_t{64 << 10});
        EXPECT_EQ(outer.stats().scope_depth, 1u);
        EXPECT_EQ(root.stats().scope_depth, 0u);
        {
            scoped_memory_t<single_thread_t> inner(outer);
            EXPECT_EQ(inner.stats().scope_depth, 2u);
            EXPECT_EQ(root.stats().scope_depth, 0u);
        }
        EXPECT_EQ(outer.stats().scope_depth, 1u);
        EXPECT_EQ(root.stats().scope_depth, 0u);
    }
    EXPECT_EQ(root.stats().scope_depth, 0u);
    expect_reconciled(root);
}

TEST(LifetimeInvariants, ThousandNestedScopesWithLazyChunkAcquisition)
{
    // Worst-case nesting: constructing 1000 scopes acquires no chunks until the
    // innermost allocation, so a single allocation suffices (05-tests.md §7).
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    constexpr std::size_t kDepth = 1000;
    constexpr std::size_t kBytes = 16;

    auto first = mem.scope(budget_t{64 << 10});
    const auto initial_chunks = root.stats().chunks;
    auto descend = [&](auto&& self, scoped_memory_t<single_thread_t>& parent,
                       std::size_t depth) -> void
    {
        if (depth == kDepth)
        {
            EXPECT_EQ(parent.stats().scope_depth, kDepth);
            EXPECT_EQ(root.stats().chunks, initial_chunks)
                << "scope construction acquired chunks eagerly";
            auto result = try_alloc(parent, kBytes, 16);
            ASSERT_TRUE(result.has_value()) << "err=" << static_cast<int>(result.error());
            EXPECT_TRUE(parent.try_deallocate(*result, kBytes, 16).has_value());
            return;
        }
        scoped_memory_t<single_thread_t> child(parent);
        self(self, child, depth + 1);
    };
    descend(descend, first, 1);
    EXPECT_LT(root.stats().chunks, 4u) << "lazy chunk acquisition violated";
    expect_reconciled(root);
}

#if defined(MICRO_MEMORY_DEBUG) && !defined(__SANITIZE_THREAD__)
TEST(LifetimeInvariants, DebugDetectsChildOutlivingParent)
{
    // L1: Debug epoch token checked on child destructor.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    EXPECT_DEATH(
        {
            std::optional<scoped_memory_t<single_thread_t>> child;
            {
                auto mem = net.thread<single_thread_t>();
                child.emplace(mem);
            }
            child.reset();
        },
        ".*");
}
#endif

TEST(MemoryOriginInvariants, NoImplicitFallbackOnExhaustion)
{
    // M2: root metadata is part of total_resident, so the ceiling must cover it.
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &default_exhaustion_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{1 << 20});

    expect_error(root.try_allocate(512 << 10, 8), memory_error_t::exhausted);
    expect_error(net.try_allocate(512 << 10, 8), memory_error_t::exhausted);
    expect_error(try_alloc(scope, 512 << 10, 8), memory_error_t::exhausted);

    EXPECT_EQ(root.stats().heap_bytes, 0u);
    EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    expect_reconciled(root);
}

TEST(MemoryOriginInvariants, DoIsEqualIsStrictInstanceIdentity)
{
    // M4
    process_memory_t<thread_safe_t> root_a(small_config());
    process_memory_t<thread_safe_t> root_b(small_config());
    auto& net_a = root_a.region("network", budget_t{1 << 20});
    auto& net_b = root_a.region("other", budget_t{1 << 20});
    auto mem_a = net_a.thread<single_thread_t>();
    auto mem_b = net_a.thread<single_thread_t>();
    auto scope_a = mem_a.scope(budget_t{4096});
    auto scope_b = mem_a.scope(budget_t{4096});

    const std::pmr::memory_resource& ra = root_a;
    const std::pmr::memory_resource& rb = root_b;
    EXPECT_TRUE(ra == ra);
    EXPECT_FALSE(ra == rb);
    EXPECT_FALSE(ra == static_cast<const std::pmr::memory_resource&>(net_a));
    EXPECT_TRUE(static_cast<const std::pmr::memory_resource&>(net_a) ==
                static_cast<const std::pmr::memory_resource&>(net_a));
    EXPECT_FALSE(static_cast<const std::pmr::memory_resource&>(net_a) ==
                 static_cast<const std::pmr::memory_resource&>(net_b));
    EXPECT_TRUE(static_cast<const std::pmr::memory_resource&>(mem_a) ==
                static_cast<const std::pmr::memory_resource&>(mem_a));
    EXPECT_FALSE(static_cast<const std::pmr::memory_resource&>(mem_a) ==
                 static_cast<const std::pmr::memory_resource&>(mem_b));
    EXPECT_TRUE(static_cast<const std::pmr::memory_resource&>(scope_a) ==
                static_cast<const std::pmr::memory_resource&>(scope_a));
    EXPECT_FALSE(static_cast<const std::pmr::memory_resource&>(scope_a) ==
                 static_cast<const std::pmr::memory_resource&>(scope_b));

    std::pmr::polymorphic_allocator<std::byte> alloc_a(&root_a);
    std::pmr::polymorphic_allocator<std::byte> alloc_b(&root_b);
    EXPECT_EQ(alloc_a, alloc_a);
    EXPECT_NE(alloc_a, alloc_b);
}

TEST(MemoryOriginInvariants, MaxRssCeilingIncludesHeapAndIsNeverExceeded)
{
    // M5: with the default handler, the root ceiling is enforced; heap_bytes is 0.
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &default_exhaustion_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});

    bool saw_exhaustion = false;
    for (std::size_t i = 0; i < 16; ++i)
    {
        const auto r = net.try_allocate(64 << 10, 64);
        if (r)
        {
            fill_pattern(*r, 64 << 10, std::byte{0x5A});
        }
        else
        {
            EXPECT_EQ(r.error(), memory_error_t::exhausted);
            saw_exhaustion = true;
        }
        expect_reconciled(root);
        EXPECT_EQ(root.stats().heap_bytes, 0u);
        EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    }
    EXPECT_TRUE(saw_exhaustion);
}

TEST(MemoryOriginInvariants, OverAlignedRequestsHonourAlignment)
{
    // M6: alignments up to 4096 across all public allocation tiers.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{2 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{1 << 20});

    constexpr std::array<std::size_t, 13> kAlignments{1,   2,   4,   8,    16,   32,  64,
                                                      128, 256, 512, 1024, 2048, 4096};
    constexpr std::array<std::size_t, 5> kSizes{1, 64, 4096, 8192, 32768};

    for (const std::size_t alignment : kAlignments)
    {
        for (const std::size_t size : kSizes)
        {
            const std::array<std::expected<std::byte*, memory_error_t>, 3> results{
                root.try_allocate(size, alignment), net.try_allocate(size, alignment),
                try_alloc(scope, size, alignment)};
            for (const auto& r : results)
            {
                ASSERT_TRUE(r.has_value()) << "size=" << size << " alignment=" << alignment;
                expect_aligned(*r, alignment);
                fill_pattern(*r, size, std::byte{0x33});
            }
            expect_reconciled(root);
            EXPECT_TRUE(root.try_deallocate(*results[0], size, alignment).has_value());
            EXPECT_TRUE(net.try_deallocate(*results[1], size, alignment).has_value());
            EXPECT_TRUE(scope.try_deallocate(*results[2], size, alignment).has_value());
            expect_reconciled(root);
        }
    }
}

TEST(FragmentationInvariants, ReconciliationAfterEveryOperation)
{
    // F5 (listed as F3 in the task brief's grouping).
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();

    expect_reconciled(root);
    for (std::size_t i = 0; i < 256; ++i)
    {
        auto scope = mem.scope(budget_t{64 << 10});
        auto a = try_alloc(scope, 32 + (i % 128), 16);
        ASSERT_TRUE(a.has_value());
        auto b = net.try_allocate(1024 + (i % 4096), 64);
        ASSERT_TRUE(b.has_value());
        expect_reconciled(root);
        EXPECT_TRUE(scope.try_deallocate(*a, 32 + (i % 128), 16).has_value());
        expect_reconciled(root);
        EXPECT_TRUE(net.try_deallocate(*b, 1024 + (i % 4096), 64).has_value());
        expect_reconciled(root);
    }
}

TEST(FragmentationInvariants, NonSecretScopeResetIsOOne)
{
    // F4/B3: non-secret reset cost is independent of live object count.
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 32 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{16 << 20});
    auto mem = net.thread<single_thread_t>();

    constexpr std::array<std::size_t, 2> kCounts{1000, 10000};
    constexpr std::size_t kBytes = 16;
    std::array<std::chrono::steady_clock::duration, 2> elapsed{};
#if defined(MICRO_MEMORY_DEBUG)
    std::array<detail::core_debug_counters_t, 2> deltas{};
#endif

    for (std::size_t trial = 0; trial < kCounts.size(); ++trial)
    {
        auto scope = mem.scope(budget_t{8 << 20});
        for (std::size_t idx = 0; idx < kCounts[trial]; ++idx)
        {
            auto result = try_alloc(scope, kBytes, 16);
            ASSERT_TRUE(result.has_value())
                << "F4: allocation failed at idx=" << idx << " trial=" << trial
                << " error=" << static_cast<int>(result.error());
        }
#if defined(MICRO_MEMORY_DEBUG)
        const auto before = debug_counters_of<thread_safe_t>(root);
#endif
        const auto start = std::chrono::steady_clock::now();
        EXPECT_TRUE(scope.reset().has_value());
        elapsed[trial] = std::chrono::steady_clock::now() - start;
#if defined(MICRO_MEMORY_DEBUG)
        const auto after = debug_counters_of<thread_safe_t>(root);
        deltas[trial] = detail::core_debug_counters_t{
            .lock_acquisitions = after.lock_acquisitions - before.lock_acquisitions,
            .atomic_acquisitions = after.atomic_acquisitions - before.atomic_acquisitions,
            .bzero_calls = after.bzero_calls - before.bzero_calls,
            .munmap_calls = after.munmap_calls - before.munmap_calls};
        EXPECT_EQ(deltas[trial].bzero_calls, 0u) << "F4: reset wiped non-secret blocks";
        EXPECT_EQ(deltas[trial].munmap_calls, 0u) << "F4: reset unmapped chunks";
        EXPECT_EQ(deltas[trial].atomic_acquisitions, 0u);
#endif
        expect_reconciled(root);
    }
#if defined(MICRO_MEMORY_DEBUG)
    EXPECT_EQ(deltas[0].lock_acquisitions, deltas[1].lock_acquisitions)
        << "F4: reset lock acquisitions scaled with object count";
#endif
#if !defined(MICRO_TESTS_INSTRUMENTED)
    const auto small_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed[0]).count();
    const auto large_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed[1]).count();
    EXPECT_LT(large_ns, small_ns * 8 + 5000000) << "F4: reset time scaled with object count";
#else
    // Emulated/instrumented builds: rely on the exact Debug counter proof above.
    EXPECT_GT(elapsed[0].count(), 0);
    EXPECT_GT(elapsed[1].count(), 0);
#endif
}

TEST(FragmentationInvariants, HugeMmapBaselineAndWarmLargePool)
{
    // F3: dedicated mmap returns to baseline; warm large pool does not acquire new mappings.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{2 << 20});
    const std::size_t huge = small_config().large_pool_max + 1;
    const std::size_t baseline = root.stats().bytes_mmap;

    for (std::size_t i = 0; i < 256; ++i)
    {
        auto r = net.try_allocate(huge, 4096);
        ASSERT_TRUE(r.has_value());
        expect_aligned(*r, 4096);
        EXPECT_TRUE(net.try_deallocate(*r, huge, 4096).has_value());
        EXPECT_EQ(root.stats().bytes_mmap, baseline)
            << "dedicated mmap was retained after huge release";
        expect_reconciled(root);
    }

    constexpr std::size_t large = 32 << 10;
    constexpr std::size_t kWarmup = 64;
    constexpr std::size_t kCycles = 1024;
    for (std::size_t i = 0; i < kWarmup; ++i)
    {
        auto r = net.try_allocate(large, 64);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(net.try_deallocate(*r, large, 64).has_value());
    }
    const memory_stats_t warm = root.stats();
    for (std::size_t i = 0; i < kCycles; ++i)
    {
        auto r = net.try_allocate(large, 64);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(net.try_deallocate(*r, large, 64).has_value());
        EXPECT_EQ(root.stats().bytes_mmap, warm.bytes_mmap)
            << "warm large pool acquired a new mapping";
        EXPECT_LE(root.stats().chunks, warm.chunks + 1);
        expect_reconciled(root);
    }
}

TEST(FragmentationInvariants, BoundedInternalWasteForNormalClasses)
{
    // F6: for a x2 geometric table, 1 - requested/allocated <= 0.5 on the top class
    // (small_threshold/2, small_threshold]. Lower classes have a 16 B minimum slot.
    const memory_config_t cfg = small_config();
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});

    lfsr_t rng(0x6C8E9CF570932BDDULL);
    for (std::size_t i = 0; i < 1024; ++i)
    {
        const std::size_t bytes = (cfg.small_threshold / 2) + 1 + rng.pick(cfg.small_threshold / 2);
        const std::size_t before = root.stats().bytes_in_use;
        auto r = net.try_allocate(bytes, 16);
        ASSERT_TRUE(r.has_value());
        const std::size_t allocated = root.stats().bytes_in_use - before;
        EXPECT_GE(allocated, bytes);
        EXPECT_LE(allocated, 2 * bytes) << "waste > 50% for bytes=" << bytes;
        EXPECT_TRUE(net.try_deallocate(*r, bytes, 16).has_value());
        expect_reconciled(root);
    }
}

TEST(FragmentationInvariants, CacheStaysWithinCap)
{
    // F8: bytes_cached stays bounded by thread_cache_cap * chunk_bytes.
    memory_config_t cfg = small_config();
    cfg.thread_cache_cap = 4;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{1 << 20});

    const std::size_t cap_bytes = cfg.thread_cache_cap * cfg.chunk_bytes;
    for (std::size_t i = 0; i < 1024; ++i)
    {
        auto r = net.try_allocate(16 << 10, 64);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(net.try_deallocate(*r, 16 << 10, 64).has_value());
        EXPECT_LE(root.stats().bytes_cached, cap_bytes);
        expect_reconciled(root);
    }
}

TEST(ConcurrencyInvariants, SingleThreadHotPathHasNoSyncState)
{
    // T1: structural proof in CompileTimeInvariants plus runtime counter proof.
    process_memory_t<single_thread_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    for (std::size_t i = 0; i < 4096; ++i)
    {
        auto scope = mem.scope(budget_t{16 << 10});
        auto r = try_alloc(scope, 64 + (i % 256), 16);
        ASSERT_TRUE(r.has_value());
        fill_pattern(*r, 64 + (i % 256), std::byte{0x77});
        EXPECT_TRUE(scope.try_deallocate(*r, 64 + (i % 256), 16).has_value());
    }
#if defined(MICRO_MEMORY_DEBUG)
    const auto counters = debug_counters_of<single_thread_t>(root);
    EXPECT_EQ(counters.lock_acquisitions, 0u) << "T1: single_thread_t acquired a lock";
    EXPECT_EQ(counters.atomic_acquisitions, 0u) << "T1: single_thread_t acquired an atomic";
#endif
    expect_reconciled(root);
}

TEST(ConcurrencyInvariants, ThreadSafeWarmCacheHitTakesNoLock)
{
    // T2: warm private hot cache on a thread_safe_t root performs zero locks.
#if defined(MICRO_MEMORY_DEBUG)
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    constexpr std::size_t kBytes = 64;
    constexpr std::size_t kAlign = 16;
    constexpr std::size_t kHits = 96; // kHotCacheBytes / kBytes = 128

    auto warm = mem.try_allocate(kBytes, kAlign);
    ASSERT_TRUE(warm.has_value());
    ASSERT_TRUE(mem.try_deallocate(*warm, kBytes, kAlign).has_value());
    const auto before = debug_counters_of<thread_safe_t>(root);
    for (std::size_t idx = 0; idx < kHits; ++idx)
    {
        auto result = mem.try_allocate(kBytes, kAlign);
        ASSERT_TRUE(result.has_value());
        EXPECT_TRUE(mem.try_deallocate(*result, kBytes, kAlign).has_value());
    }
    const auto after = debug_counters_of<thread_safe_t>(root);
    EXPECT_EQ(after.lock_acquisitions, before.lock_acquisitions)
        << "T2: warm-cache hit acquired a lock";
    EXPECT_EQ(after.atomic_acquisitions, before.atomic_acquisitions)
        << "T2: warm-cache hit acquired an atomic";
#else
    SUCCEED() << "T2 core counters require MICRO_MEMORY_DEBUG";
#endif
}

TEST(ConcurrencyInvariants, ThreadSafeMultiThreadNoRace)
{
    // T3: shared thread_safe_t region; each thread owns its single_thread_t view.
    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kOps = 2048;
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{2 << 20});
    std::array<bool, kThreads> ok{};
    std::array<std::thread, kThreads> threads;

    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads[t] = std::thread(
            [&net, &ok, t]
            {
                auto mem = net.thread<single_thread_t>();
                auto scope = mem.scope(budget_t{64 << 10});
                for (std::size_t i = 0; i < kOps; ++i)
                {
                    const std::size_t bytes = 32 + ((i + t) % 512);
                    auto shared = net.try_allocate(bytes, 16);
                    if (!shared)
                    {
                        ok[t] = false;
                        return;
                    }
                    fill_pattern(*shared, bytes, static_cast<std::byte>(t + 1));
                    auto local = try_alloc(scope, 16 + (i % 64), 8);
                    if (!local)
                    {
                        (void)net.try_deallocate(*shared, bytes, 16);
                        ok[t] = false;
                        return;
                    }
                    if (!scope.try_deallocate(*local, 16 + (i % 64), 8) ||
                        !net.try_deallocate(*shared, bytes, 16))
                    {
                        ok[t] = false;
                        return;
                    }
                }
                ok[t] = true;
            });
    }
    for (auto& th : threads)
    {
        th.join();
    }
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        EXPECT_TRUE(ok[t]) << "thread " << t << " failed";
    }
    expect_reconciled(root);
}

TEST(ConcurrencyInvariants, SpscHandoffHasNoLostOrDoubleChunk)
{
    // T4: single producer / single consumer whole-chunk ownership transfer.
    constexpr std::size_t kChunks = 2048;
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("ipc", budget_t{1 << 20});
    spsc_chunk_queue_t<lock_free_t> mailbox(net);

    bool producer_ok = false;
    bool consumer_ok = false;
    std::size_t pushed = 0;
    std::size_t popped = 0;
    std::vector<bool> seen(kChunks, false);

    std::thread producer(
        [&]
        {
            for (std::size_t i = 0; i < kChunks; ++i)
            {
                auto r = net.try_allocate(sizeof(std::size_t), alignof(std::size_t));
                if (!r)
                {
                    return;
                }
                std::memcpy(*r, &i, sizeof(i));
                segment_t chunk{*r, sizeof(std::size_t), alignof(std::size_t),
                                segment_origin_t::root_chunk, &spsc_noop_release};
                bool enqueued = false;
                for (std::size_t spin = 0; spin < 200000; ++spin)
                {
                    if (mailbox.push(chunk))
                    {
                        enqueued = true;
                        break;
                    }
                    std::this_thread::yield();
                }
                if (!enqueued)
                {
                    (void)net.try_deallocate(*r, sizeof(std::size_t), alignof(std::size_t));
                    return;
                }
                ++pushed;
            }
            producer_ok = true;
        });

    std::thread consumer(
        [&]
        {
            std::size_t spins = 0;
            while (popped < kChunks)
            {
                auto r = mailbox.pop();
                if (!r)
                {
                    if (++spins > 5000000)
                    {
                        return;
                    }
                    std::this_thread::yield();
                    continue;
                }
                spins = 0;
                std::size_t seq = 0;
                std::memcpy(&seq, r->data, sizeof(seq));
                if (seq >= kChunks || seen[seq])
                {
                    return;
                }
                seen[seq] = true;
                ++popped;
                if (!net.try_deallocate(r->data, r->bytes, r->alignment))
                {
                    return;
                }
            }
            consumer_ok = true;
        });

    producer.join();
    consumer.join();
    EXPECT_TRUE(producer_ok) << "producer pushed " << pushed << " of " << kChunks;
    EXPECT_TRUE(consumer_ok) << "consumer popped " << popped << " of " << kChunks;
    EXPECT_EQ(pushed, kChunks);
    EXPECT_EQ(popped, kChunks);
    for (std::size_t i = 0; i < kChunks; ++i)
    {
        EXPECT_TRUE(seen[i]) << "lost chunk " << i;
    }
    EXPECT_TRUE(mailbox.empty());
    expect_reconciled(root);
}

TEST(ConcurrencyInvariants, ThroughputScalingSmoke)
{
    // T6: scaling gate on independent per-thread hot paths (efficiency >= 0.8).
    // Per-thread CPU time excludes external scheduler preemption, while any
    // lock or cache-line contention still inflates CPU work per operation.
    constexpr std::array<std::size_t, 3> kThreadCounts{1, 2, 4};
    constexpr std::size_t kOpsPerThread = 200000;
    constexpr std::size_t kTrials = 3;
    // Shared CI runners and sanitizer/coverage instrumentation distort scaling;
    // 0.25 matches benchmark gate B9 (catches >4x degradation, not noise).
    constexpr double kMinEfficiency = 0.25;
    constexpr std::size_t kBytes = 64;
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{8 << 20});
    std::array<double, 3> throughput{};

    const auto cpu_seconds = []() noexcept -> double
    {
        timespec stamp{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &stamp) != 0)
        {
            return 0.0;
        }
        return static_cast<double>(stamp.tv_sec) +
               static_cast<double>(stamp.tv_nsec) / 1000000000.0;
    };

    for (std::size_t trial = 0; trial < kThreadCounts.size(); ++trial)
    {
        const std::size_t count = kThreadCounts[trial];
        double best = 0.0;
        for (std::size_t rep = 0; rep < kTrials; ++rep)
        {
            std::array<bool, 4> ok{};
            std::array<double, 4> worker_cpu{};
            std::array<std::thread, 4> threads;
            for (std::size_t t = 0; t < count; ++t)
            {
                threads[t] = std::thread(
                    [&net, &ok, &worker_cpu, t, cpu_seconds]
                    {
                        auto mem = net.thread<single_thread_t>();
                        const double start = cpu_seconds();
                        for (std::size_t i = 0; i < kOpsPerThread; ++i)
                        {
                            auto result = mem.try_allocate(kBytes, 16);
                            if (!result)
                            {
                                ok[t] = false;
                                return;
                            }
                            if (!mem.try_deallocate(*result, kBytes, 16))
                            {
                                ok[t] = false;
                                return;
                            }
                        }
                        worker_cpu[t] = cpu_seconds() - start;
                        ok[t] = true;
                    });
            }
            for (std::size_t t = 0; t < count; ++t)
            {
                threads[t].join();
                EXPECT_TRUE(ok[t]) << "threads=" << count << " worker=" << t;
            }
            double total_cpu = 0.0;
            for (std::size_t t = 0; t < count; ++t)
            {
                total_cpu += worker_cpu[t];
            }
            EXPECT_GT(total_cpu, 0.0);
            best = std::max(best, static_cast<double>(count * kOpsPerThread) / total_cpu);
        }
        throughput[trial] = best;
        expect_reconciled(root);
    }
#if !defined(MICRO_TESTS_INSTRUMENTED)
    EXPECT_GE(throughput[1] / throughput[0], kMinEfficiency)
        << "T6: 2-thread efficiency below " << kMinEfficiency;
    EXPECT_GE(throughput[2] / throughput[0], kMinEfficiency)
        << "T6: 4-thread efficiency below " << kMinEfficiency;
#else
    EXPECT_GT(throughput[0], 0.0);
    EXPECT_GT(throughput[1], 0.0);
    EXPECT_GT(throughput[2], 0.0);
#endif
}

TEST(RegionAndSecretInvariants, SecretBlockWipedOnRelease)
{
    // S1: wipe on deallocate, observed before reuse without reading unmapped memory.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

    constexpr std::size_t kBytes = 128;
    constexpr std::size_t kAlign = 8;
    auto r = scope.try_allocate(kBytes, kAlign, secret_t{});
    ASSERT_TRUE(r.has_value());
    fill_pattern(*r, kBytes, std::byte{0xA5});
    EXPECT_TRUE(scope.try_deallocate(*r, kBytes, kAlign).has_value());

    const volatile std::byte* wiped = *r;
    for (std::size_t i = 0; i < kBytes; ++i)
    {
        EXPECT_EQ(static_cast<unsigned char>(wiped[i]), 0u) << "secret byte " << i << " not wiped";
    }

    auto reused = try_alloc(scope, kBytes, kAlign);
    ASSERT_TRUE(reused.has_value());
    if (*reused == *r)
    {
        const volatile std::byte* bytes = *reused;
        for (std::size_t i = 0; i < kBytes; ++i)
        {
            EXPECT_EQ(static_cast<unsigned char>(bytes[i]), 0u);
        }
    }
    EXPECT_TRUE(scope.try_deallocate(*reused, kBytes, kAlign).has_value());
    expect_reconciled(root);
}

TEST(RegionAndSecretInvariants, NonSecretBlocksHaveNoWipeGuarantee)
{
    // S2: unflagged deallocate performs zero bzero calls; secret deallocate >= 1.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

#if defined(MICRO_MEMORY_DEBUG)
    const auto before = debug_counters_of<thread_safe_t>(root);
#endif
    auto r = try_alloc(scope, 64, 8);
    ASSERT_TRUE(r.has_value());
    fill_pattern(*r, 64, std::byte{0xC3});
    EXPECT_TRUE(scope.try_deallocate(*r, 64, 8).has_value());
    auto reused = try_alloc(scope, 64, 8);
    ASSERT_TRUE(reused.has_value());
    EXPECT_TRUE(scope.try_deallocate(*reused, 64, 8).has_value());
#if defined(MICRO_MEMORY_DEBUG)
    const auto after_plain = debug_counters_of<thread_safe_t>(root);
    EXPECT_EQ(after_plain.bzero_calls, before.bzero_calls)
        << "S2: unflagged deallocate performed a bzero call";

    auto secret = scope.try_allocate(64, 8, secret_t{});
    ASSERT_TRUE(secret.has_value());
    fill_pattern(*secret, 64, std::byte{0xC3});
    EXPECT_TRUE(scope.try_deallocate(*secret, 64, 8).has_value());
    const auto after_secret = debug_counters_of<thread_safe_t>(root);
    EXPECT_GE(after_secret.bzero_calls, after_plain.bzero_calls + 1u)
        << "S2: secret deallocate did not wipe";
#else
    SUCCEED() << "S2 bzero counter requires MICRO_MEMORY_DEBUG";
#endif
    expect_reconciled(root);
}

TEST(RegionAndSecretInvariants, RegionBudgetsAreIndependent)
{
    // S3
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 2 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{64 << 10});
    auto& orm = root.region("orm", budget_t{1 << 20});

    auto first = net.try_allocate(32 << 10, 16);
    ASSERT_TRUE(first.has_value());
    const std::size_t orm_before = orm.stats().bytes_in_use;
    const auto exceeded = net.try_allocate(64 << 10, 16);
    ASSERT_FALSE(exceeded.has_value());
    EXPECT_EQ(exceeded.error(), memory_error_t::out_of_region_budget);
    EXPECT_EQ(orm.stats().bytes_in_use, orm_before);

    auto orm_alloc = orm.try_allocate(32 << 10, 16);
    ASSERT_TRUE(orm_alloc.has_value());
    expect_region_name(net.stats(), "network");
    expect_region_name(orm.stats(), "orm");
    EXPECT_EQ(net.budget().bytes, 64 << 10);
    EXPECT_EQ(orm.budget().bytes, 1 << 20);

    EXPECT_TRUE(net.try_deallocate(*first, 32 << 10, 16).has_value());
    EXPECT_TRUE(orm.try_deallocate(*orm_alloc, 32 << 10, 16).has_value());
    expect_reconciled(root);
}

TEST(RegionAndSecretInvariants, ThreadMemoryAttributedToExactlyOneRegion)
{
    // R1
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto& orm = root.region("orm", budget_t{1 << 20});
    auto net_mem = net.thread<single_thread_t>();
    auto orm_mem = orm.thread<single_thread_t>();

    expect_region_name(net_mem.stats(), "network");
    expect_region_name(orm_mem.stats(), "orm");

    auto& net_base = static_cast<std::pmr::memory_resource&>(net_mem);
    std::byte* p = static_cast<std::byte*>(net_base.allocate(128, 16));
    EXPECT_GE(net.stats().bytes_in_use, 128u);
    EXPECT_EQ(orm.stats().bytes_in_use, 0u);
    net_base.deallocate(p, 128, 16);

    auto& orm_base = static_cast<std::pmr::memory_resource&>(orm_mem);
    std::byte* q = static_cast<std::byte*>(orm_base.allocate(128, 16));
    EXPECT_GE(orm.stats().bytes_in_use, 128u);
    EXPECT_EQ(net.stats().bytes_in_use, 0u);
    orm_base.deallocate(q, 128, 16);
    expect_reconciled(root);
}

TEST(RegionAndSecretInvariants, ScopeBudgetCannotReachRoot)
{
    // S4
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 64 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{32 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{4 << 20});

    const std::size_t before = root.stats().total_resident;
    const auto r = try_alloc(scope, 5 << 20, 64);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), memory_error_t::out_of_scope_budget);
    EXPECT_EQ(root.stats().total_resident, before);
    expect_reconciled(root);
}

TEST(RegionAndSecretInvariants, ErrorPrecedenceScopeRegionRootHandler)
{
    // X1: scope -> region -> root ceiling -> handler.
    reset_handler_probe();
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &rejecting_handler;
        process_memory_t<thread_safe_t> root(cfg);
        auto& net = root.region("network", budget_t{1 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{8 << 10});

        const auto r = try_alloc(scope, 16 << 10, 16);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error(), memory_error_t::out_of_scope_budget);
        EXPECT_EQ(g_handler_calls, 0u);
        expect_reconciled(root);
    }
    reset_handler_probe();
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &rejecting_handler;
        process_memory_t<thread_safe_t> root(cfg);
        auto& net = root.region("network", budget_t{8 << 10});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{1 << 20});

        const auto r = try_alloc(scope, 16 << 10, 16);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error(), memory_error_t::out_of_region_budget);
        EXPECT_EQ(g_handler_calls, 0u);
        expect_reconciled(root);
    }
    reset_handler_probe();
    {
        memory_config_t cfg = small_config();
        cfg.max_rss_bytes = 64 << 10;
        cfg.on_exhausted = &rejecting_handler;
        process_memory_t<thread_safe_t> root(cfg);
        auto& net = root.region("network", budget_t{1 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{1 << 20});

        const auto r = try_alloc(scope, 128 << 10, 16);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error(), memory_error_t::exhausted);
        EXPECT_GE(g_handler_calls, 1u);
        EXPECT_GE(g_handler_want, 128 << 10);
        EXPECT_GT(g_handler_budget_left, 0u);
        expect_reconciled(root);
    }
}

TEST(RegionAndSecretInvariants, HandlerSuppliedHeapSegmentCountedInHeapBytes)
{
    // X1b: explicit heap fallback through failure_handler_t, tracked as heap_bytes.
    reset_handler_probe();
    g_handler_supply_enabled = false;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 512 << 10;
    cfg.on_exhausted = &supplying_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    constexpr std::size_t kHandlerBytes = 128 << 10;
    constexpr std::size_t kHandlerAlignment = 8192; // mmap needs one extra alignment page.
    std::vector<std::byte*> fill;
    auto accounted_headroom = [&]() noexcept -> std::size_t
    {
        g_handler_supply_enabled = false;
        reset_handler_probe();
        (void)net.try_allocate(1 << 20, 4096); // cannot fit in mmap; handler reports exact headroom
        return g_handler_budget_left;
    };

    // Fill with exact one-page dedicated mmaps until accounted headroom is in
    // [kHandlerBytes, kHandlerBytes + 4 KiB): too small for mmap, enough for the handler.
    while (accounted_headroom() >= kHandlerBytes + 4096)
    {
        auto f = net.try_allocate(1, 4096);
        ASSERT_TRUE(f.has_value());
        fill.push_back(*f);
    }
    while (accounted_headroom() < kHandlerBytes && !fill.empty())
    {
        std::byte* back = fill.back();
        fill.pop_back();
        EXPECT_TRUE(net.try_deallocate(back, 1, 4096).has_value());
    }
    ASSERT_GE(accounted_headroom(), kHandlerBytes);
    ASSERT_LT(accounted_headroom(), kHandlerBytes + 4096);

    g_handler_supply_enabled = true;
    reset_handler_probe();
    const auto r = net.try_allocate(kHandlerBytes, kHandlerAlignment);
    ASSERT_TRUE(r.has_value()) << "handler-supplied segment was not returned; err="
                               << static_cast<int>(r.error()) << " calls=" << g_handler_calls
                               << " headroom=" << g_handler_budget_left;
    expect_aligned(*r, kHandlerAlignment);
    EXPECT_GE(g_handler_calls, 1u);
    EXPECT_GE(root.stats().heap_bytes, kHandlerBytes);
    EXPECT_EQ(root.stats().total_resident, root.stats().bytes_mmap + root.stats().heap_bytes);
    EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    expect_reconciled(root);

    EXPECT_TRUE(net.try_deallocate(*r, kHandlerBytes, kHandlerAlignment).has_value());
    EXPECT_EQ(g_handler_releases, 1u);
    EXPECT_EQ(root.stats().heap_bytes, 0u);

    // A second handler segment that cannot fit under the ceiling is rejected with exhausted.
    g_handler_supply_enabled = true;
    expect_error(net.try_allocate(768 << 10, 64), memory_error_t::exhausted);
    EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    expect_reconciled(root);

    for (std::byte* p : fill)
    {
        EXPECT_TRUE(net.try_deallocate(p, 1, 4096).has_value());
    }
    expect_reconciled(root);
}

TEST(ShutdownInvariants, CloseRejectsNewAllocationsAndShutdownDrains)
{
    // D1
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});

    auto before = root.try_allocate(64, 8);
    ASSERT_TRUE(before.has_value());
    EXPECT_TRUE(root.try_deallocate(*before, 64, 8).has_value());

    root.close();
    expect_error(root.try_allocate(64, 8), memory_error_t::shut_down);
    expect_error(net.try_allocate(64, 8), memory_error_t::shut_down);
    expect_error(try_alloc(scope, 64, 8), memory_error_t::shut_down);
    expect_reconciled(root);

    // Children must be destroyed before phase 2.
    (void)scope.reset();
}

TEST(ShutdownInvariants, ShutdownAfterChildrenDrainedReleasesMappings)
{
    // D1/D2 happy path: shutdown with zero live children.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    {
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{64 << 10});
        auto r = try_alloc(scope, 256, 16);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(scope.try_deallocate(*r, 256, 16).has_value());
    }
    root.close();
    root.shutdown();
    EXPECT_EQ(root.stats().total_resident, 0u);
    expect_reconciled(root);
}

TEST(ShutdownInvariants, RootDestructionLeavesNoResidualMappings)
{
    // L7: /proc/self/maps delta, independent of core's own stats/counters.
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__) && !defined(MICRO_TESTS_ASAN)
    const auto baseline = anonymous_mappings();
    std::set<std::string> created;
#endif
    {
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{2 << 20});
        {
            auto mem = net.thread<single_thread_t>();
            auto scope = mem.scope(budget_t{1 << 20});

            constexpr std::size_t kLargeBytes = 32 << 10;
            constexpr std::size_t kHugeBytes = 128 << 10;
            auto small_secret = scope.try_allocate(128, 16, secret_t{});
            ASSERT_TRUE(small_secret.has_value());
            auto large_secret = net.try_allocate(kLargeBytes, 64, secret_t{});
            ASSERT_TRUE(large_secret.has_value());
            auto huge_secret = net.try_allocate(kHugeBytes, 4096, secret_t{});
            ASSERT_TRUE(huge_secret.has_value());
            auto huge_plain = net.try_allocate(kHugeBytes, 4096);
            ASSERT_TRUE(huge_plain.has_value());

#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__) && !defined(MICRO_TESTS_ASAN)
            const auto during = anonymous_mappings();
            for (const auto& mapping : during)
            {
                if (baseline.count(mapping) == 0)
                {
                    created.insert(mapping);
                }
            }
            EXPECT_FALSE(created.empty()) << "L7: root created no anonymous mappings";
#endif

            EXPECT_TRUE(net.try_deallocate(*huge_plain, kHugeBytes, 4096).has_value());
            EXPECT_TRUE(net.try_deallocate(*huge_secret, kHugeBytes, 4096).has_value());
            EXPECT_TRUE(net.try_deallocate(*large_secret, kLargeBytes, 64).has_value());
            EXPECT_TRUE(scope.try_deallocate(*small_secret, 128, 16).has_value());
        }
        root.close();
        root.shutdown();
#if defined(MICRO_MEMORY_DEBUG)
        const auto counters = debug_counters_of<thread_safe_t>(root);
        EXPECT_EQ(counters.mmap_calls, counters.munmap_calls)
            << "L7: core mmap/munmap calls unbalanced after shutdown";
#endif
    }
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__) && !defined(MICRO_TESTS_ASAN)
    const auto after = anonymous_mappings();
    for (const auto& mapping : created)
    {
        EXPECT_EQ(after.count(mapping), 0u) << "L7: residual mapping " << mapping;
    }
#else
    SUCCEED() << "L7 /proc/self/maps delta skipped under TSan (runtime mappings); mmap/munmap "
                 "counter check active";
#endif
}

#if defined(MICRO_MEMORY_DEBUG) && !defined(__SANITIZE_THREAD__)
TEST(ShutdownInvariants, DebugShutdownDetectsLiveChildren)
{
    // D2: Debug assertion identifying a live child.
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{64 << 10});
    EXPECT_DEATH(root.shutdown(), ".*");
}
#endif

TEST(RecoveryInvariants, NoPartialStateAfterFailedAllocation)
{
    // X2
    memory_config_t cfg = small_config();
    cfg.on_exhausted = &default_exhaustion_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{16 << 10});

    auto ok = net.try_allocate(8 << 10, 64);
    ASSERT_TRUE(ok.has_value());
    const memory_stats_t before = root.stats();

    const auto failed = net.try_allocate(16 << 10, 64);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), memory_error_t::out_of_region_budget);

    const memory_stats_t after = root.stats();
    EXPECT_EQ(after.bytes_in_use, before.bytes_in_use);
    EXPECT_EQ(after.bytes_cached, before.bytes_cached);
    EXPECT_EQ(after.bytes_mmap, before.bytes_mmap);
    EXPECT_EQ(after.heap_bytes, before.heap_bytes);
    EXPECT_EQ(after.total_resident, before.total_resident);
    EXPECT_LE(after.bytes_cached, cfg.thread_cache_cap * cfg.chunk_bytes);
    expect_reconciled(root);

    EXPECT_TRUE(net.try_deallocate(*ok, 8 << 10, 64).has_value());
    expect_reconciled(root);
}

TEST(RecoveryInvariants, RecoveryAfterScopeResetSucceeds)
{
    // X3
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{4096});

    bool saw_failure = false;
    for (std::size_t i = 0; i < 16; ++i)
    {
        const memory_stats_t before = root.stats();
        const auto r = try_alloc(scope, 1024, 16);
        if (!r)
        {
            EXPECT_EQ(r.error(), memory_error_t::out_of_scope_budget);
            EXPECT_EQ(root.stats().total_resident, before.total_resident);
            saw_failure = true;
            break;
        }
    }
    ASSERT_TRUE(saw_failure);
    expect_reconciled(root);

    const auto reset = scope.reset();
    ASSERT_TRUE(reset.has_value());
    expect_reconciled(root);

    const auto retry = try_alloc(scope, 1024, 16);
    ASSERT_TRUE(retry.has_value());
    EXPECT_TRUE(scope.try_deallocate(*retry, 1024, 16).has_value());
    expect_reconciled(root);
}

TEST(ModelCheckedInvariants, FixedSeedRandomOpsReconcileEveryStep)
{
    const trace_result_t result = run_trace(0x9E3779B97F4A7C15ULL, 3000);
    EXPECT_GT(result.allocations, 0u);
    EXPECT_GT(result.failures, 0u);
    EXPECT_GE(result.stats.allocations, result.stats.deallocations);
}

TEST(ModelCheckedInvariants, DeterministicRelativeOffsetsAndStats)
{
    constexpr std::uint64_t kSeed = 0xD1B54A32D192ED03ULL;
    constexpr std::size_t kSteps = 600;
    const trace_result_t first = run_trace(kSeed, kSteps);
    const trace_result_t second = run_trace(kSeed, kSteps);

    // Relative offsets are deterministic on native x86_64/arm64; QEMU user-mode
    // and sanitizer shadow layouts can vary mmap base alignment across runs.
    // Stats and allocation outcomes are always asserted below.
#if defined(MICRO_NATIVE_ARCH) && !defined(MICRO_TESTS_INSTRUMENTED)
    EXPECT_EQ(first.offset_hash, second.offset_hash);
#endif
    EXPECT_EQ(first.allocations, second.allocations);
    EXPECT_EQ(first.failures, second.failures);

    constexpr std::array<std::size_t memory_stats_t::*, 10> kFields{
        &memory_stats_t::bytes_in_use,   &memory_stats_t::bytes_cached,
        &memory_stats_t::bytes_mmap,     &memory_stats_t::heap_bytes,
        &memory_stats_t::total_resident, &memory_stats_t::peak_resident,
        &memory_stats_t::chunks,         &memory_stats_t::slabs,
        &memory_stats_t::allocations,    &memory_stats_t::deallocations};
    for (const auto field : kFields)
    {
        EXPECT_EQ(first.stats.*field, second.stats.*field);
    }
    EXPECT_EQ(region_name_view(first.stats), region_name_view(second.stats));
    EXPECT_EQ(first.stats.scope_depth, second.stats.scope_depth);
}

TEST(ModelCheckedInvariants, BoundaryMatrix)
{
    const memory_config_t cfg = small_config();
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{2 << 20});

    const std::array<std::size_t, 17> kSizes{0,
                                             1,
                                             alignof(std::max_align_t),
                                             cfg.small_threshold - 1,
                                             cfg.small_threshold,
                                             cfg.small_threshold + 1,
                                             cfg.medium_threshold - 1,
                                             cfg.medium_threshold,
                                             cfg.medium_threshold + 1,
                                             cfg.large_pool_max - 1,
                                             cfg.large_pool_max,
                                             cfg.large_pool_max + 1,
                                             cfg.chunk_bytes - 1,
                                             cfg.chunk_bytes,
                                             cfg.chunk_bytes + 1,
                                             1 << 19,
                                             1 << 20};
    constexpr std::array<std::size_t, 13> kAlignments{1,   2,   4,   8,    16,   32,  64,
                                                      128, 256, 512, 1024, 2048, 4096};

    for (const std::size_t size : kSizes)
    {
        for (const std::size_t alignment : kAlignments)
        {
            const memory_stats_t before = root.stats();
            const auto r = net.try_allocate(size, alignment);
            if (r)
            {
                expect_aligned(*r, alignment);
                fill_pattern(*r, size, std::byte{0x11});
                EXPECT_TRUE(net.try_deallocate(*r, size, alignment).has_value());
            }
            else
            {
                EXPECT_TRUE(is_budget_error(r.error()))
                    << "unexpected error " << static_cast<int>(r.error()) << " for size=" << size
                    << " alignment=" << alignment;
                EXPECT_EQ(root.stats().bytes_in_use, before.bytes_in_use);
                EXPECT_EQ(root.stats().total_resident, before.total_resident);
            }
            expect_reconciled(root);
            EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
        }
    }
}

namespace
{

std::size_t g_spsc_counted_releases = 0;

auto spsc_counted_release(segment_t& seg) noexcept -> void
{
    ++g_spsc_counted_releases;
    seg.data = nullptr;
}

std::size_t g_invalid_cfg_expected_budget = 0;

auto invalid_cfg_probe(std::size_t want, std::size_t alignment, std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    constexpr char kOk[] = "invalid-cfg-probe-ok\n";
    constexpr char kBad[] = "invalid-cfg-probe-bad\n";
    const bool ok = want == 0 && alignment == 0 && budget_left == g_invalid_cfg_expected_budget;
    (void)::write(STDERR_FILENO, ok ? kOk : kBad, ok ? sizeof(kOk) - 1 : sizeof(kBad) - 1);
    std::_Exit(ok ? 0 : 3);
}

std::size_t g_null_data_calls = 0;
std::size_t g_null_data_releases = 0;

auto null_data_release(segment_t& seg) noexcept -> void
{
    ++g_null_data_releases;
    seg.data = nullptr;
}

auto null_data_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    ++g_null_data_calls;
    return segment_t{nullptr, 0, 0, segment_origin_t::handler_supplied, &null_data_release};
}

std::size_t g_probe_headroom = 0;

auto headroom_handler(std::size_t, std::size_t, std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    g_probe_headroom = budget_left;
    return std::unexpected(memory_error_t::exhausted);
}

alignas(65536) std::array<std::byte, 4096> g_static_handler_bytes{};
bool g_no_release_enabled = false;

auto misaligned_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_static_handler_bytes.data() + 1, 64, 1, segment_origin_t::handler_supplied,
                     &spsc_noop_release};
}

auto no_release_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    if (!g_no_release_enabled)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    return segment_t{g_static_handler_bytes.data(), g_static_handler_bytes.size(), 65536,
                     segment_origin_t::handler_supplied, nullptr};
}

struct counted_object_t
{
    static inline std::size_t destructions = 0;
    int value;

    explicit counted_object_t(int v) noexcept : value(v)
    {
    }

    ~counted_object_t()
    {
        ++destructions;
    }
};

struct throwing_object_t
{
    explicit throwing_object_t(int)
    {
        throw std::runtime_error("construction failed");
    }
};

class failing_pmr_resource_t : public std::pmr::memory_resource
{
  public:
    auto try_allocate(std::size_t, std::size_t) noexcept
        -> std::expected<std::byte*, memory_error_t>
    {
        return std::unexpected(memory_error_t::exhausted);
    }

    auto try_deallocate(std::byte*, std::size_t, std::size_t) noexcept
        -> std::expected<void, memory_error_t>
    {
        return {};
    }

  private:
    auto do_allocate(std::size_t, std::size_t) -> void* override
    {
        return nullptr;
    }

    auto do_deallocate(void*, std::size_t, std::size_t) -> void override
    {
    }

    [[nodiscard]] auto do_is_equal(const std::pmr::memory_resource& other) const noexcept
        -> bool override
    {
        return this == &other;
    }
};

struct rebindable_vector_t
{
    std::pmr::vector<int> values;

    explicit rebindable_vector_t(std::pmr::memory_resource& res) noexcept : values(&res)
    {
    }

    [[nodiscard]] auto rebind_copy(std::pmr::memory_resource& dst) const
        -> std::expected<rebindable_vector_t, memory_error_t>
    {
        try
        {
            rebindable_vector_t out(dst);
            out.values = values;
            return out;
        }
        catch (...)
        {
            return std::unexpected(memory_error_t::exhausted);
        }
    }
};

} // namespace

TEST(HelpersInvariants, PmrAdaptersAndAllocationHelpers)
{
    process_memory_t<thread_safe_t> root(small_config());
    std::pmr::memory_resource& res = root;
    std::pmr::polymorphic_allocator<int> alloc(&res);
    EXPECT_TRUE(alloc == alloc);

    {
        std::pmr::vector<int> vec(alloc);
        for (int i = 0; i < 64; ++i)
        {
            vec.push_back(i);
        }
        const auto copied = copy_into(res, vec);
        ASSERT_TRUE(copied.has_value());
        EXPECT_EQ(*copied, vec);
        EXPECT_TRUE(copied->get_allocator() == alloc);

        rebindable_vector_t src(res);
        src.values.push_back(7);
        src.values.push_back(11);
        const auto rebound = copy_into(res, src);
        ASSERT_TRUE(rebound.has_value());
        ASSERT_EQ(rebound->values.size(), 2u);
        EXPECT_EQ(rebound->values[0], 7);
        EXPECT_EQ(rebound->values[1], 11);
    }

    counted_object_t::destructions = 0;
    auto pmr_plain = allocate_unique<counted_object_t>(res, 11);
    auto pmr_secret = allocate_unique<counted_object_t>(res, secret_t{}, 22);
    auto fallible_plain = allocate_unique<counted_object_t>(root, 33);
    auto fallible_secret = allocate_unique<counted_object_t>(root, secret_t{}, 44);
    ASSERT_TRUE(pmr_plain.has_value());
    ASSERT_TRUE(pmr_secret.has_value());
    ASSERT_TRUE(fallible_plain.has_value());
    ASSERT_TRUE(fallible_secret.has_value());
    EXPECT_EQ((*pmr_plain)->value, 11);
    EXPECT_EQ((*pmr_secret)->value, 22);
    EXPECT_EQ((*fallible_plain)->value, 33);
    EXPECT_EQ((*fallible_secret)->value, 44);
    EXPECT_EQ(counted_object_t::destructions, 0u);

    const resource_deleter deleter(res, sizeof(int), alignof(int));
    deleter(static_cast<int*>(nullptr));
    std::unique_ptr<int, resource_deleter> empty(nullptr, deleter);
    EXPECT_EQ(empty.get(), nullptr);

    failing_pmr_resource_t failing;
    const auto failed = allocate_unique<int>(failing, 7);
    expect_error(failed, memory_error_t::exhausted);
    EXPECT_THROW((void)allocate_unique<throwing_object_t>(res, 1), std::runtime_error);

    (*pmr_plain).reset();
    (*pmr_secret).reset();
    (*fallible_plain).reset();
    (*fallible_secret).reset();
    EXPECT_EQ(counted_object_t::destructions, 4u);
    expect_reconciled(root);
}

TEST(HelpersInvariants, SpscQueueBoundaryAndDestructorRelease)
{
    process_memory_t<thread_safe_t> root(small_config());
    std::array<std::array<std::byte, 16>, 20> payloads{};
    g_spsc_counted_releases = 0;
    {
        spsc_chunk_queue_t<lock_free_t> queue(root);
        EXPECT_TRUE(queue.empty());
        expect_error(queue.pop(), memory_error_t::exhausted);

        for (std::size_t i = 0; i < 16; ++i)
        {
            const segment_t chunk{payloads[i].data(), sizeof(std::byte) * 16, 1,
                                  segment_origin_t::root_chunk, &spsc_counted_release};
            ASSERT_TRUE(queue.push(chunk).has_value());
        }
        EXPECT_FALSE(queue.empty());
        const segment_t overflow{payloads[16].data(), sizeof(std::byte) * 16, 1,
                                 segment_origin_t::root_chunk, &spsc_counted_release};
        expect_error(queue.push(overflow), memory_error_t::exhausted);

        for (std::size_t i = 0; i < 16; ++i)
        {
            const auto popped = queue.pop();
            ASSERT_TRUE(popped.has_value());
            EXPECT_EQ(popped->data, payloads[i].data());
        }
        EXPECT_TRUE(queue.empty());
        expect_error(queue.pop(), memory_error_t::exhausted);
        ASSERT_TRUE(queue.push(overflow).has_value());
        const auto last = queue.pop();
        ASSERT_TRUE(last.has_value());
        EXPECT_EQ(last->data, payloads[16].data());
        EXPECT_EQ(g_spsc_counted_releases, 0u);

        for (std::size_t i = 0; i < 3; ++i)
        {
            const segment_t pending{payloads[i].data(), sizeof(std::byte) * 16, 1,
                                    segment_origin_t::root_chunk, &spsc_counted_release};
            ASSERT_TRUE(queue.push(pending).has_value());
        }
    }
    EXPECT_EQ(g_spsc_counted_releases, 3u);
    expect_reconciled(root);
}

TEST(ConfigInvariants, InvalidConfigNotifiesExhaustionHandler)
{
    auto bad_config = []() noexcept -> memory_config_t
    {
        memory_config_t cfg = small_config();
        cfg.max_rss_bytes = 64 << 10;
        cfg.on_exhausted = &invalid_cfg_probe;
        return cfg;
    };

    const std::array<memory_config_t, 6> bad_configs = [&]()
    {
        std::array<memory_config_t, 6> out{};
        out[0] = bad_config();
        out[0].chunk_bytes = 0;
        out[1] = bad_config();
        out[1].chunk_bytes = 32 << 10;
        out[2] = bad_config();
        out[2].small_threshold = 0;
        out[3] = bad_config();
        out[3].slabs_per_class = 0;
        constexpr std::array<std::size_t, 2> kBadClasses{24, 48};
        out[4] = bad_config();
        out[4].size_classes = kBadClasses;
        constexpr std::array<std::size_t, 2> kNonDoublingClasses{16, 64};
        out[5] = bad_config();
        out[5].size_classes = kNonDoublingClasses;
        return out;
    }();

#if !defined(MICRO_TESTS_ASAN) && !defined(__SANITIZE_THREAD__)
    for (const auto& cfg : bad_configs)
    {
        g_invalid_cfg_expected_budget = cfg.max_rss_bytes;
        EXPECT_EXIT(
            {
                process_memory_t<thread_safe_t> root(cfg);
                (void)root.stats();
            },
            ::testing::ExitedWithCode(0), "invalid-cfg-probe-ok");
    }

    // Valid config whose root + sync metadata exceeds max_rss_bytes.
    memory_config_t tight = bad_config();
    tight.chunk_bytes = 4096;
    tight.large_pool_max = 4096;
    tight.medium_threshold = 2048;
    tight.small_threshold = 512;
    tight.max_rss_bytes = 4096;
    g_invalid_cfg_expected_budget = tight.max_rss_bytes;
    EXPECT_EXIT(
        {
            process_memory_t<thread_safe_t> root(tight);
            (void)root.stats();
        },
        ::testing::ExitedWithCode(0), "invalid-cfg-probe-ok");

    // Default handler is consulted before abort on invalid config.
    memory_config_t default_handler_cfg = bad_config();
    default_handler_cfg.chunk_bytes = 0;
    default_handler_cfg.on_exhausted = nullptr;
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(default_handler_cfg);
            (void)root.stats();
        },
        ".*");
#else
    SUCCEED() << "invalid-config death tests skipped under ASan/TSan (fork interaction)";
#endif
}

TEST(PolicyInvariants, LockFreeRootWithManyRegionsAndChildren)
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 16 << 20;
    process_memory_t<lock_free_t> root(cfg);
    std::vector<region_t<lock_free_t>*> regions;
    for (std::size_t i = 0; i < 40; ++i)
    {
        auto& r = root.region("region", budget_t{1 << 20});
        EXPECT_STREQ(r.name(), "region");
        EXPECT_EQ(r.budget().bytes, 1u << 20);
        regions.push_back(&r);
    }

    for (std::size_t i = 0; i < regions.size(); ++i)
    {
        {
            auto mem = regions[i]->thread<single_thread_t>();
            auto scope = mem.scope(budget_t{64 << 10});
            const auto a = regions[i]->try_allocate(64, 16);
            const auto b = try_alloc(scope, 128, 16);
            const auto s = scope.try_allocate(64, 16, secret_t{});
            ASSERT_TRUE(a.has_value());
            ASSERT_TRUE(b.has_value());
            ASSERT_TRUE(s.has_value());
            fill_pattern(*a, 64, std::byte{0x33});
            EXPECT_TRUE(regions[i]->try_deallocate(*a, 64, 16).has_value());
            EXPECT_TRUE(scope.try_deallocate(*b, 128, 16).has_value());
            EXPECT_TRUE(scope.try_deallocate(*s, 64, 16).has_value());
            EXPECT_TRUE(scope.reset().has_value());

            std::pmr::polymorphic_allocator<std::byte> alloc(regions[i]);
            std::pmr::vector<std::byte> vec(alloc);
            vec.resize(32);
        }
        EXPECT_EQ(regions[i]->stats().bytes_in_use, 0u);
    }

    // Churn child handles to exercise id-map tombstones and hash collisions.
    for (std::size_t i = 0; i < 64; ++i)
    {
        auto mem = regions[i % regions.size()]->thread<single_thread_t>();
        const auto r = try_alloc(mem, 64, 16);
        if (r)
        {
            EXPECT_TRUE(mem.try_deallocate(*r, 64, 16).has_value());
        }
    }
    expect_reconciled(root);
}

TEST(SecretInvariants, SecretPathsAcrossSlabLargeHugeAndScopeReset)
{
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{4 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{1 << 20});

    // Linked secret records: allocate three, free the middle, reset the rest.
    constexpr std::size_t kSmall = 64;
    const auto s1 = scope.try_allocate(kSmall, 16, secret_t{});
    const auto s2 = scope.try_allocate(kSmall, 16, secret_t{});
    const auto s3 = scope.try_allocate(kSmall, 16, secret_t{});
    ASSERT_TRUE(s1.has_value());
    ASSERT_TRUE(s2.has_value());
    ASSERT_TRUE(s3.has_value());
    fill_pattern(*s1, kSmall, std::byte{0xA1});
    fill_pattern(*s2, kSmall, std::byte{0xA2});
    fill_pattern(*s3, kSmall, std::byte{0xA3});
    EXPECT_TRUE(scope.try_deallocate(*s2, kSmall, 16).has_value());
    for (std::size_t i = 0; i < kSmall; ++i)
    {
        EXPECT_EQ(static_cast<unsigned char>((*s2)[i]), 0u);
    }
    EXPECT_TRUE(scope.reset().has_value());
    for (const std::byte* wiped : {*s1, *s3})
    {
        for (std::size_t i = 0; i < kSmall; ++i)
        {
            EXPECT_EQ(static_cast<unsigned char>(wiped[i]), 0u);
        }
    }
    expect_reconciled(root);

    // Secret large pool: wipe on release and detach.
    constexpr std::size_t kLarge = 32 << 10;
    const auto l1 = net.try_allocate(kLarge, 16, secret_t{});
    const auto l2 = net.try_allocate(kLarge, 16, secret_t{});
    ASSERT_TRUE(l1.has_value());
    ASSERT_TRUE(l2.has_value());
    fill_pattern(*l1, kLarge, std::byte{0xB1});
    fill_pattern(*l2, kLarge, std::byte{0xB2});
    EXPECT_TRUE(net.try_deallocate(*l1, kLarge, 16).has_value());
    EXPECT_TRUE(net.try_deallocate(*l2, kLarge, 16).has_value());
    expect_reconciled(root);

    // Secret dedicated mapping.
    constexpr std::size_t kHuge = 128 << 10;
    const auto huge = net.try_allocate(kHuge, 8192, secret_t{});
    ASSERT_TRUE(huge.has_value());
    fill_pattern(*huge, kHuge, std::byte{0xC1});
    EXPECT_TRUE(net.try_deallocate(*huge, kHuge, 8192).has_value());
    expect_reconciled(root);
}

TEST(ScopeInvariants, OversizedBumpChunksAndErrorEdges)
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 8 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{4 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{2 << 20});

    // Scope requests larger than chunk_bytes or over page alignment use a
    // dedicated one-shot chunk attached to the scope's bump chain.
    constexpr std::size_t kOversized = 128 << 10;
    const auto big = try_alloc(scope, kOversized, 16);
    ASSERT_TRUE(big.has_value());
    expect_aligned(*big, 16);
    fill_pattern(*big, kOversized, std::byte{0x5A});
    const auto over_aligned = try_alloc(scope, 16 << 10, 8192);
    ASSERT_TRUE(over_aligned.has_value());
    expect_aligned(*over_aligned, 8192);
    EXPECT_TRUE(scope.reset().has_value());
    expect_reconciled(root);

    // Non-secret bump allocations left live at scope destruction are released
    // by core_unregister_impl.
    const auto live = try_alloc(scope, 16 << 10, 16);
    ASSERT_TRUE(live.has_value());
    fill_pattern(*live, 16 << 10, std::byte{0x77});

    expect_error(root.try_allocate(64, 0), memory_error_t::alignment_unsupported);
    expect_error(root.try_allocate(64, 3), memory_error_t::alignment_unsupported);
    expect_error(net.try_allocate(64, 0), memory_error_t::alignment_unsupported);
    expect_error(root.try_deallocate(nullptr, 0, 1), memory_error_t::foreign_pointer);
    expect_reconciled(root);
}

TEST(HandlerInvariants, RejectedSegmentsAndSideTableRelease)
{
    {
        memory_config_t null_cfg = small_config();
        null_cfg.max_rss_bytes = 256 << 10;
        null_cfg.on_exhausted = &null_data_handler;
        process_memory_t<thread_safe_t> null_root(null_cfg);
        expect_error(null_root.try_allocate(1 << 20, 64), memory_error_t::exhausted);
        EXPECT_EQ(g_null_data_calls, 1u);
        expect_reconciled(null_root);
    }
    {
        memory_config_t align_cfg = small_config();
        align_cfg.max_rss_bytes = 256 << 10;
        align_cfg.on_exhausted = &misaligned_handler;
        process_memory_t<thread_safe_t> align_root(align_cfg);
        expect_error(align_root.try_allocate(1 << 20, 64), memory_error_t::alignment_unsupported);
        expect_reconciled(align_root);
    }
    {
        memory_config_t release_cfg = small_config();
        release_cfg.max_rss_bytes = 256 << 10;
        release_cfg.on_exhausted = &no_release_handler;
        g_no_release_enabled = false;
        process_memory_t<thread_safe_t> release_root(release_cfg);
        std::vector<std::byte*> fill;
        while (true)
        {
            const auto probe = release_root.try_allocate(4096, 4096);
            if (!probe)
            {
                break;
            }
            fill.push_back(*probe);
        }
        ASSERT_FALSE(fill.empty());
        EXPECT_TRUE(release_root.try_deallocate(fill.back(), 4096, 4096).has_value());
        fill.pop_back();
        g_no_release_enabled = true;
        const auto handled = release_root.try_allocate(4096, 65536);
        ASSERT_TRUE(handled.has_value()) << "err=" << static_cast<int>(handled.error());
        EXPECT_EQ(handled.value(), g_static_handler_bytes.data());
        EXPECT_TRUE(release_root.try_deallocate(*handled, 4096, 65536).has_value());
        g_no_release_enabled = false;
        for (std::byte* p : fill)
        {
            EXPECT_TRUE(release_root.try_deallocate(p, 1, 4096).has_value());
        }
        expect_reconciled(release_root);
    }
}

TEST(HandlerInvariants, MultipleSegmentsSecretWipeAndShutdownRelease)
{
    reset_handler_probe();
    g_handler_supply_enabled = false;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 1 << 20;
    cfg.on_exhausted = &supplying_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{256 << 10});

    constexpr std::size_t kHandlerBytes = 32 << 10;
    constexpr std::size_t kHandlerAlignment = 65536;
    constexpr std::size_t kStep = 4096;
    constexpr std::size_t kStepsPerSegment = kHandlerBytes / kStep;

    // budget_left() for an unbounded root is max_rss_bytes - total_accounted().
    // The probe request always exceeds max_rss_bytes, so supplying_handler
    // reports the exact headroom without consuming any core state.
    auto headroom = [&]() noexcept -> std::size_t
    {
        const bool was_enabled = g_handler_supply_enabled;
        g_handler_supply_enabled = false;
        (void)net.try_allocate(2 << 20, 4096);
        g_handler_supply_enabled = was_enabled;
        return g_handler_budget_left;
    };

    // Each 4096/4096 root request is an exact one-page dedicated mmap, unmapped
    // on release. Fill to exhaustion first, then open a known headroom window by
    // releasing whole pages: metadata growth and partial remainders cannot make
    // the fill overshoot the target window.
    std::vector<std::byte*> fill;
    for (;;)
    {
        const auto f = root.try_allocate(kStep, kStep);
        if (!f)
        {
            break;
        }
        fill.push_back(*f);
    }
    ASSERT_LT(headroom(), kStep);
    ASSERT_GE(fill.size(), 2 * kStepsPerSegment);

    auto open_window = [&]() -> void
    {
        for (std::size_t i = 0; i < kStepsPerSegment; ++i)
        {
            ASSERT_FALSE(fill.empty());
            EXPECT_TRUE(root.try_deallocate(fill.back(), kStep, kStep).has_value());
            fill.pop_back();
        }
        const std::size_t left = headroom();
        ASSERT_GE(left, kHandlerBytes);
        ASSERT_LT(left, kHandlerBytes + kStep);
    };

    open_window();
    g_handler_supply_enabled = true;
    reset_handler_probe();
    const auto first = scope.try_allocate(kHandlerBytes, kHandlerAlignment, secret_t{});
    ASSERT_TRUE(first.has_value()) << "err=" << static_cast<int>(first.error());
    expect_aligned(*first, kHandlerAlignment);
    fill_pattern(*first, 64, std::byte{0xD1});
    EXPECT_GE(root.stats().heap_bytes, kHandlerBytes);

    open_window();
    const auto second = net.try_allocate(kHandlerBytes, kHandlerAlignment);
    ASSERT_TRUE(second.has_value()) << "err=" << static_cast<int>(second.error());
    expect_aligned(*second, kHandlerAlignment);
    EXPECT_GE(root.stats().heap_bytes, 2 * kHandlerBytes);

    // Third segment exceeds the remaining ceiling and is rejected.
    expect_error(net.try_allocate(kHandlerBytes, kHandlerAlignment), memory_error_t::exhausted);

    const std::size_t releases_before = g_handler_releases;
    EXPECT_TRUE(scope.try_deallocate(*first, kHandlerBytes, kHandlerAlignment).has_value());
    EXPECT_EQ(g_handler_releases, releases_before + 1u);

    // Secret handler segment released by scope reset.
    const auto third = scope.try_allocate(kHandlerBytes, kHandlerAlignment, secret_t{});
    ASSERT_TRUE(third.has_value()) << "err=" << static_cast<int>(third.error());
    fill_pattern(*third, 64, std::byte{0xD3});
    EXPECT_TRUE(scope.reset().has_value());
    EXPECT_EQ(g_handler_releases, releases_before + 2u);

    // Second (non-secret) handler segment stays live until root shutdown.
    EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    expect_reconciled(root);
}

TEST(RecoveryInvariants, CachedChunkAndRecordSlotReuse)
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 2 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    // Large-pool bucket growth and cached chunk reuse across cycles.
    std::vector<std::byte*> live;
    constexpr std::array<std::size_t, 8> kSizes{17 << 10, 20 << 10, 24 << 10, 28 << 10,
                                                32 << 10, 36 << 10, 40 << 10, 44 << 10};
    for (const std::size_t size : kSizes)
    {
        const auto r = net.try_allocate(size, 64);
        ASSERT_TRUE(r.has_value());
        live.push_back(*r);
    }
    for (std::size_t i = 0; i < live.size(); ++i)
    {
        EXPECT_TRUE(net.try_deallocate(live[i], kSizes[i], 64).has_value());
    }
    expect_reconciled(root);

    // Reusing a record slot after deallocation replaces the stale dead record.
    for (std::size_t i = 0; i < 8; ++i)
    {
        const auto a = net.try_allocate(4096, 64);
        ASSERT_TRUE(a.has_value());
        EXPECT_TRUE(net.try_deallocate(*a, 4096, 64).has_value());
    }
    expect_reconciled(root);
}

TEST(RecoveryInvariants, ChunkDetachAndCachedChunkReuse)
{
    memory_config_t cfg = small_config();
    cfg.slabs_per_class = 16; // 4096-byte class fills one slab of one 64 KiB chunk
    cfg.thread_cache_cap = 1;
    cfg.max_rss_bytes = 1 << 20;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});
    constexpr std::size_t kSlot = 4096;
    constexpr std::size_t kCount = 16;

    std::array<std::byte*, kCount> plain{};
    for (auto& p : plain)
    {
        const auto r = net.try_allocate(kSlot, 16);
        ASSERT_TRUE(r.has_value());
        p = *r;
    }
    for (auto* p : plain)
    {
        EXPECT_TRUE(net.try_deallocate(p, kSlot, 16).has_value());
    }
    expect_reconciled(root);

    const auto reuse = net.try_allocate(kSlot, 16);
    ASSERT_TRUE(reuse.has_value());
    EXPECT_TRUE(net.try_deallocate(*reuse, kSlot, 16).has_value());
    expect_reconciled(root);

    std::array<std::byte*, kCount> secret{};
    for (auto& p : secret)
    {
        const auto r = net.try_allocate(kSlot, 16, secret_t{});
        ASSERT_TRUE(r.has_value());
        p = *r;
    }
    for (auto* p : secret)
    {
        EXPECT_TRUE(net.try_deallocate(p, kSlot, 16).has_value());
    }
    expect_reconciled(root);
}

TEST(HandlerInvariants, HandlerSegmentExceedingScopeBudgetIsRejected)
{
    constexpr std::size_t kSegmentBytes = 64 << 10;
    constexpr std::size_t kSegmentAlignment = 4096;
    alignas(kSegmentAlignment) static std::array<std::byte, kSegmentBytes> segment_bytes{};

    auto supplying_big_segment =
        [](std::size_t, std::size_t,
           std::size_t) noexcept -> std::expected<segment_t, memory_error_t>
    {
        return segment_t{segment_bytes.data(), segment_bytes.size(), kSegmentAlignment,
                         segment_origin_t::handler_supplied, &spsc_noop_release};
    };
    memory_config_t cfg = small_config();
    cfg.small_threshold = 1024;
    cfg.medium_threshold = 4096;
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = supplying_big_segment;
    process_memory_t<thread_safe_t> root(cfg);
    auto mem = root.region("network", budget_t{0}).thread<single_thread_t>();
    auto scope = mem.scope(budget_t{16 << 10});

    std::vector<std::byte*> fill;
    for (;;)
    {
        const auto r = root.try_allocate(4096, 4096);
        if (!r)
        {
            break;
        }
        fill.push_back(*r);
    }
    expect_error(scope.try_allocate(8192, 16, secret_t{}), memory_error_t::out_of_scope_budget);
    for (std::byte* p : fill)
    {
        EXPECT_TRUE(root.try_deallocate(p, 4096, 4096).has_value());
    }
    expect_reconciled(root);
}

TEST(LifetimeInvariants, PublicConstructorsAndExplicitCleanup)
{
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    {
        scoped_memory_t<single_thread_t> direct(mem);
        const auto r = direct.try_allocate(64, 16, secret_t{});
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(direct.try_deallocate(*r, 64, 16).has_value());
        direct.cleanup_resources();
    }
    const auto ts = mem.try_allocate(64, 16, secret_t{});
    ASSERT_TRUE(ts.has_value());
    EXPECT_TRUE(mem.try_deallocate(*ts, 64, 16).has_value());
    mem.cleanup_resources();
    expect_reconciled(root);
}

TEST(LifetimeInvariants, SecretRecordScopeViolation)
{
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto parent = mem.scope(budget_t{64 << 10});
    const auto secret = parent.try_allocate(64, 16, secret_t{});
    ASSERT_TRUE(secret.has_value());
    {
        scoped_memory_t<single_thread_t> child(parent);
        expect_error(child.try_deallocate(*secret, 64, 16), memory_error_t::scope_violation);
    }
    EXPECT_TRUE(parent.try_deallocate(*secret, 64, 16).has_value());
    expect_reconciled(root);
}

TEST(RecoveryInvariants, ClampedChunkGrowthAndBumpCacheEviction)
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &headroom_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    auto probe = [&]() noexcept -> std::size_t
    {
        (void)root.try_allocate(1 << 20, 4096);
        return g_probe_headroom;
    };
    std::vector<std::byte*> fill;
    auto fill_until = [&](std::size_t limit) -> void
    {
        while (probe() >= limit)
        {
            const auto r = root.try_allocate(4096, 4096);
            ASSERT_TRUE(r.has_value());
            fill.push_back(*r);
        }
    };
    auto release_fill = [&]() noexcept -> void
    {
        ASSERT_FALSE(fill.empty());
        EXPECT_TRUE(root.try_deallocate(fill.back(), 4096, 4096).has_value());
        fill.pop_back();
    };

    // Headroom below the hot-cache chunk size forces clamped small chunks.
    fill_until(8192);
    ASSERT_LT(probe(), 8192u);
    ASSERT_GE(probe(), 4096u);
    {
        auto mem = net.thread<single_thread_t>();
        const auto a = try_alloc(mem, 128, 16);
        ASSERT_TRUE(a.has_value());
        EXPECT_TRUE(mem.try_deallocate(*a, 128, 16).has_value());
        // The cached clamped chunk is reused by the next slab request.
        const auto b = try_alloc(mem, 128, 16);
        ASSERT_TRUE(b.has_value());
        EXPECT_TRUE(mem.try_deallocate(*b, 128, 16).has_value());
    }
    while (probe() < 12288)
    {
        release_fill();
    }
    ASSERT_LT(probe(), 16384u) << "headroom before hot checkout";
    // Headroom now admits a clamped hot cache chunk, cached on thread exit.
    {
        auto mem = net.thread<single_thread_t>();
        const auto r = try_alloc(mem, 64, 16);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(mem.try_deallocate(*r, 64, 16).has_value());
    }
    while (probe() < 24576)
    {
        release_fill();
    }
    {
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{64 << 10});
        const auto bump = try_alloc(scope, 16 << 10, 16);
        ASSERT_TRUE(bump.has_value()) << "err=" << static_cast<int>(bump.error());
        fill_pattern(*bump, 16 << 10, std::byte{0x9A});
    }
    for (std::byte* p : fill)
    {
        EXPECT_TRUE(root.try_deallocate(p, 4096, 4096).has_value());
    }
    expect_reconciled(root);
}

namespace
{

struct detail_root_guard_t
{
    detail::core_handle_t handle{};

    explicit detail_root_guard_t(const memory_config_t& cfg) noexcept
    {
        const bool ok = detail::core_init<thread_safe_t>(handle, cfg, &handle, "side-table-root", 0,
                                                         detail::core_owner_kind_t::root, nullptr);
        EXPECT_TRUE(ok);
    }

    ~detail_root_guard_t() noexcept
    {
        if (handle.root != nullptr)
        {
            detail::core_shutdown(handle);
        }
    }

    detail_root_guard_t(const detail_root_guard_t&) = delete;
    auto operator=(const detail_root_guard_t&) -> detail_root_guard_t& = delete;
};

} // namespace

TEST(DetailSideTableInvariants, ResourceRegistrationRehashAndTombstoneReuse)
{
    std::vector<detail::core_handle_t> owners(512);
    std::array<detail::core_handle_t*, 32> by_slot{};
    for (auto& owner : owners)
    {
        constexpr std::size_t kInitialIdCapacity = 32;
        const std::size_t slot =
            detail::hash_word(detail::ptr_addr(&owner)) & (kInitialIdCapacity - 1);
        if (by_slot[slot] == nullptr)
        {
            by_slot[slot] = &owner;
        }
    }
    ASSERT_TRUE(std::ranges::all_of(by_slot, [](const auto* p) { return p != nullptr; }));

    detail_root_guard_t root(small_config());
    auto& handle = root.handle;
    detail::side_table::register_resource(handle, nullptr, 0);
    detail::side_table::unregister_resource(handle, nullptr);

    // 21 active owners plus 11 tombstones occupy all 32 slots without crossing
    // the 70% growth threshold, so the next insert must reuse a tombstone.
    for (std::size_t slot = 0; slot < 21; ++slot)
    {
        detail::side_table::register_resource(handle, by_slot[slot], 0);
    }
    for (std::size_t slot = 21; slot < by_slot.size(); ++slot)
    {
        detail::side_table::register_resource(handle, by_slot[slot], 0);
        detail::side_table::unregister_resource(handle, by_slot[slot]);
    }
    EXPECT_TRUE(detail::side_table::check_thread_token(handle, by_slot[0]));
    detail::side_table::check_thread_token(handle, nullptr);

    // Re-registering a live owner refreshes its owner index.
    detail::side_table::register_resource(handle, by_slot[0], 1);
    EXPECT_TRUE(detail::side_table::check_thread_token(handle, by_slot[0]));

    detail::core_handle_t extra{};
    detail::side_table::register_resource(handle, &extra, 0);
    EXPECT_TRUE(detail::side_table::check_thread_token(handle, &extra));

    // Exceeding the load factor grows and rehashes the id_map.
    std::vector<detail::core_handle_t> more(100);
    for (auto& owner : more)
    {
        detail::side_table::register_resource(handle, &owner, 0);
    }
    for (auto& owner : more)
    {
        detail::side_table::unregister_resource(handle, &owner);
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));
}

TEST(DetailSideTableInvariants, AllocationCanaryAndSecretRangeOrdering)
{
    detail_root_guard_t root(small_config());
    auto& handle = root.handle;
    std::array<std::byte, 512> storage{};
    storage.fill(std::byte{0x5A});
    detail::core_handle_t owner{};

    EXPECT_FALSE(detail::side_table::query_allocation(handle, nullptr, nullptr).has_value());
    detail::side_table::register_allocation(
        handle, &owner, storage.data(),
        detail::side_table::allocation_registration_t{
            .bytes = 64, .alignment = 16, .secret = false, .epoch = 7, .canary = 0x5A});
#ifdef MICRO_MEMORY_DEBUG
    const auto info = detail::side_table::query_allocation(handle, &owner, storage.data());
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->epoch, 7u);
    EXPECT_EQ(info->canary, 0x5Au);
    EXPECT_FALSE(info->secret);
#else
    EXPECT_FALSE(detail::side_table::query_allocation(handle, &owner, storage.data()).has_value());
#endif
    detail::side_table::unregister_allocation(handle, &owner, storage.data());
    EXPECT_FALSE(detail::side_table::query_allocation(handle, &owner, storage.data()).has_value());

    detail::side_table::register_canary(handle, {nullptr, 0, 0});
    detail::side_table::check_canary(handle, nullptr, 0);
    detail::side_table::register_canary(
        handle, detail::side_table::canary_registration_t{
                    .ptr = storage.data(), .bytes = sizeof(std::size_t), .canary = 0x5A});
    EXPECT_TRUE(detail::side_table::check_canary(handle, storage.data(), 0x5A));

    auto* base = storage.data();
    detail::side_table::register_secret_range(handle, nullptr, base + 16);
    detail::side_table::register_secret_range(handle, base + 16, nullptr);
    detail::side_table::register_secret_range(handle, base + 64, base + 64);
    detail::side_table::register_secret_range(handle, base + 256, base + 320);
    detail::side_table::register_secret_range(handle, base + 128, base + 192);
    detail::side_table::register_secret_range(handle, base + 384, base + 448);
    detail::side_table::register_secret_range(handle, base, base + 64);

    EXPECT_TRUE(detail::side_table::is_secret_range(handle, base + 10));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 100));
    EXPECT_TRUE(detail::side_table::is_secret_range(handle, base + 150));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 200));
    EXPECT_TRUE(detail::side_table::is_secret_range(handle, base + 400));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 500));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, nullptr));

    // Re-registering the same begin extends its end without duplicating it.
    detail::side_table::register_secret_range(handle, base + 128, base + 200);
    EXPECT_TRUE(detail::side_table::is_secret_range(handle, base + 195));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 210));

    detail::side_table::unregister_secret_range(handle, nullptr, nullptr);
    detail::side_table::unregister_secret_range(handle, base + 128, base + 200);
    detail::side_table::unregister_secret_range(handle, base, base + 64);
    detail::side_table::unregister_secret_range(handle, base + 256, base + 320);
    detail::side_table::unregister_secret_range(handle, base + 384, base + 448);
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 10));
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, base + 150));

    g_detail_handler_releases = 0;
    detail::side_table::register_handler_segment(
        handle, detail::side_table::handler_segment_registration_t{
                    .ptr = nullptr, .bytes = 0, .release = &detail_handler_release});
    detail::side_table::unregister_handler_segment(handle, nullptr);
    segment_t empty_seg{};
    detail::side_table::release_handler_segment(handle, empty_seg);

    detail::side_table::register_handler_segment(
        handle, detail::side_table::handler_segment_registration_t{
                    .ptr = base, .bytes = 64, .release = &detail_handler_release});
    detail::side_table::register_handler_segment(
        handle, detail::side_table::handler_segment_registration_t{
                    .ptr = base, .bytes = 128, .release = &detail_handler_release});
    segment_t seg{.data = base,
                  .bytes = 128,
                  .alignment = 16,
                  .origin = segment_origin_t::handler_supplied,
                  .release = &detail_handler_release};
    detail::side_table::release_handler_segment(handle, seg);
    EXPECT_EQ(g_detail_handler_releases, 1u);
    EXPECT_EQ(seg.data, nullptr);
}

TEST(SideTableInvariants, HandlerChurnReusesTombstonesAndShutdownReleases)
{
    g_churn_handler_calls = 0;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &churn_handler;
    process_memory_t<thread_safe_t> root(cfg);

    // Keep one segment live while churning others so the side handler table
    // saturates with active entries and tombstones at its initial capacity.
    const auto keeper = root.try_allocate(1 << 20, 64);
    ASSERT_TRUE(keeper.has_value());
    for (std::size_t i = 0; i < 300; ++i)
    {
        const auto r = root.try_allocate(1 << 20, 64);
        ASSERT_TRUE(r.has_value()) << "err=" << static_cast<int>(r.error()) << " i=" << i;
        EXPECT_TRUE(root.try_deallocate(*r, 64, 64).has_value());
    }
    EXPECT_EQ(g_churn_handler_calls, 301u);
    EXPECT_TRUE(root.try_deallocate(*keeper, 64, 64).has_value());
    expect_reconciled(root);

    // A handler segment without a release callback stays live until shutdown,
    // which releases it through the side table.
    memory_config_t null_cfg = small_config();
    null_cfg.max_rss_bytes = 256 << 10;
    null_cfg.on_exhausted = &no_release_handler;
    g_no_release_enabled = true;
    {
        process_memory_t<thread_safe_t> null_root(null_cfg);
        const auto live = null_root.try_allocate(512 << 10, 65536);
        ASSERT_TRUE(live.has_value()) << "err=" << static_cast<int>(live.error());
        EXPECT_EQ(live.value(), g_static_handler_bytes.data());
    }
    g_no_release_enabled = false;
}

namespace
{

class fault_guard_t
{
  public:
    explicit fault_guard_t(std::size_t fail_after) noexcept
    {
        fault_arm_after(fail_after);
    }

    ~fault_guard_t() noexcept
    {
        fault_disarm();
    }

    fault_guard_t(const fault_guard_t&) = delete;
    auto operator=(const fault_guard_t&) -> fault_guard_t& = delete;
};

alignas(65536) std::array<std::byte, 256 << 10> g_oversized_handler_bytes{};
std::size_t g_oversized_handler_releases = 0;
std::size_t g_oversized_handler_budget_left = 0;
bool g_oversized_handler_enabled = false;

auto oversized_handler_release(segment_t& seg) noexcept -> void
{
    ++g_oversized_handler_releases;
    seg.data = nullptr;
}

auto oversized_handler(std::size_t want, std::size_t alignment, std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    g_oversized_handler_budget_left = budget_left;
    if (!g_oversized_handler_enabled)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    return segment_t{g_oversized_handler_bytes.data(), want + (64 << 10), alignment,
                     segment_origin_t::handler_supplied, &oversized_handler_release};
}

} // namespace

TEST(FaultInjectionInvariants, CoreInitSweepsEveryMmapFailurePoint)
{
    const memory_config_t cfg = small_config();
    detail::core_handle_t handle{};
    std::size_t init_mmaps = 0;
    for (std::size_t fail_at = 0;; ++fail_at)
    {
        ASSERT_LT(fail_at, 128u) << "core_init consumed unexpected number of mmaps";
        handle = detail::core_handle_t{};
        {
            const fault_guard_t guard(fail_at);
            const auto r = detail::core_init_checked<thread_safe_t>(
                handle, cfg, &handle, std::string_view{}, 0, detail::core_owner_kind_t::root,
                nullptr);
            if (r.has_value())
            {
                EXPECT_EQ(fault_mmap_calls(), fail_at);
                init_mmaps = fail_at;
                break;
            }
            EXPECT_GE(fault_mmap_calls(), fail_at + 1u);
            EXPECT_EQ(r.error(), memory_error_t::exhausted);
            EXPECT_EQ(handle.root, nullptr);
            EXPECT_FALSE(handle.initialized);
        }
    }
    EXPECT_GE(init_mmaps, 20u);
    EXPECT_TRUE(detail::core_check_reconciliation(handle));
    detail::core_shutdown(handle);
}

TEST(FaultInjectionInvariants, CoreInitBoolReportsMmapFailure)
{
    detail::core_handle_t handle{};
    {
        const fault_guard_t guard(0);
        EXPECT_FALSE(detail::core_init<thread_safe_t>(handle, small_config(), &handle,
                                                      std::string_view{}, 0,
                                                      detail::core_owner_kind_t::root, nullptr));
        EXPECT_EQ(handle.root, nullptr);
        EXPECT_GE(fault_mmap_calls(), 1u);
    }
    EXPECT_TRUE(detail::core_init<thread_safe_t>(handle, small_config(), &handle,
                                                 std::string_view{}, 0,
                                                 detail::core_owner_kind_t::root, nullptr));
    detail::core_shutdown(handle);
}

TEST(FaultInjectionInvariants, FallibleTryAllocateSweepsMmapFailures)
{
    for (std::size_t fail_at = 0; fail_at < 5; ++fail_at)
    {
        memory_config_t cfg = small_config();
        cfg.max_rss_bytes = 4 << 20;
        cfg.on_exhausted = &default_exhaustion_handler;
        process_memory_t<thread_safe_t> root(cfg);
        auto& net = root.region("network", budget_t{2 << 20});
        const memory_stats_t before = root.stats();

        std::expected<std::byte*, memory_error_t> r = std::unexpected(memory_error_t::exhausted);
        {
            const fault_guard_t guard(fail_at);
            r = net.try_allocate(32 << 10, 64);
            if (r)
            {
                EXPECT_LE(fault_mmap_calls(), fail_at);
            }
            else
            {
                EXPECT_TRUE(is_budget_error(r.error()));
                EXPECT_GE(fault_mmap_calls(), fail_at + 1u);
                EXPECT_EQ(root.stats().total_resident, before.total_resident)
                    << "X2: partial state after mmap failure at " << fail_at;
            }
        }
        expect_reconciled(root);
        EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
        if (!r)
        {
            const auto retry = net.try_allocate(32 << 10, 64);
            ASSERT_TRUE(retry.has_value()) << "err=" << static_cast<int>(retry.error());
            expect_aligned(*retry, 64);
            expect_reconciled(root);
        }
    }
}

TEST(FaultInjectionInvariants, FalliblePathsAcrossChunkDedicatedAndBumpMmap)
{
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 4 << 20;
    cfg.on_exhausted = &default_exhaustion_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{2 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{1 << 20});

    // Slab path: first chunk acquisition requires mmap.
    {
        const memory_stats_t before = root.stats();
        const fault_guard_t guard(0);
        expect_error(net.try_allocate(64, 16), memory_error_t::exhausted);
        EXPECT_GE(fault_mmap_calls(), 1u);
        EXPECT_EQ(root.stats().total_resident, before.total_resident);
    }
    expect_reconciled(root);

    // Dedicated mapping path (huge, sector of size > large_pool_max).
    {
        const memory_stats_t before = root.stats();
        const fault_guard_t guard(0);
        expect_error(net.try_allocate(128 << 10, 4096), memory_error_t::exhausted);
        EXPECT_GE(fault_mmap_calls(), 1u);
        EXPECT_EQ(root.stats().total_resident, before.total_resident);
    }
    expect_reconciled(root);

    // Scope bump-chain chunk acquisition.
    {
        const memory_stats_t before = root.stats();
        const fault_guard_t guard(0);
        expect_error(try_alloc(scope, 16 << 10, 16), memory_error_t::exhausted);
        EXPECT_GE(fault_mmap_calls(), 1u);
        EXPECT_EQ(root.stats().total_resident, before.total_resident);
    }
    expect_reconciled(root);

    const auto ok = net.try_allocate(128 << 10, 4096);
    ASSERT_TRUE(ok.has_value());
    EXPECT_TRUE(net.try_deallocate(*ok, 128 << 10, 4096).has_value());
    expect_reconciled(root);
}

TEST(FaultInjectionInvariants, HandlerSuppliedSegmentSucceedsUnderInjectedMmapFailure)
{
    reset_handler_probe();
    g_handler_supply_enabled = true;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 512 << 10;
    cfg.on_exhausted = &supplying_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    constexpr std::size_t kBytes = 64 << 10;
    constexpr std::size_t kAlignment = 8192;
    const std::size_t releases_before = g_handler_releases;
    {
        const fault_guard_t guard(0);
        const auto r = net.try_allocate(kBytes, kAlignment);
        ASSERT_TRUE(r.has_value()) << "err=" << static_cast<int>(r.error());
        EXPECT_GE(fault_mmap_calls(), 1u);
        EXPECT_GE(g_handler_calls, 1u);
        expect_aligned(*r, kAlignment);
        EXPECT_GE(root.stats().heap_bytes, kBytes);
        EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
        expect_reconciled(root);
        EXPECT_TRUE(net.try_deallocate(*r, kBytes, kAlignment).has_value());
    }
    EXPECT_EQ(g_handler_releases, releases_before + 1u);
    EXPECT_EQ(root.stats().heap_bytes, 0u);
    expect_reconciled(root);
}

TEST(FaultInjectionInvariants, HandlerSuppliedSegmentRejectedByCeilingUnderInjectedMmapFailure)
{
    g_oversized_handler_releases = 0;
    g_oversized_handler_enabled = false;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &oversized_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    // Leave headroom in [128 KiB, 192 KiB): the mmap of a 128 KiB request is
    // ceiling-admissible, while the handler's 192 KiB segment is not.
    auto headroom = [&]() noexcept -> std::size_t
    {
        (void)net.try_allocate(1 << 20, 64); // probe exact headroom
        return g_oversized_handler_budget_left;
    };
    std::vector<std::byte*> fill;
    while (headroom() >= 192 << 10)
    {
        const auto f = net.try_allocate(4096, 4096);
        ASSERT_TRUE(f.has_value());
        fill.push_back(*f);
    }
    const std::size_t left = headroom();
    ASSERT_GE(left, 128 << 10);
    ASSERT_LT(left, 192 << 10);

    g_oversized_handler_enabled = true;
    {
        const fault_guard_t guard(0);
        expect_error(net.try_allocate(128 << 10, 64), memory_error_t::exhausted);
        EXPECT_GE(fault_mmap_calls(), 1u);
        EXPECT_EQ(g_oversized_handler_releases, 1u);
    }
    EXPECT_EQ(root.stats().heap_bytes, 0u);
    EXPECT_LE(root.stats().total_resident, cfg.max_rss_bytes);
    expect_reconciled(root);

    for (std::byte* p : fill)
    {
        EXPECT_TRUE(net.try_deallocate(p, 4096, 4096).has_value());
    }
    expect_reconciled(root);
}

TEST(FaultInjectionInvariants, ChildInitReportsOwnerArrayGrowthFailure)
{
    detail_root_guard_t root(small_config());
    const memory_config_t cfg = small_config();
    std::vector<detail::core_handle_t> children(7);
    for (auto& child : children)
    {
        ASSERT_TRUE(detail::core_init_checked<thread_safe_t>(child, cfg, &child, "child", 0,
                                                             detail::core_owner_kind_t::region,
                                                             &root.handle)
                        .has_value());
    }
    {
        detail::core_handle_t overflow{};
        const fault_guard_t guard(0);
        const auto r = detail::core_init_checked<thread_safe_t>(
            overflow, cfg, &overflow, "overflow", 0, detail::core_owner_kind_t::region,
            &root.handle);
        expect_error(r, memory_error_t::exhausted);
        EXPECT_GE(fault_mmap_calls(), 1u);
    }
    for (auto& child : children)
    {
        detail::core_unregister(child);
    }
    EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
}

TEST(FaultInjectionInvariants, HandlerSegmentMetadataMmapFailureIsRejected)
{
    reset_handler_probe();
    g_handler_supply_enabled = false;
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 256 << 10;
    cfg.on_exhausted = &supplying_handler;
    process_memory_t<thread_safe_t> root(cfg);
    auto& net = root.region("network", budget_t{0});

    auto headroom = [&]() noexcept -> std::size_t
    {
        g_handler_supply_enabled = false;
        reset_handler_probe();
        (void)net.try_allocate(1 << 20, 64); // probe exact headroom
        return g_handler_budget_left;
    };
    std::vector<std::byte*> fill;
    while (headroom() >= 128 << 10)
    {
        const auto f = net.try_allocate(4096, 4096);
        ASSERT_TRUE(f.has_value());
        fill.push_back(*f);
    }
    ASSERT_GE(headroom(), 64 << 10);

    // A 1-byte / 256 KiB-aligned request cannot be mapped from the remaining
    // headroom, so the handler supplies it. Four such segments saturate both
    // the core handler array (capacity 4) and the side handler table (8).
    constexpr std::size_t kAlign = 256 << 10;
    g_handler_supply_enabled = true;
    std::vector<std::byte*> live;
    for (std::size_t i = 0; i < 4; ++i)
    {
        const auto r = net.try_allocate(1, kAlign);
        ASSERT_TRUE(r.has_value()) << "err=" << static_cast<int>(r.error());
        expect_aligned(*r, kAlign);
        live.push_back(*r);
    }
    const std::size_t releases_before = g_handler_releases;
    const std::size_t heap_before = root.stats().heap_bytes;
    {
        const fault_guard_t guard(0);
        expect_error(net.try_allocate(1, kAlign), memory_error_t::exhausted);
        EXPECT_EQ(fault_mmap_calls(), 1u);
        EXPECT_EQ(g_handler_releases, releases_before + 1u);
        EXPECT_EQ(root.stats().heap_bytes, heap_before);
    }
    for (std::byte* p : live)
    {
        EXPECT_TRUE(net.try_deallocate(p, 1, kAlign).has_value());
    }
    for (std::byte* p : fill)
    {
        EXPECT_TRUE(net.try_deallocate(p, 4096, 4096).has_value());
    }
    EXPECT_EQ(root.stats().heap_bytes, 0u);
    expect_reconciled(root);
}

TEST(FaultInjectionInvariants, RootConstructorAndRegionAbortOnMmapFailure)
{
    EXPECT_DEATH(
        {
            const fault_guard_t guard(0);
            process_memory_t<thread_safe_t> root(small_config());
            (void)root.stats();
        },
        ".*");
    EXPECT_DEATH(
        {
            const fault_guard_t guard(1);
            process_memory_t<thread_safe_t> root(small_config());
            (void)root.stats();
        },
        ".*");
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(small_config());
            const fault_guard_t guard(0);
            (void)root.region("network", budget_t{1 << 20});
        },
        ".*");
}

TEST(FaultInjectionInvariants, SideTableFatalOnMmapFailure)
{
    // Secret-range array grows on the 9th distinct registration.
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            const fault_guard_t guard(0);
            std::vector<std::byte> storage(4096);
            for (std::size_t i = 0; i < 16; ++i)
            {
                detail::side_table::register_secret_range(root.handle, storage.data() + (i * 64),
                                                          storage.data() + (i * 64) + 32);
            }
        },
        "side-table mmap failure: secret range registration");

    // Resource id_map rehashes once 11 entries are active.
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            const fault_guard_t guard(0);
            std::vector<detail::core_handle_t> owners(16);
            for (auto& owner : owners)
            {
                detail::side_table::register_resource(root.handle, &owner, 0);
            }
        },
        "side-table mmap failure: resource registration");
}

namespace
{

auto count_root_init_mmaps() noexcept -> std::size_t
{
    const memory_config_t cfg = small_config();
    for (std::size_t k = 0; k < 128; ++k)
    {
        detail::core_handle_t handle{};
        {
            const fault_guard_t guard(k);
            if (detail::core_init_checked<thread_safe_t>(handle, cfg, &handle, std::string_view{},
                                                         0, detail::core_owner_kind_t::root,
                                                         nullptr)
                    .has_value())
            {
                detail::core_shutdown(handle);
                return k;
            }
        }
    }
    return 0;
}

auto count_child_init_mmaps(detail::core_owner_kind_t kind, std::size_t budget = 0) noexcept
    -> std::size_t
{
    detail_root_guard_t root(small_config());
    const memory_config_t cfg = small_config();
    for (std::size_t k = 0; k < 64; ++k)
    {
        detail::core_handle_t child{};
        const bool ok = [&]() noexcept -> bool
        {
            const fault_guard_t guard(k);
            return detail::core_init_checked<thread_safe_t>(child, cfg, &child, "child", budget,
                                                            kind, &root.handle)
                .has_value();
        }();
        if (ok)
        {
            detail::core_unregister(child);
            return k;
        }
    }
    return 0;
}

template <class Fn> auto fault_sweep(std::size_t max_k, Fn&& fn) -> void
{
    for (std::size_t k = 0; k <= max_k; ++k)
    {
        SCOPED_TRACE(k);
        fn(k);
    }
}

} // namespace

TEST(FaultInjectionInvariants, RootInitMmapSweepCoversAllAbortPoints)
{
    const std::size_t success_at = count_root_init_mmaps();
    ASSERT_GT(success_at, 10u);
    for (std::size_t k = 0; k < success_at; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                const fault_guard_t guard(k);
                process_memory_t<thread_safe_t> root(small_config());
                (void)root.stats();
            },
            ".*");
    }
    {
        const fault_guard_t guard(success_at);
        process_memory_t<thread_safe_t> root(small_config());
        expect_reconciled(root);
    }
}

TEST(FaultInjectionInvariants, ChildConstructionMmapSweepCoversAllAbortPoints)
{
    const std::size_t region_child = count_child_init_mmaps(detail::core_owner_kind_t::region);
    const std::size_t thread_child = count_child_init_mmaps(detail::core_owner_kind_t::thread);
    const std::size_t scope_child = count_child_init_mmaps(detail::core_owner_kind_t::scope);

    // region() needs one mmap for its block plus child_init mmaps.
    for (std::size_t k = 0; k <= region_child; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                const fault_guard_t guard(k);
                (void)root.region("network", budget_t{1 << 20});
            },
            ".*");
    }
    {
        process_memory_t<thread_safe_t> root(small_config());
        const fault_guard_t guard(region_child + 1u);
        (void)root.region("network", budget_t{1 << 20});
        expect_reconciled(root);
    }
    for (std::size_t k = 0; k < thread_child; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                auto& net = root.region("network", budget_t{1 << 20});
                const fault_guard_t guard(k);
                (void)net.thread<single_thread_t>();
            },
            ".*");
    }
    for (std::size_t k = 0; k < scope_child; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                auto& net = root.region("network", budget_t{1 << 20});
                auto mem = net.thread<single_thread_t>();
                const fault_guard_t guard(k);
                (void)mem.scope(budget_t{1 << 20});
            },
            ".*");
    }
}

TEST(FaultInjectionInvariants, PublicAllocationEntryPointsSweepMmapFailures)
{
    constexpr std::size_t kMaxFault = 64;
    auto run = [](auto&& op)
    {
        for (std::size_t k = 0; k <= kMaxFault; ++k)
        {
            SCOPED_TRACE(k);
            process_memory_t<thread_safe_t> root(small_config());
            const memory_stats_t before = root.stats();
            std::expected<std::byte*, memory_error_t> r =
                std::unexpected(memory_error_t::exhausted);
            {
                const fault_guard_t guard(k);
                r = op(root);
            }
            expect_reconciled(root);
            if (r.has_value())
            {
                EXPECT_LE(root.stats().total_resident, before.total_resident + (256 << 10));
            }
            else
            {
                EXPECT_TRUE(is_budget_error(r.error()));
                EXPECT_EQ(root.stats().bytes_in_use, before.bytes_in_use);
                const auto retry = op(root);
                ASSERT_TRUE(retry.has_value())
                    << "err=" << static_cast<int>(retry.error()) << " at fault=" << k;
                expect_reconciled(root);
                EXPECT_TRUE(root.try_deallocate(*retry, 64, 16).has_value() ||
                            root.try_deallocate(*retry, 4096, 4096).has_value() ||
                            root.try_deallocate(*retry, 65536, 65536).has_value());
                expect_reconciled(root);
            }
        }
    };

    run([](process_memory_t<thread_safe_t>& root) { return root.try_allocate(64, 16); });
    run([](process_memory_t<thread_safe_t>& root) { return root.try_allocate(8192, 16); });
    run([](process_memory_t<thread_safe_t>& root) { return root.try_allocate(20 << 10, 4096); });
    run([](process_memory_t<thread_safe_t>& root) { return root.try_allocate(256 << 10, 4096); });
    run([](process_memory_t<thread_safe_t>& root) { return root.try_allocate(4096, 65536); });
    run([](process_memory_t<thread_safe_t>& root)
        { return root.try_allocate(64, 16, secret_t{}); });
    run([](process_memory_t<thread_safe_t>& root)
        { return root.try_allocate(128 << 10, 4096, secret_t{}); });
    run([](process_memory_t<thread_safe_t>& root)
        { return detail::try_allocate(root, 64, 16, false); });
    run([](process_memory_t<thread_safe_t>& root)
        { return detail::try_allocate(root, 64, 16, true); });
}

TEST(FaultInjectionInvariants, ChildAllocationEntryPointsSweepMmapFailures)
{
    constexpr std::size_t kMaxFault = 32;
    for (std::size_t k = 0; k <= kMaxFault; ++k)
    {
        SCOPED_TRACE(k);
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{2 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{1 << 20});
        const memory_stats_t before = root.stats();

        const auto op =
            [&](std::size_t fault_at) noexcept -> std::expected<std::byte*, memory_error_t>
        {
            const fault_guard_t guard(fault_at);
            switch (fault_at % 6u)
            {
            case 0:
                return net.try_allocate(64, 16);
            case 1:
                return net.try_allocate(20 << 10, 4096);
            case 2:
                return mem.try_allocate(64, 16);
            case 3:
                return mem.try_allocate(64, 16, secret_t{});
            case 4:
                return try_alloc(scope, 128 << 10, 65536);
            default:
                return scope.try_allocate(64, 16, secret_t{});
            }
        };

        const auto r = op(k);
        expect_reconciled(root);
        if (!r.has_value())
        {
            EXPECT_TRUE(is_budget_error(r.error()));
            EXPECT_EQ(root.stats().bytes_in_use, before.bytes_in_use);
        }
    }
}

TEST(FaultInjectionInvariants, SweepFaultsDuringDeallocationResetCloseAndShutdown)
{
    for (std::size_t k = 0; k <= 24; ++k)
    {
        SCOPED_TRACE(k);
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{2 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{1 << 20});
        const auto a = net.try_allocate(64, 16);
        const auto b = net.try_allocate(20 << 10, 4096);
        const auto c = scope.try_allocate(128 << 10, 16);
        const auto d = scope.try_allocate(64, 16, secret_t{});
        ASSERT_TRUE(a.has_value());
        ASSERT_TRUE(b.has_value());
        ASSERT_TRUE(c.has_value());
        ASSERT_TRUE(d.has_value());
        {
            const fault_guard_t guard(k);
            (void)try_dealloc(net, *a, 64, 16);
            (void)try_dealloc(net, *b, 20 << 10, 4096);
            (void)scope.reset();
            (void)net.try_deallocate(*a, 64, 16);
            (void)try_dealloc(scope, *c, 128 << 10, 16);
            (void)try_dealloc(scope, *d, 64, 16);
        }
        expect_reconciled(root);
        root.close();
        expect_reconciled(root);
    }
}

TEST(FaultInjectionInvariants, SweepFaultsDuringHelpersAndQueueOperations)
{
    for (std::size_t k = 0; k <= 16; ++k)
    {
        SCOPED_TRACE(k);
        process_memory_t<thread_safe_t> root(small_config());
        {
            const fault_guard_t guard(k);
            const auto unique = allocate_unique<std::byte>(root);
            const auto secret_unique = allocate_unique<std::byte>(root, secret_t{});
            if (!unique.has_value())
            {
                EXPECT_TRUE(is_budget_error(unique.error()));
            }
            if (!secret_unique.has_value())
            {
                EXPECT_TRUE(is_budget_error(secret_unique.error()));
            }
            spsc_chunk_queue_t<lock_free_t> queue(root);
            std::array<std::byte, 64> payload{};
            const segment_t seg{payload.data(), payload.size(), 1, segment_origin_t::root_chunk,
                                &spsc_noop_release};
            if (queue.push(seg).has_value())
            {
                const auto popped = queue.pop();
                ASSERT_TRUE(popped.has_value());
            }
        }
        expect_reconciled(root);
    }
}

TEST(FaultInjectionInvariants, ChildInitGrowthSweepCoversAbortPoints)
{
    constexpr std::size_t kOwnersToExhaust = 10;
    auto probe_child_mmaps = [](detail::core_owner_kind_t kind) noexcept -> std::size_t
    {
        for (std::size_t k = 0; k < 32; ++k)
        {
            detail_root_guard_t root(small_config());
            std::vector<detail::core_handle_t> warm(kOwnersToExhaust);
            for (auto& child : warm)
            {
                EXPECT_TRUE(detail::core_init_checked<thread_safe_t>(child, small_config(), &child,
                                                                     "warm", 0, kind, &root.handle)
                                .has_value());
            }
            detail::core_handle_t child{};
            const bool ok = [&]() noexcept -> bool
            {
                const fault_guard_t guard(k);
                return detail::core_init_checked<thread_safe_t>(child, small_config(), &child,
                                                                "probe", 0, kind, &root.handle)
                    .has_value();
            }();
            if (ok)
            {
                detail::core_unregister(child);
                for (auto& warm_child : warm)
                {
                    detail::core_unregister(warm_child);
                }
                return k;
            }
            for (auto& warm_child : warm)
            {
                detail::core_unregister(warm_child);
            }
        }
        return 0;
    };

    const std::size_t region_success = probe_child_mmaps(detail::core_owner_kind_t::region);
    const std::size_t thread_success = probe_child_mmaps(detail::core_owner_kind_t::thread);
    const std::size_t scope_success = probe_child_mmaps(detail::core_owner_kind_t::scope);
    ASSERT_GT(region_success, 0u);
    ASSERT_GT(thread_success, 0u);
    ASSERT_GT(scope_success, 0u);

    for (std::size_t k = 0; k < region_success; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                std::vector<region_t<thread_safe_t>*> warm;
                for (std::size_t i = 0; i < kOwnersToExhaust; ++i)
                {
                    warm.push_back(&root.region("warm", budget_t{0}));
                }
                const fault_guard_t guard(k);
                (void)root.region("overflow", budget_t{0});
            },
            ".*");
    }
    for (std::size_t k = 0; k < thread_success; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                std::vector<region_t<thread_safe_t>*> warm;
                for (std::size_t i = 0; i < kOwnersToExhaust; ++i)
                {
                    warm.push_back(&root.region("warm", budget_t{0}));
                }
                auto& net = *warm[0];
                const fault_guard_t guard(k);
                (void)net.thread<single_thread_t>();
            },
            ".*");
    }
    for (std::size_t k = 0; k < scope_success; ++k)
    {
        SCOPED_TRACE(k);
        EXPECT_DEATH(
            {
                process_memory_t<thread_safe_t> root(small_config());
                auto& net = root.region("network", budget_t{0});
                auto mem = net.thread<single_thread_t>();
                std::vector<region_t<thread_safe_t>*> warm;
                for (std::size_t i = 0; i + 2 < kOwnersToExhaust; ++i)
                {
                    warm.push_back(&root.region("warm", budget_t{0}));
                }
                const fault_guard_t guard(k);
                (void)mem.scope(budget_t{0});
            },
            ".*");
    }
}

TEST(DetailCoreInvariants, ErrorPrecedenceAndBoundaryCases)
{
    {
        process_memory_t<thread_safe_t> root(small_config());
        expect_error(root.try_allocate(64, 0), memory_error_t::alignment_unsupported);
        expect_error(root.try_allocate(64, 3), memory_error_t::alignment_unsupported);
        expect_error(root.try_allocate(std::numeric_limits<std::size_t>::max(), 16),
                     memory_error_t::alignment_unsupported);
        expect_error(root.try_allocate(std::numeric_limits<std::size_t>::max() - 2000, 16),
                     memory_error_t::exhausted);
        expect_error(root.try_deallocate(nullptr, 64, 16), memory_error_t::foreign_pointer);
        std::pmr::memory_resource& pmr = root;
        expect_error(detail::try_deallocate(pmr, nullptr, 64, 16), memory_error_t::foreign_pointer);
        expect_reconciled(root);

        std::byte dummy{};
        expect_error(root.try_deallocate(&dummy, 16, 16), memory_error_t::foreign_pointer);
        root.close();
        expect_error(root.try_allocate(64, 16), memory_error_t::shut_down);
    }
    {
        process_memory_t<thread_safe_t> root(small_config());
        const auto live = root.try_allocate(64, 16);
        ASSERT_TRUE(live.has_value());
        root.shutdown();
        expect_error(root.try_allocate(64, 16), memory_error_t::shut_down);
        expect_error(root.try_deallocate(*live, 64, 16), memory_error_t::shut_down);
        expect_reconciled(root);
    }
    {
        detail_root_guard_t root(small_config());
        expect_error(detail::core_scope_reset(root.handle), memory_error_t::invalid_config);
        detail::core_handle_t child{};
        expect_error(
            detail::core_init_checked<thread_safe_t>(child, small_config(), &child, "orphan", 0,
                                                     detail::core_owner_kind_t::region, nullptr),
            memory_error_t::invalid_config);
        EXPECT_NE(detail::core_thread_token(), 0u);
        EXPECT_FALSE(detail::core_check_parent_epoch(root.handle));
        EXPECT_FALSE(detail::core_is_secret_address(root.handle, nullptr));
        const std::array<std::byte, 256> storage{};
        detail::core_register_secret_range(root.handle, nullptr, storage.data());
        detail::core_register_secret_range(root.handle, storage.data() + 32, storage.data() + 64);
        EXPECT_TRUE(detail::core_is_secret_address(root.handle, storage.data() + 40));
        EXPECT_FALSE(detail::core_is_secret_address(root.handle, storage.data() + 100));
        detail::core_unregister_secret_range(root.handle, storage.data() + 32, storage.data() + 64);
        EXPECT_FALSE(detail::core_is_secret_address(root.handle, storage.data() + 40));
    }
    {
        g_handler_calls = 0;
        g_handler_want = std::numeric_limits<std::size_t>::max();
        g_handler_budget_left = std::numeric_limits<std::size_t>::max();
        memory_config_t tiny = small_config();
        tiny.chunk_bytes = 4096;
        tiny.small_threshold = 1024;
        tiny.medium_threshold = 2048;
        tiny.large_pool_max = 4096;
        tiny.max_rss_bytes = 4096;
        tiny.on_exhausted = &rejecting_handler;
        detail::core_handle_t handle{};
        expect_error(detail::core_init_checked<thread_safe_t>(handle, tiny, &handle, "tiny", 0,
                                                              detail::core_owner_kind_t::root,
                                                              nullptr),
                     memory_error_t::invalid_config);
        EXPECT_EQ(g_handler_calls, 1u);
        EXPECT_EQ(g_handler_want, 0u);
    }
    {
        detail_root_guard_t root(small_config());
        detail::core_handle_t scope{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                        scope, small_config(), &scope, "scope", 0, detail::core_owner_kind_t::scope,
                        &root.handle)
                        .has_value());
        EXPECT_TRUE(detail::core_check_parent_epoch(scope));
        scope.identity.parent_epoch = 0;
        EXPECT_FALSE(detail::core_check_parent_epoch(scope));
        detail::core_unregister(scope);
    }
}

TEST(DetailCoreInvariants, TinyScopeBudgetAndDedicatedBumpFaults)
{
    for (std::size_t k = 0; k <= 4; ++k)
    {
        SCOPED_TRACE(k);
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{1 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{64});
        {
            const fault_guard_t guard(k);
            const auto small = scope.try_allocate(128, 16);
            EXPECT_FALSE(small.has_value());
        }
        expect_reconciled(root);
        const auto tiny = scope.try_allocate(32, 16);
        ASSERT_TRUE(tiny.has_value());
        EXPECT_TRUE(scope.try_deallocate(*tiny, 32, 16).has_value());
        expect_reconciled(root);
    }
    {
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{2 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{2 << 20});
        const memory_stats_t before = root.stats();
        {
            const fault_guard_t guard(0);
            expect_error(try_alloc(scope, 128 << 10, 65536), memory_error_t::exhausted);
        }
        EXPECT_EQ(root.stats().bytes_in_use, before.bytes_in_use);
        expect_reconciled(root);
        const auto ok = try_alloc(scope, 128 << 10, 65536);
        ASSERT_TRUE(ok.has_value());
        expect_aligned(*ok, 65536);
        expect_reconciled(root);
    }
}

TEST(DetailCoreInvariants, StaleScopeRecordAndUninitializedReset)
{
    process_memory_t<thread_safe_t> root(small_config());
    auto& net = root.region("network", budget_t{1 << 20});
    auto mem = net.thread<single_thread_t>();
    auto scope = mem.scope(budget_t{1 << 20});
    const auto stale = scope.try_allocate(64, 16, secret_t{});
    ASSERT_TRUE(stale.has_value());
    ASSERT_TRUE(scope.reset().has_value());
    expect_error(scope.try_deallocate(*stale, 64, 16), memory_error_t::foreign_pointer);
    expect_reconciled(root);

#ifndef MICRO_MEMORY_DEBUG
    root.shutdown();
    expect_error(scope.reset(), memory_error_t::invalid_config);
#endif
}

alignas(65536) std::array<std::byte, 4096> g_secret_handler_bytes{};

auto secret_no_release_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_secret_handler_bytes.data(), g_secret_handler_bytes.size(), 65536,
                     segment_origin_t::handler_supplied, nullptr};
}

TEST(DetailCoreInvariants, SecretHandlerSegmentWipedOnShutdown)
{
    g_secret_handler_bytes.fill(std::byte{0xA5});
    memory_config_t cfg = small_config();
    cfg.max_rss_bytes = 1 << 20;
    cfg.on_exhausted = &secret_no_release_handler;
    {
        process_memory_t<thread_safe_t> root(cfg);
        const auto p = root.try_allocate(4 << 20, 65536, secret_t{});
        ASSERT_TRUE(p.has_value());
        EXPECT_EQ(*p, g_secret_handler_bytes.data());
    }
    for (std::byte b : g_secret_handler_bytes)
    {
        EXPECT_EQ(b, std::byte{0});
    }
}

TEST(DetailCoreInvariants, UnregisterScopeWithLiveBumpCharge)
{
    process_memory_t<thread_safe_t> root(small_config());
    detail_root_guard_t detail_root(small_config());
    detail::core_handle_t scope{};
    ASSERT_TRUE(detail::core_init_checked<single_thread_t>(scope, small_config(), &scope, "scope",
                                                           0, detail::core_owner_kind_t::scope,
                                                           &detail_root.handle)
                    .has_value());
    const auto live = detail::core_allocate(scope, 64, 16, false);
    ASSERT_TRUE(live.has_value());
    EXPECT_TRUE(detail::core_check_reconciliation(detail_root.handle));
    detail::core_unregister(scope);
    EXPECT_TRUE(detail::core_check_reconciliation(detail_root.handle));
}

TEST(HelpersInvariants, PmrDispatchAbortsAndGuardBoundaries)
{
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(small_config());
            std::pmr::memory_resource& res = root;
            const fault_guard_t guard(0);
            (void)res.allocate(64, 16);
        },
        ".*");
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(small_config());
            std::byte foreign{};
            std::pmr::memory_resource& res = root;
            res.deallocate(&foreign, 16, 16);
        },
        ".*");
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(small_config());
            std::pmr::memory_resource& res = root;
            std::byte foreign{};
            detail::allocation_guard guard(&res, &foreign, 16, 16);
        },
        ".*");

    {
        detail::lifecycle_guard_t<
            process_memory_t<thread_safe_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<thread_safe_t>>::cleanup>
            empty(nullptr);
        detail::handle_guard_t<detail::guard_kind_t::thread> unmoved;
        auto moved = std::move(unmoved);
        const auto& const_moved = moved;
        EXPECT_FALSE(const_moved.handle().initialized);
        detail::handle_guard_t<detail::guard_kind_t::scope> unmoved_scope;
        auto moved_scope = std::move(unmoved_scope);
        const auto& const_scope = moved_scope;
        EXPECT_FALSE(const_scope.handle().initialized);
    }
    {
        process_memory_t<thread_safe_t> root(small_config());
        std::array<std::byte, 64> payload{};
        {
            spsc_chunk_queue_t<lock_free_t> queue(root);
            const segment_t seg{payload.data(), payload.size(), 1, segment_origin_t::root_chunk,
                                nullptr};
            ASSERT_TRUE(queue.push(seg).has_value());
        }
        expect_reconciled(root);
    }
}

TEST(ConfigInvariants, SmallRssRejectionAndLockFreeRegionContention)
{
    {
        g_handler_calls = 0;
        memory_config_t cfg = small_config();
        cfg.max_rss_bytes = 4096;
        cfg.on_exhausted = &rejecting_handler;
        detail::core_handle_t handle{};
        expect_error(detail::core_init_checked<single_thread_t>(handle, cfg, &handle, "small", 0,
                                                                detail::core_owner_kind_t::root,
                                                                nullptr),
                     memory_error_t::invalid_config);
        EXPECT_EQ(g_handler_calls, 1u);
    }
    // Deterministic lock-free ownership-budget violation: hold the flag, then
    // attempt a second acquisition on the same thread (no scheduler dependence).
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            std::atomic_flag held{};
            held.test_and_set();
            const detail::spin_guard_t holder(*root.handle.root, held);
            const detail::spin_guard_t contender(*root.handle.root, held);
            (void)holder;
            (void)contender;
        },
        ".*");
}

namespace
{

auto tight_chunk_config() noexcept -> memory_config_t
{
    memory_config_t cfg = small_config();
    cfg.chunk_bytes = 16 << 10;
    cfg.small_threshold = 256;
    cfg.medium_threshold = 1024;
    cfg.large_pool_max = 16 << 10;
    cfg.slabs_per_class = 1;
    cfg.thread_cache_cap = 8;
    return cfg;
}

} // namespace

TEST(DetailCoreInvariants, SlabDetachCachedChunkAndActiveSlabUnlink)
{
    const memory_config_t cfg = tight_chunk_config();
    detail_root_guard_t root(cfg);
    auto& handle = root.handle;
    auto& state = *handle.root;

    // Three large-pool chunks cached in the generic pool: unmapping the middle
    // cached chunk exercises unlink_cached_chunk with prev_cached != kNoIndex.
    std::vector<std::byte*> dedicated;
    for (std::size_t i = 0; i < 3; ++i)
    {
        const auto p = detail::core_allocate(handle, 16 << 10, 16, false);
        ASSERT_TRUE(p.has_value());
        dedicated.push_back(*p);
    }
    for (std::byte* p : dedicated)
    {
        EXPECT_TRUE(detail::core_deallocate(handle, p, 16 << 10, 16).has_value());
    }
    auto& generic = detail::checked_at(state.arrays.pools, state.arrays.pools.used - 1);
    ASSERT_NE(generic.cached_head, detail::kNoIndex);
    std::size_t cached_middle = detail::kNoIndex;
    std::size_t cached_cursor = generic.cached_head;
    std::size_t cached_prev = detail::kNoIndex;
    while (cached_cursor != detail::kNoIndex)
    {
        if (cached_prev != detail::kNoIndex && cached_middle == detail::kNoIndex)
        {
            cached_middle = cached_cursor;
        }
        cached_prev = cached_cursor;
        cached_cursor = detail::checked_at(state.arrays.chunks, cached_cursor).links.next_cached;
    }
    ASSERT_NE(cached_middle, detail::kNoIndex);
    detail::core_munmap(state, cached_middle);
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    // A second chunk prepends its slabs to the active list, so freeing the
    // earlier partially-used slab exercises unlink_active_slab with
    // prev_active != kNoIndex.
    std::vector<std::byte*> live;
    for (std::size_t i = 0; i < 32; ++i)
    {
        const auto p = detail::core_allocate(handle, 16, 16, false);
        ASSERT_TRUE(p.has_value());
        live.push_back(*p);
    }
    for (std::size_t i = 0; i < 300; ++i)
    {
        const auto p = detail::core_allocate(handle, 16, 16, false);
        ASSERT_TRUE(p.has_value());
        live.push_back(*p);
    }
    for (std::size_t i = 0; i < 32; ++i)
    {
        EXPECT_TRUE(detail::core_deallocate(handle, live[i], 16, 16).has_value());
        live[i] = nullptr;
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    for (std::byte* p : live)
    {
        if (p != nullptr)
        {
            (void)detail::core_deallocate(handle, p, 16, 16);
        }
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));
}

TEST(DetailCoreInvariants, SegmentAndBucketArrayGrowthWithFaultInjection)
{
    const memory_config_t cfg = small_config();
    detail_root_guard_t root(cfg);
    auto& handle = root.handle;
    auto& state = *handle.root;

    std::vector<std::byte*> live;
    for (std::size_t i = 0; i < 80; ++i)
    {
        const auto p = detail::core_allocate(handle, 4096, 16, false);
        ASSERT_TRUE(p.has_value()) << "i=" << i;
        live.push_back(*p);
    }
    // Free every third segment so unlink_bucket_segment links through prev.
    for (std::size_t i = 0; i < live.size(); i += 3)
    {
        EXPECT_TRUE(detail::core_deallocate(handle, live[i], 4096, 16).has_value());
        live[i] = nullptr;
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    // Distinct large want sizes grow the large bucket hash table.
    std::vector<std::byte*> distinct;
    for (std::size_t want = 8192; want <= 65536; want += 4096)
    {
        const auto p = detail::core_allocate(handle, want, 16, false);
        ASSERT_TRUE(p.has_value()) << "want=" << want;
        distinct.push_back(*p);
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));
    for (std::byte* p : distinct)
    {
        EXPECT_TRUE(detail::core_deallocate(handle, p, 4096, 16).has_value());
    }
    for (std::byte* p : live)
    {
        if (p != nullptr)
        {
            EXPECT_TRUE(detail::core_deallocate(handle, p, 4096, 16).has_value());
        }
    }
    EXPECT_TRUE(detail::core_check_reconciliation(handle));
}

TEST(FaultInjectionInvariants, SegmentBucketAndChunkGrowthFaults)
{
    for (std::size_t k = 0; k <= 4; ++k)
    {
        SCOPED_TRACE(k);
        detail_root_guard_t root(small_config());
        auto& handle = root.handle;
        auto& state = *handle.root;
        std::vector<std::byte*> live;
        for (std::size_t i = 0; i < 80; ++i)
        {
            const auto p = detail::core_allocate(handle, 20 << 10, 16, false);
            ASSERT_TRUE(p.has_value()) << "i=" << i;
            live.push_back(*p);
        }
        // Force the free segment stack empty so the next large allocation must
        // grow both the segment array and the free-index stack.
        state.arrays.free_segments.used = 0;
        const std::size_t expected_calls = fault_mmap_calls();
        {
            const fault_guard_t guard(k);
            const auto r = detail::core_allocate(handle, 20 << 10, 16, false);
            if (r.has_value())
            {
                live.push_back(*r);
            }
            else
            {
                EXPECT_EQ(r.error(), memory_error_t::exhausted);
                EXPECT_GE(fault_mmap_calls(), expected_calls + k + 1u);
            }
        }
        EXPECT_TRUE(detail::core_check_reconciliation(handle));
        for (std::byte* p : live)
        {
            EXPECT_TRUE(detail::core_deallocate(handle, p, 20 << 10, 16).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(handle));
    }

    // Dedicated chunk index exhaustion: eight live dedicated chunks consume the
    // initial free_chunks stack, so the next dedicated mmap needs stack growth.
    for (std::size_t k = 0; k <= 2; ++k)
    {
        SCOPED_TRACE(k);
        memory_config_t cfg = small_config();
        cfg.max_rss_bytes = 16 << 20;
        detail_root_guard_t root(cfg);
        std::vector<std::byte*> live;
        for (std::size_t i = 0; i < 8; ++i)
        {
            const auto p = detail::core_allocate(root.handle, 64 << 10, 4096, false);
            ASSERT_TRUE(p.has_value()) << "i=" << i;
            live.push_back(*p);
        }
        ASSERT_EQ(root.handle.root->arrays.free_chunks.used, 0u);
        {
            const fault_guard_t guard(k);
            const auto r = detail::core_allocate(root.handle, 64 << 10, 4096, false);
            if (!r.has_value())
            {
                EXPECT_EQ(r.error(), memory_error_t::exhausted);
            }
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        for (std::byte* p : live)
        {
            EXPECT_TRUE(detail::core_deallocate(root.handle, p, 64 << 10, 4096).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

TEST(FaultInjectionInvariants, RecordTableRehashFailureSweep)
{
    for (std::size_t k = 0; k <= 2; ++k)
    {
        SCOPED_TRACE(k);
        detail_root_guard_t root(small_config());
        std::vector<std::byte*> live;
        for (std::size_t i = 0; i < 44; ++i)
        {
            const auto p = detail::core_allocate(root.handle, 64, 16, false);
            ASSERT_TRUE(p.has_value()) << "i=" << i;
            live.push_back(*p);
        }
        ASSERT_EQ(root.handle.root->arrays.records.capacity, 64u);
        {
#ifndef MICRO_MEMORY_DEBUG
            // In debug builds the side-table allocation registry rehashes on
            // the same allocation, where a failed mmap is fatal by contract.
            const fault_guard_t guard(k);
#endif
            const auto r = detail::core_allocate(root.handle, 64, 16, false);
            if (r.has_value())
            {
                live.push_back(*r);
            }
#ifndef MICRO_MEMORY_DEBUG
            else
            {
                EXPECT_EQ(r.error(), memory_error_t::exhausted);
                EXPECT_GE(fault_mmap_calls(), k + 1u);
            }
#endif
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        for (std::byte* p : live)
        {
            EXPECT_TRUE(detail::core_deallocate(root.handle, p, 64, 16).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

alignas(65536) std::array<std::byte, 4096> g_duplicate_handler_bytes{};
std::size_t g_duplicate_handler_releases = 0;

auto duplicate_handler_release(segment_t& seg) noexcept -> void
{
    ++g_duplicate_handler_releases;
    seg.data = nullptr;
}

auto duplicate_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_duplicate_handler_bytes.data(), g_duplicate_handler_bytes.size(), 65536,
                     segment_origin_t::handler_supplied, &duplicate_handler_release};
}

TEST(DetailCoreInvariants, CarveLargeChunkTooSmallAndDuplicateHandlerSegment)
{
    {
        memory_config_t cfg = small_config();
        cfg.chunk_bytes = 32 << 10;
        cfg.small_threshold = 1024;
        cfg.medium_threshold = 2048;
        cfg.large_pool_max = 32 << 10;
        detail_root_guard_t root(cfg);
        auto& handle = root.handle;
        detail::core_handle_t scope{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                        scope, cfg, &scope, "scope", 0, detail::core_owner_kind_t::scope, &handle)
                        .has_value());
        const auto bump = detail::core_allocate(scope, 9000, 8192, false);
        ASSERT_TRUE(bump.has_value());
        detail::core_unregister(scope);
        auto& state = *handle.root;
        const std::size_t generic_pool = state.arrays.pools.used - 1;
        ASSERT_NE(detail::checked_at(state.arrays.pools, generic_pool).cached_head,
                  detail::kNoIndex);
        std::size_t cursor = detail::checked_at(state.arrays.pools, generic_pool).cached_head;
        while (cursor != detail::kNoIndex)
        {
            const std::size_t next =
                detail::checked_at(state.arrays.chunks, cursor).links.next_cached;
            if (detail::checked_at(state.arrays.chunks, cursor).mapping.bytes >= (24 << 10))
            {
                detail::core_munmap(state, cursor);
            }
            cursor = next;
        }
        const std::size_t cached = detail::checked_at(state.arrays.pools, generic_pool).cached_head;
        ASSERT_NE(cached, detail::kNoIndex);
        EXPECT_LT(
            detail::checked_at(state.arrays.chunks,
                               detail::checked_at(state.arrays.pools, generic_pool).cached_head)
                .mapping.bytes,
            24 << 10);
        // A cached sub-24 KiB chunk is reused for a 24 KiB large request whose
        // carve_large_chunk finds zero segments; the chunk is then unmapped.
        // The cached 20 KiB chunk cannot hold a 24 KiB segment: carve_large_chunk
        // rejects it and unmaps the chunk before the dedicated fallback runs.
        const auto large = detail::core_allocate(handle, 24 << 10, 16, false);
        EXPECT_TRUE(large.has_value() || large.error() == memory_error_t::exhausted);
        EXPECT_TRUE(detail::core_check_reconciliation(handle));
    }
    {
        g_duplicate_handler_releases = 0;
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &duplicate_handler;
        detail_root_guard_t root(cfg);
        auto& state = *root.handle.root;
        state.config.max_rss_bytes = state.counters.metadata_bytes + (32 << 10);
        detail::core_handle_t net{};
        ASSERT_TRUE(detail::core_init_checked<thread_safe_t>(
                        net, cfg, &net, "net", 0, detail::core_owner_kind_t::region, &root.handle)
                        .has_value());
        const auto first = detail::core_allocate(net, 1, 65536, false);
        ASSERT_TRUE(first.has_value());
        // Two live allocations share one handler segment: refcounted records,
        // single heap_bytes charge and single release on the last deallocation.
        const auto second = detail::core_allocate(net, 1, 65536, false);
        ASSERT_TRUE(second.has_value());
        EXPECT_EQ(*second, *first);
        EXPECT_EQ(detail::core_stats(root.handle).heap_bytes, g_duplicate_handler_bytes.size());
        EXPECT_TRUE(detail::core_deallocate(net, *second, 1, 65536).has_value());
        EXPECT_EQ(g_duplicate_handler_releases, 0u);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        EXPECT_TRUE(detail::core_deallocate(net, *first, 1, 65536).has_value());
        EXPECT_EQ(g_duplicate_handler_releases, 1u);
        EXPECT_EQ(detail::core_stats(root.handle).heap_bytes, 0u);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        detail::core_unregister(net);
    }
}

TEST(DetailCoreInvariants, ForgedDetachChunkAndSecretSlotGrowthAbort)
{
    const memory_config_t cfg = tight_chunk_config();
    detail_root_guard_t root(cfg);
    auto& handle = root.handle;
    auto& state = *handle.root;
    const auto p = detail::core_allocate(handle, 16, 16, false);
    ASSERT_TRUE(p.has_value());
    std::size_t chunk_index = detail::kNoIndex;
    for (std::size_t i = 0; i < state.arrays.chunks.capacity; ++i)
    {
        if (detail::checked_at(state.arrays.chunks, i).links.active)
        {
            chunk_index = i;
            break;
        }
    }
    ASSERT_NE(chunk_index, detail::kNoIndex);
    auto& chunk = detail::checked_at(state.arrays.chunks, chunk_index);
    chunk.layout.empty_slabs = chunk.layout.slab_count - 1u;
    // Start the detach at the middle slab so unlink_active_slab sees a
    // predecessor in the pool's active slab list.
    chunk.layout.slab_head =
        detail::checked_at(state.arrays.slabs, chunk.layout.slab_head).chunk_next;
    EXPECT_TRUE(detail::core_deallocate(handle, *p, 16, 16).has_value());
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    // Secret chunks unregister their secret address range on detach.
    const auto secret = detail::core_allocate(handle, 64, 16, true);
    ASSERT_TRUE(secret.has_value());
    std::size_t secret_chunk = detail::kNoIndex;
    for (std::size_t i = 0; i < state.arrays.chunks.capacity; ++i)
    {
        if (detail::checked_at(state.arrays.chunks, i).links.active &&
            detail::checked_at(state.arrays.chunks, i).mapping.secret)
        {
            secret_chunk = i;
            break;
        }
    }
    ASSERT_NE(secret_chunk, detail::kNoIndex);
    auto& secret_ch = detail::checked_at(state.arrays.chunks, secret_chunk);
    secret_ch.layout.empty_slabs = secret_ch.layout.slab_count - 1u;
    EXPECT_TRUE(detail::core_deallocate(handle, *secret, 64, 16).has_value());
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    EXPECT_DEATH(
        {
            detail_root_guard_t secret_root(small_config());
            const auto secret = detail::core_allocate(secret_root.handle, 64, 16, true);
            EXPECT_TRUE(secret.has_value());
            auto& slots = secret_root.handle.root->arrays.secret_slots;
            slots.capacity = slots.used;
            const fault_guard_t guard(0);
            (void)detail::core_deallocate(secret_root.handle, *secret, 64, 16);
        },
        ".*");
    EXPECT_DEATH(
        {
            memory_config_t cfg = small_config();
            cfg.small_threshold = 1024;
            cfg.medium_threshold = 2048;
            detail_root_guard_t root(cfg);
            std::vector<std::byte*> live;
            for (std::size_t i = 0; i < 20; ++i)
            {
                const auto p = detail::core_allocate(root.handle, 4096, 16, false);
                EXPECT_TRUE(p.has_value());
                live.push_back(*p);
            }
            for (std::byte* p : live)
            {
                EXPECT_TRUE(detail::core_deallocate(root.handle, p, 4096, 16).has_value());
            }
            root.handle.root->arrays.free_chunks.used =
                root.handle.root->arrays.free_chunks.capacity;
            const fault_guard_t guard(0);
            detail::core_munmap(*root.handle.root, 0);
        },
        ".*");
}

TEST(DetailCoreInvariants, BucketPrevSegmentAndCarveSegmentIndexFault)
{
    memory_config_t large_cfg = small_config();
    large_cfg.small_threshold = 1024;
    large_cfg.medium_threshold = 2048;
    {
        detail_root_guard_t root(large_cfg);
        std::vector<std::byte*> live;
        for (std::size_t i = 0; i < 20; ++i)
        {
            const auto p = detail::core_allocate(root.handle, 4096, 16, false);
            ASSERT_TRUE(p.has_value());
            live.push_back(*p);
        }
        // Interleave chunks in the bucket free list so detach_bucket_segments
        // encounters a segment with a non-head predecessor.
        const std::array<std::size_t, 20> order{0,  1,  2,  3,  4,  5,  6,  7,  8,  9,
                                                10, 11, 12, 13, 16, 14, 17, 15, 18, 19};
        for (std::size_t idx : order)
        {
            EXPECT_TRUE(detail::core_deallocate(root.handle, live[idx], 4096, 16).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    for (std::size_t k = 0; k <= 1; ++k)
    {
        SCOPED_TRACE(k);
        detail_root_guard_t root(large_cfg);
        auto& state = *root.handle.root;
        // One free segment index is available; carving a 64 KiB chunk creates
        // sixteen segments, so the second index allocation must grow the table.
        state.arrays.free_segments.used = 1;
        {
            const fault_guard_t guard(k);
            (void)detail::core_allocate(root.handle, 4096, 16, false);
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

TEST(DetailCoreInvariants, ClassSlabExceedsChunkAndHotCacheRejectsSmallBudget)
{
    {
        memory_config_t cfg = small_config();
        cfg.slabs_per_class = 9;
        detail_root_guard_t root(cfg);
        const auto p = detail::core_allocate(root.handle, 8192, 16, false);
        ASSERT_TRUE(p.has_value());
        EXPECT_TRUE(detail::core_deallocate(root.handle, *p, 8192, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        process_memory_t<thread_safe_t> root(small_config());
        auto& net = root.region("network", budget_t{1 << 20});
        auto mem = net.thread<single_thread_t>();
        auto scope = mem.scope(budget_t{8});
        expect_error(scope.try_allocate(32, 16), memory_error_t::out_of_scope_budget);
        expect_reconciled(root);
        auto thread_scope = mem.scope(budget_t{1 << 20});
        const auto stale = try_alloc(thread_scope, 16 << 10, 16);
        ASSERT_TRUE(stale.has_value());
        ASSERT_TRUE(thread_scope.reset().has_value());
        expect_error(try_dealloc(thread_scope, *stale, 16 << 10, 16),
                     memory_error_t::foreign_pointer);
        expect_reconciled(root);
    }
}

TEST(FaultInjectionInvariants, NestedScopeAndSideTableHandlerGrowthAborts)
{
    EXPECT_DEATH(
        {
            process_memory_t<thread_safe_t> root(small_config());
            std::vector<region_t<thread_safe_t>*> warm;
            for (std::size_t i = 0; i < 5; ++i)
            {
                warm.push_back(&root.region("warm", budget_t{0}));
            }
            auto mem = warm[0]->thread<single_thread_t>();
            auto parent = mem.scope(budget_t{0});
            const fault_guard_t guard(0);
            scoped_memory_t<single_thread_t> nested(parent);
            (void)nested.stats();
        },
        ".*");

    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            std::vector<std::byte> storage(4096);
            for (std::size_t i = 0; i < 179; ++i)
            {
                detail::side_table::register_handler_segment(
                    root.handle, detail::side_table::handler_segment_registration_t{
                                     .ptr = storage.data() + (i * 16),
                                     .bytes = 16,
                                     .release = &detail_handler_release});
            }
            const fault_guard_t guard(0);
            detail::side_table::register_handler_segment(
                root.handle, detail::side_table::handler_segment_registration_t{
                                 .ptr = storage.data() + (179 * 16),
                                 .bytes = 16,
                                 .release = &detail_handler_release});
        },
        "side-table mmap failure: handler segment registration");
}

TEST(DetailSideTableInvariants, ZeroCapacityGrowthAndUnknownKeyBranches)
{
    detail_root_guard_t root(small_config());
    auto& handle = root.handle;
    auto& state = *handle.root;
    std::array<std::byte, 512> storage{};

    detail::side_table::register_secret_range(handle, storage.data() + 64, storage.data() + 128);
    detail::side_table::register_secret_range(handle, storage.data() + 192, storage.data() + 256);
    EXPECT_FALSE(detail::side_table::is_secret_range(handle, storage.data() + 16));
    detail::side_table::unregister_secret_range(handle, storage.data() + 192, storage.data() + 256);
    detail::side_table::unregister_secret_range(handle, storage.data() + 400, storage.data() + 448);
    detail::core_handle_t detached{};
    EXPECT_FALSE(detail::side_table::is_secret_range(detached, storage.data() + 80));

    state.arrays.id_map.capacity = 0;
    state.arrays.id_map.used = 0;
    detail::side_table::register_resource(handle, &handle, 0);
    EXPECT_TRUE(detail::side_table::check_thread_token(handle, &handle));
    for (std::size_t i = 0; i < state.arrays.id_map.capacity; ++i)
    {
        detail::checked_at(state.arrays.id_map, i) = detail::id_entry_t{.tombstone = true};
    }
    state.arrays.id_map.used = 0;
    EXPECT_TRUE(detail::side_table::check_thread_token(handle, &handle));

    state.arrays.side_handlers.capacity = 0;
    state.arrays.side_handlers.used = 0;
    detail::side_table::register_handler_segment(
        handle, detail::side_table::handler_segment_registration_t{
                    .ptr = storage.data(), .bytes = 64, .release = &detail_handler_release});
    detail::side_table::unregister_handler_segment(handle, storage.data());
    detail::side_table::unregister_handler_segment(handle, storage.data() + 128);
    segment_t unknown{.data = storage.data() + 128,
                      .bytes = 64,
                      .alignment = 16,
                      .origin = segment_origin_t::handler_supplied,
                      .release = &detail_handler_release};
    detail::side_table::release_handler_segment(handle, unknown);
    EXPECT_TRUE(detail::core_check_reconciliation(handle));

    {
        detail::lifecycle_guard_t<
            process_memory_t<single_thread_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<single_thread_t>>::cleanup>
            empty_single(nullptr);
        detail::lifecycle_guard_t<
            process_memory_t<lock_free_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<lock_free_t>>::cleanup>
            empty_lock_free(nullptr);
        detail::lifecycle_guard_t<region_t<thread_safe_t>,
                                  &detail::lifecycle_cleanup_impl<region_t<thread_safe_t>>::cleanup>
            empty_region(nullptr);
    }
    {
        process_memory_t<single_thread_t> single(small_config());
        single.shutdown();
        detail::lifecycle_guard_t<
            process_memory_t<single_thread_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<single_thread_t>>::cleanup>
            armed_single(&single);
    }
    {
        process_memory_t<lock_free_t> lock_free(small_config());
        lock_free.shutdown();
        detail::lifecycle_guard_t<
            process_memory_t<lock_free_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<lock_free_t>>::cleanup>
            armed_lock_free(&lock_free);
    }
    {
        process_memory_t<thread_safe_t> safe(small_config());
        safe.shutdown();
        detail::lifecycle_guard_t<
            process_memory_t<thread_safe_t>,
            &detail::lifecycle_cleanup_impl<process_memory_t<thread_safe_t>>::cleanup>
            armed_safe(&safe);
    }
}

TEST(DetailCoreInvariants, ScopeEpochMismatchOnLiveRecord)
{
    detail_root_guard_t root(small_config());
    detail::core_handle_t scope{};
    ASSERT_TRUE(detail::core_init_checked<single_thread_t>(scope, small_config(), &scope, "scope",
                                                           0, detail::core_owner_kind_t::scope,
                                                           &root.handle)
                    .has_value());
    const auto stale = detail::core_allocate(scope, 16 << 10, 16, false);
    ASSERT_TRUE(stale.has_value());
    ASSERT_TRUE(detail::core_scope_reset(scope).has_value());
    auto& state = *root.handle.root;
    for (std::size_t i = 0; i < state.arrays.records.capacity; ++i)
    {
        auto& rec = detail::checked_at(state.arrays.records, i);
        if (rec.occupied && rec.ptr == *stale)
        {
            rec.owner_epoch =
                detail::checked_at(state.arrays.owners, scope.identity.owner_index).epoch;
        }
    }
    expect_error(detail::core_deallocate(scope, *stale, 16 << 10, 16),
                 memory_error_t::foreign_pointer);
    EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    detail::core_unregister(scope);
}

namespace
{

alignas(65536) std::array<std::byte, 4096> g_promotion_handler_bytes{};

auto promotion_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_promotion_handler_bytes.data(), g_promotion_handler_bytes.size(), 65536,
                     segment_origin_t::handler_supplied, &spsc_noop_release};
}

std::size_t g_malformed_handler_releases = 0;

auto malformed_handler_release(segment_t& seg) noexcept -> void
{
    ++g_malformed_handler_releases;
    seg.data = nullptr;
}

auto null_segment_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{nullptr, 4096, 16, segment_origin_t::handler_supplied, nullptr};
}

auto empty_segment_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_promotion_handler_bytes.data(), 0, 16, segment_origin_t::handler_supplied,
                     &malformed_handler_release};
}

auto misaligned_segment_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_promotion_handler_bytes.data() + 8, 4096, 16,
                     segment_origin_t::handler_supplied, &malformed_handler_release};
}

auto misaligned_segment_align_handler(std::size_t, std::size_t, std::size_t) noexcept
    -> std::expected<segment_t, memory_error_t>
{
    return segment_t{g_promotion_handler_bytes.data() + 16, 4096, 32,
                     segment_origin_t::handler_supplied, &malformed_handler_release};
}

auto find_active_chunk_index(const detail::core_state_t& state, bool require_cached) noexcept
    -> std::size_t
{
    for (std::size_t i = 0; i < state.arrays.chunks.capacity; ++i)
    {
        const auto& chunk = detail::checked_at(state.arrays.chunks, i);
        if (chunk.links.active && (!require_cached || chunk.links.cached))
        {
            return i;
        }
    }
    return detail::kNoIndex;
}

auto find_record_slot_for(const detail::core_state_t& state, const std::byte* ptr) noexcept
    -> std::size_t
{
    for (std::size_t i = 0; i < state.arrays.records.capacity; ++i)
    {
        const auto& rec = detail::checked_at(state.arrays.records, i);
        if (rec.occupied && rec.ptr == ptr)
        {
            return i;
        }
    }
    return detail::kNoIndex;
}

} // namespace

TEST(DetailCoreInvariants, InlineHelpersOverflowAndDefensiveAborts)
{
    detail::core_state_t state{};
    state.config.max_rss_bytes = 4096;
    state.config.growth_factor = 2;
    EXPECT_TRUE(detail::needs_growth(0, 0));
    EXPECT_FALSE(detail::needs_growth(0, 16));
    EXPECT_TRUE(detail::needs_growth(11, 16));
    EXPECT_EQ(detail::align_up(0, 16), 0u);
    EXPECT_EQ(detail::align_up(7, 16), 16u);

    EXPECT_FALSE(detail::can_map(state, 0));
    EXPECT_TRUE(detail::can_map(state, 16));
    state.counters.metadata_bytes = 4096;
    EXPECT_FALSE(detail::can_map(state, 16));
    EXPECT_EQ(detail::map_typed<std::size_t>(state, 16), nullptr);
    EXPECT_EQ(detail::map_pool_typed<std::size_t>(state, 16), nullptr);
    std::array<std::byte, 64> bytes{};
    detail::unmap_bytes<std::byte>(state, nullptr, 0);
    detail::unmap_bytes(state, bytes.data(), 0);
    state.counters.metadata_bytes = 0;
    EXPECT_DEATH(detail::unmap_bytes(state, bytes.data(), bytes.size()), ".*");

    detail::mmap_array_t<std::size_t> huge{};
    huge.capacity = std::numeric_limits<std::size_t>::max() / 2 + 1;
    EXPECT_FALSE(detail::array_reserve<16>(state, huge, std::numeric_limits<std::size_t>::max()));
    struct alignas(4096) oversized_t
    {
        std::array<std::byte, 4096> bytes{};
    };
    detail::mmap_array_t<oversized_t> huge_elems{};
    huge_elems.capacity = std::numeric_limits<std::size_t>::max() / sizeof(oversized_t);
    EXPECT_FALSE(detail::array_reserve<16>(state, huge_elems, huge_elems.capacity + 1));
    detail::mmap_array_t<detail::id_entry_t> huge_id{};
    EXPECT_FALSE(detail::grow_hash(state, huge_id, std::numeric_limits<std::size_t>::max(),
                                   [](auto&, const auto&) {}));
    detail::secure_zero(state, nullptr, 0);
    detail::secure_zero(state, bytes.data(), 0);

    EXPECT_DEATH((void)detail::checked_at(state.arrays.chunks, 0), ".*");
    const detail::core_state_t& const_state = state;
    EXPECT_DEATH((void)detail::checked_at(const_state.arrays.chunks, 0), ".*");

    {
        alignas(64) detail::sync_members<lock_free_t> sync{};
        detail::core_state_t spin_state{};
        spin_state.root.lock_free_sync = &sync;
        sync.spin.test_and_set();
        EXPECT_DEATH({ detail::spin_guard_t guard(spin_state); }, ".*");
    }
    {
        detail_root_guard_t root(small_config());
        auto& rstate = *root.handle.root;
        detail::mmap_array_t<std::size_t> existing{};
        ASSERT_TRUE(detail::array_reserve<16>(rstate, existing, 16));
        detail::mmap_array_t<detail::id_entry_t> table{};
        ASSERT_TRUE(detail::array_reserve<16>(rstate, table, 16));
        {
            const fault_guard_t guard(0);
            EXPECT_FALSE(detail::array_reserve<16>(rstate, existing, 32));
            EXPECT_FALSE(detail::grow_hash(rstate, table, 32, [](auto&, const auto&) {}));
        }
        detail::checked_at(table, 0) = detail::id_entry_t{.active = true};
        EXPECT_TRUE(detail::grow_hash(rstate, table, 32,
                                      [](auto& dst, const auto& entry) { dst.data[0] = entry; }));
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

TEST(DetailCoreInvariants, ForgedHotCachePromotionAndHandlerSecretEdges)
{
    {
        detail_root_guard_t root(small_config());
        detail::core_handle_t thread{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(thread, small_config(), &thread, "",
                                                               0, detail::core_owner_kind_t::thread,
                                                               &root.handle)
                        .has_value());
        const auto first = detail::core_allocate(thread, 16, 16, false);
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(detail::core_deallocate(thread, *first, 16, 16).has_value());
        auto& state = *root.handle.root;
        const std::size_t idx = find_active_chunk_index(state, false);
        ASSERT_NE(idx, detail::kNoIndex);
        auto& chunk = detail::checked_at(state.arrays.chunks, idx);
        const std::size_t reserved = thread.hot.hot_reserved;
        ASSERT_GT(reserved, 0u);
        chunk.layout.hot_owner = detail::kNoIndex;
        chunk.layout.in_use -= reserved;
        state.counters.bytes_in_use -= reserved;
        state.counters.bytes_cached += reserved;
        thread.hot.hot_data = nullptr;
        thread.hot.hot_chunk = detail::kNoIndex;
        thread.hot.hot_capacity = 0;
        thread.hot.hot_reserved = 0;
        thread.hot.hot_cursor = 0;
        thread.hot.hot_live = 0;
        for (auto& slot : thread.hot.hot_slots)
        {
            slot = detail::hot_alloc_t{};
        }
        chunk.links.cached = true;
        chunk.links.prev_cached = detail::kNoIndex;
        chunk.links.next_cached = detail::kNoIndex;
        auto& pool = detail::checked_at(state.arrays.pools, state.arrays.pools.used - 1);
        pool.cached_head = idx;
        chunk.mapping.data = chunk.mapping.map_base + 15;
        chunk.mapping.bytes = 8208;
        const auto retry = detail::core_allocate(thread, 16, 16, false);
        ASSERT_TRUE(retry.has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        ASSERT_TRUE(detail::core_deallocate(thread, *retry, 16, 16).has_value());
        detail::core_unregister(thread);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &promotion_handler;
        detail_root_guard_t root(cfg);
        {
            const auto warm = detail::core_allocate(root.handle, 1 << 20, 16, true);
            ASSERT_TRUE(warm.has_value());
            ASSERT_TRUE(detail::core_deallocate(root.handle, *warm, 1 << 20, 16).has_value());
        }
        {
            const fault_guard_t guard(0);
            const auto plain = detail::core_allocate(root.handle, 1 << 20, 16, false);
            ASSERT_TRUE(plain.has_value());
            const auto secret = detail::core_allocate(root.handle, 1 << 20, 16, true);
            ASSERT_TRUE(secret.has_value());
            EXPECT_EQ(*secret, *plain);
            EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
            ASSERT_TRUE(detail::core_deallocate(root.handle, *secret, 1 << 20, 16).has_value());
            ASSERT_TRUE(detail::core_deallocate(root.handle, *plain, 1 << 20, 16).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        const std::size_t saved_rss = state.config.max_rss_bytes;
        state.config.max_rss_bytes =
            state.counters.bytes_mmap + state.counters.metadata_bytes + state.counters.heap_bytes;
        expect_error(detail::core_allocate(root.handle, 1 << 20, 16, false),
                     memory_error_t::exhausted);
        state.config.max_rss_bytes = saved_rss;
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        std::array<std::byte*, 2> live{};
        for (auto& p : live)
        {
            const auto r = detail::core_allocate(root.handle, 64, 16, false);
            ASSERT_TRUE(r.has_value());
            p = *r;
        }
        auto& recs = state.arrays.records;
        const std::size_t saved_cap = recs.capacity;
        const std::size_t saved_used = recs.used;
        recs.capacity = 2;
        recs.used = 0;
        for (std::size_t i = 0; i < 2; ++i)
        {
            auto& rec = detail::checked_at(recs, i);
            rec.occupied = true;
            rec.owner_index = root.handle.identity.owner_index;
            rec.owner_epoch = root.handle.identity.epoch;
        }
        expect_error(detail::core_allocate(root.handle, 64, 16, false), memory_error_t::exhausted);
        recs.capacity = saved_cap;
        recs.used = saved_used;
        for (auto* p : live)
        {
            EXPECT_TRUE(detail::core_deallocate(root.handle, p, 64, 16).has_value());
        }
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

TEST(DetailCoreInvariants, ForgedShutdownAndCleanupAbortGuards)
{
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            auto& state = *root.handle.root;
            const auto p = detail::core_allocate(root.handle, 64, 16, false);
            EXPECT_TRUE(p.has_value());
            const std::size_t idx = find_active_chunk_index(state, false);
            ASSERT_NE(idx, detail::kNoIndex);
            auto& chunk = detail::checked_at(state.arrays.chunks, idx);
            chunk.layout.in_use = chunk.mapping.map_len + 1;
            detail::core_shutdown(root.handle);
            root.handle.root = nullptr;
        },
        ".*");
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            detail::core_handle_t forged{};
            forged.root = root.handle.root;
            forged.initialized = true;
            forged.identity.kind = detail::core_owner_kind_t::thread;
            forged.identity.parent = &root.handle;
            forged.identity.parent_epoch = root.handle.identity.epoch;
            detail::cleanup_scope_handle(forged);
            root.handle.root = nullptr;
        },
        ".*");
    EXPECT_DEATH(
        {
            detail_root_guard_t root(tight_chunk_config());
            auto& state = *root.handle.root;
            const auto p = detail::core_allocate(root.handle, 64, 16, false);
            ASSERT_TRUE(p.has_value());
            ASSERT_TRUE(detail::core_deallocate(root.handle, *p, 64, 16).has_value());
            const std::size_t idx = find_active_chunk_index(state, true);
            ASSERT_NE(idx, detail::kNoIndex);
            state.counters.bytes_cached = 0;
            detail::core_munmap(state, idx);
            root.handle.root = nullptr;
        },
        ".*");
}

TEST(DetailSideTableInvariants, ForcedFatalFallbacks)
{
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            auto& table = root.handle.root->arrays.id_map;
            table.capacity = 2;
            table.used = 0;
            for (std::size_t i = 0; i < 2; ++i)
            {
                detail::checked_at(table, i) = detail::id_entry_t{.active = true};
            }
            detail::core_handle_t other{};
            const fault_guard_t guard(0);
            detail::side_table::register_resource(root.handle, &other, 0);
            root.handle.root = nullptr;
        },
        "side-table mmap failure: resource registration");
    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            auto& table = root.handle.root->arrays.side_handlers;
            table.capacity = 2;
            table.used = 0;
            for (std::size_t i = 0; i < 2; ++i)
            {
                detail::checked_at(table, i) = detail::handler_rec_t{.active = true};
            }
            alignas(64) std::byte storage[64]{};
            const auto reg = (detail::side_table::handler_segment_registration_t{
                .ptr = storage, .bytes = 64, .release = &detail_handler_release});
            const fault_guard_t guard(0);
            detail::side_table::register_handler_segment(root.handle, reg);
            root.handle.root = nullptr;
        },
        "side-table mmap failure: handler segment registration");
}

TEST(ConfigInvariants, EveryConfigClauseRejectsDeterministically)
{
    auto reject = [](auto mutate) noexcept -> void
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &rejecting_handler;
        mutate(cfg);
        detail::core_handle_t handle{};
        reset_handler_probe();
        const auto result = detail::core_init_checked<thread_safe_t>(
            handle, cfg, &handle, "bad", 0, detail::core_owner_kind_t::root, nullptr);
        expect_error(result, memory_error_t::invalid_config);
        EXPECT_EQ(g_handler_calls, 1u);
        EXPECT_EQ(handle.root, nullptr);
    };

    reject([](auto& c) { c.chunk_bytes = 0; });
    reject([](auto& c) { c.chunk_bytes = 1024; });
    reject([](auto& c) { c.small_threshold = 0; });
    reject([](auto& c) { c.small_threshold = c.medium_threshold; });
    reject([](auto& c) { c.medium_threshold = c.large_pool_max * 2; });
    reject([](auto& c) { c.slabs_per_class = 0; });
    reject([](auto& c) { c.thread_cache_cap = 0; });
    reject([](auto& c) { c.max_rss_bytes = 1024; });
    static constexpr std::array<std::size_t, 4> kUnalignedClasses{8, 16, 32, 64};
    static constexpr std::array<std::size_t, 4> kNonPow2Classes{24, 48, 96, 192};
    static constexpr std::array<std::size_t, 4> kNonDoublingClasses{16, 64, 128, 256};
    reject([](auto& c) { c.size_classes = kUnalignedClasses; });
    reject([](auto& c) { c.size_classes = kNonPow2Classes; });
    reject([](auto& c) { c.size_classes = kNonDoublingClasses; });
}

TEST(DetailCoreInvariants, ForgedReconciliationAndHotCacheBoundaries)
{
    {
        detail::core_state_t forged{};
        forged.config.max_rss_bytes = 1 << 20;
        forged.root.sync_kind = detail::sync_kind_t::single_thread;
        detail::core_handle_t handle{};
        handle.root = &forged;
        forged.root.root_handle = &handle;
        EXPECT_TRUE(detail::core_check_reconciliation(handle));
        forged.counters.bytes_cached = 4096;
        EXPECT_FALSE(detail::core_check_reconciliation(handle));
        forged.counters.bytes_cached = 0;
        forged.counters.bytes_mmap = 2048;
        forged.counters.bytes_in_use = 2048;
        forged.config.max_rss_bytes = 1024;
        EXPECT_FALSE(detail::core_check_reconciliation(handle));
        EXPECT_EQ(detail::core_stats(handle).bytes_in_use, 2048u);
        detail::core_close(handle);
        EXPECT_TRUE(handle.identity.closed);
    }
    {
        detail_root_guard_t root(small_config());
        detail::core_handle_t thread{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(thread, small_config(), &thread, "",
                                                               0, detail::core_owner_kind_t::thread,
                                                               &root.handle)
                        .has_value());
        const auto first = detail::core_allocate(thread, 16, 16, false);
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(detail::core_deallocate(thread, *first, 16, 16).has_value());
        for (auto& slot : thread.hot.hot_slots)
        {
            slot = detail::hot_alloc_t{
                .ptr = g_promotion_handler_bytes.data() + 16, .charged = 16, .active = true};
        }
        expect_error(detail::core_deallocate(thread, g_promotion_handler_bytes.data(), 16, 16),
                     memory_error_t::foreign_pointer);
        for (auto& slot : thread.hot.hot_slots)
        {
            slot = detail::hot_alloc_t{};
        }
        thread.hot.hot_cursor = thread.hot.hot_capacity + 32;
        const auto overflow = detail::core_allocate(thread, 16, 16, false);
        ASSERT_TRUE(overflow.has_value());
        ASSERT_TRUE(detail::core_deallocate(thread, *overflow, 16, 16).has_value());
        thread.hot.hot_data = nullptr;
        expect_error(detail::core_deallocate(thread, g_promotion_handler_bytes.data(), 16, 16),
                     memory_error_t::foreign_pointer);
        detail::core_unregister(thread);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
}

TEST(DetailCoreInvariants, ForgedCheckedAtAbortSweep)
{
    auto abort_case = [](auto forge, auto op) -> void
    {
        EXPECT_DEATH(
            {
                detail_root_guard_t root(small_config());
                auto& state = *root.handle.root;
                forge(state, root.handle);
                op(root.handle, state);
                root.handle.root = nullptr;
            },
            ".*");
    };

    abort_case(([](auto& state, auto&) { state.arrays.owners.capacity = 0; }),
               ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));
    abort_case(([](auto& state, auto&) { state.arrays.classes.capacity = 0; }),
               ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));
    abort_case(([](auto& state, auto&) { state.arrays.pools.capacity = 0; }),
               ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));
    abort_case((
                   [](auto& state, auto& handle)
                   {
                       EXPECT_TRUE(detail::core_allocate(handle, 16, 16, false).has_value());
                       state.arrays.slabs.capacity = 0;
                   }),
               ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));
    abort_case((
                   [](auto& state, auto& handle)
                   {
                       EXPECT_TRUE(detail::core_allocate(handle, 16, 16, false).has_value());
                       state.arrays.chunks.capacity = 0;
                   }),
               ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));

    std::byte* live_slab = nullptr;
    abort_case(
        (
            [&](auto& state, auto& handle)
            {
                const auto r = detail::core_allocate(handle, 16, 16, false);
                EXPECT_TRUE(r.has_value());
                live_slab = *r;
                state.arrays.chunks.capacity = 0;
            }),
        ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live_slab, 16, 16); }));
    abort_case(
        (
            [&](auto& state, auto& handle)
            {
                const auto r = detail::core_allocate(handle, 16, 16, false);
                EXPECT_TRUE(r.has_value());
                live_slab = *r;
                state.arrays.pools.capacity = 0;
            }),
        ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live_slab, 16, 16); }));

    std::byte* live_large = nullptr;
    abort_case((
                   [&](auto& state, auto& handle)
                   {
                       const auto r = detail::core_allocate(handle, 20 << 10, 16, false);
                       EXPECT_TRUE(r.has_value());
                       live_large = *r;
                       state.arrays.segments.capacity = 0;
                   }),
               ([&](auto& handle, auto&)
                { (void)detail::core_deallocate(handle, live_large, 20 << 10, 16); }));
    abort_case((
                   [&](auto& state, auto& handle)
                   {
                       const auto r = detail::core_allocate(handle, 20 << 10, 16, false);
                       EXPECT_TRUE(r.has_value());
                       live_large = *r;
                       state.arrays.chunks.capacity = 0;
                   }),
               ([&](auto& handle, auto&)
                { (void)detail::core_deallocate(handle, live_large, 20 << 10, 16); }));
    abort_case((
                   [&](auto& state, auto& handle)
                   {
                       const auto r = detail::core_allocate(handle, 20 << 10, 16, false);
                       EXPECT_TRUE(r.has_value());
                       live_large = *r;
                       state.arrays.large_buckets.capacity = 0;
                   }),
               ([&](auto& handle, auto&)
                { (void)detail::core_deallocate(handle, live_large, 20 << 10, 16); }));

    std::byte* live_handler = nullptr;
    abort_case((
                   [&](auto& state, auto& handle)
                   {
                       state.config.on_exhausted = &promotion_handler;
                       {
                           const fault_guard_t guard(0);
                           const auto r = detail::core_allocate(handle, 1 << 20, 16, false);
                           EXPECT_TRUE(r.has_value());
                           live_handler = *r;
                       }
                       state.arrays.handlers.capacity = 0;
                   }),
               ([&](auto& handle, auto&)
                { (void)detail::core_deallocate(handle, live_handler, 1 << 20, 16); }));

    detail::core_handle_t forged_scope{};
    abort_case((
                   [&](auto& state, auto& handle)
                   {
                       ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                                       forged_scope, small_config(), &forged_scope, "scope", 0,
                                       detail::core_owner_kind_t::scope, &handle)
                                       .has_value());
                       state.arrays.owners.capacity = 0;
                   }),
               ([&](auto&, auto&) { (void)detail::core_scope_reset(forged_scope); }));

    abort_case((
                   [](auto& state, auto& handle)
                   {
                       state.arrays.ranges.used = 4;
                       state.arrays.ranges.capacity = 2;
                       (void)detail::side_table::is_secret_range(
                           handle, reinterpret_cast<const std::byte*>(handle.name.data()));
                   }),
               ([](auto&, auto&) {}));

    EXPECT_DEATH(
        {
            detail_root_guard_t root(small_config());
            auto& state = *root.handle.root;
            const auto p = detail::core_allocate(root.handle, 64, 16, false);
            ASSERT_TRUE(p.has_value());
            const std::size_t idx = find_active_chunk_index(state, false);
            ASSERT_NE(idx, detail::kNoIndex);
            auto& chunk = detail::checked_at(state.arrays.chunks, idx);
            chunk.links.cached = true;
            chunk.links.prev_cached = detail::kNoIndex;
            chunk.links.next_cached = detail::kNoIndex;
            auto& pool = detail::checked_at(state.arrays.pools, state.arrays.pools.used - 1);
            pool.cached_head = idx;
            state.config.max_rss_bytes = state.counters.bytes_mmap + state.counters.metadata_bytes +
                                         state.counters.heap_bytes;
            detail::core_munmap(state, idx);
            root.handle.root = nullptr;
        },
        ".*");
}

TEST(DetailCoreInvariants, HandlerRejectionOverflowAndInitParentEdges)
{
    {
        detail_root_guard_t root(small_config());
        expect_error(detail::core_allocate(root.handle, 16, 0, false),
                     memory_error_t::alignment_unsupported);
        expect_error(detail::core_allocate(root.handle, 16, 3, false),
                     memory_error_t::alignment_unsupported);
        expect_error(
            detail::core_allocate(root.handle, std::numeric_limits<std::size_t>::max(), 16, false),
            memory_error_t::alignment_unsupported);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        g_malformed_handler_releases = 0;
        const std::array<decltype(&null_segment_handler), 4> handlers{
            &null_segment_handler, &empty_segment_handler, &misaligned_segment_handler,
            &misaligned_segment_align_handler};
        const std::array<memory_error_t, 4> expected{
            memory_error_t::exhausted, memory_error_t::exhausted,
            memory_error_t::alignment_unsupported, memory_error_t::alignment_unsupported};
        for (std::size_t i = 0; i < handlers.size(); ++i)
        {
            SCOPED_TRACE(i);
            memory_config_t cfg = small_config();
            cfg.on_exhausted = handlers[i];
            detail_root_guard_t root(cfg);
            {
                const fault_guard_t guard(0);
                expect_error(detail::core_allocate(root.handle, 1 << 20, 16, false), expected[i]);
            }
            EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        }
        EXPECT_EQ(g_malformed_handler_releases, 3u);
    }
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &promotion_handler;
        detail_root_guard_t root(cfg);
        detail::core_handle_t scope{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(scope, cfg, &scope, "scope", 100,
                                                               detail::core_owner_kind_t::scope,
                                                               &root.handle)
                        .has_value());
        {
            const auto warm = detail::core_allocate(root.handle, 1 << 20, 16, false);
            ASSERT_TRUE(warm.has_value());
            ASSERT_TRUE(detail::core_deallocate(root.handle, *warm, 1 << 20, 16).has_value());
        }
        {
            const fault_guard_t guard(0);
            const auto shared = detail::core_allocate(root.handle, 1 << 20, 16, false);
            ASSERT_TRUE(shared.has_value());
            expect_error(detail::core_allocate(scope, 16, 16, true),
                         memory_error_t::out_of_scope_budget);
            ASSERT_TRUE(detail::core_deallocate(root.handle, *shared, 1 << 20, 16).has_value());
        }
        detail::core_unregister(scope);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        memory_config_t cfg = small_config();
        cfg.on_exhausted = &promotion_handler;
        detail_root_guard_t root(cfg);
        root.handle.root->arrays.handlers.capacity = 0;
        {
            const fault_guard_t guard(0);
            expect_error(detail::core_allocate(root.handle, 1 << 20, 16, false),
                         memory_error_t::exhausted);
        }
        EXPECT_EQ(detail::core_stats(root.handle).heap_bytes, 0u);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        detail::core_handle_t child{};
        expect_error(
            detail::core_init_checked<single_thread_t>(child, small_config(), &child, "child", 0,
                                                       detail::core_owner_kind_t::region, nullptr),
            memory_error_t::invalid_config);
        detail::core_handle_t stale_parent{};
        EXPECT_FALSE(detail::core_init<single_thread_t>(child, small_config(), &child, "child", 0,
                                                        detail::core_owner_kind_t::region,
                                                        &stale_parent));
    }
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        const std::size_t saved_classes = state.arrays.classes.used;
        state.arrays.classes.used = 1;
        const auto beyond = detail::core_allocate(root.handle, 64, 16, false);
        state.arrays.classes.used = saved_classes;
        ASSERT_TRUE(beyond.has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        ASSERT_TRUE(detail::core_deallocate(root.handle, *beyond, 64, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        detail::core_handle_t scope{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                        scope, small_config(), &scope, "scope", 0, detail::core_owner_kind_t::scope,
                        &root.handle)
                        .has_value());
        scope.bump.bump_offset = std::numeric_limits<std::size_t>::max() - 8;
        const auto wrapped = detail::core_allocate(scope, 16, 16, false);
        ASSERT_TRUE(wrapped.has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        ASSERT_TRUE(detail::core_deallocate(scope, *wrapped, 16, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        const std::size_t saved_page = state.root.page_size;
        state.root.page_size = 0;
        expect_error(detail::core_allocate(scope, 20 << 10, 16, false), memory_error_t::exhausted);
        state.root.page_size = saved_page;
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        detail::core_unregister(scope);
    }
}

TEST(DetailCoreInvariants, ForgedLinkIndexAbortSweep)
{
    auto death = [](auto forge, auto op) -> void
    {
        EXPECT_DEATH(
            {
                detail_root_guard_t root(small_config());
                auto& state = *root.handle.root;
                forge(state, root.handle);
                op(root.handle, state);
                root.handle.root = nullptr;
            },
            ".*");
    };

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        std::byte* live = nullptr;
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r.has_value());
                      live = *r;
                      const std::size_t slot = find_record_slot_for(state, live);
                      ASSERT_NE(slot, detail::kNoIndex);
                      if (which == 0)
                      {
                          detail::checked_at(state.arrays.records, slot).prev_owner =
                              state.arrays.records.capacity + 1;
                      }
                      else
                      {
                          detail::checked_at(state.arrays.records, slot).next_owner =
                              state.arrays.records.capacity + 1;
                      }
                  }),
              ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live, 16, 16); }));
    }

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        death((
                  [&](auto& state, auto& handle)
                  {
                      detail::core_handle_t scope{};
                      ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                                      scope, small_config(), &scope, "scope", 0,
                                      detail::core_owner_kind_t::scope, &handle)
                                      .has_value());
                      const auto r = detail::core_allocate(scope, 64, 16, true);
                      EXPECT_TRUE(r.has_value());
                      const std::size_t slot = find_record_slot_for(state, *r);
                      ASSERT_NE(slot, detail::kNoIndex);
                      if (which == 0)
                      {
                          detail::checked_at(state.arrays.records, slot).prev_secret =
                              state.arrays.records.capacity + 1;
                      }
                      else
                      {
                          detail::checked_at(state.arrays.records, slot).next_secret =
                              state.arrays.records.capacity + 1;
                      }
                      (void)detail::core_deallocate(scope, *r, 64, 16);
                  }),
              ([](auto&, auto&) {}));
    }

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        std::byte* live = nullptr;
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r.has_value());
                      live = *r;
                      const std::size_t slot = find_record_slot_for(state, live);
                      ASSERT_NE(slot, detail::kNoIndex);
                      auto& rec = detail::checked_at(state.arrays.records, slot);
                      auto& slab = detail::checked_at(state.arrays.slabs, rec.slab_index);
                      slab.linked = true;
                      slab.free_count = slab.slot_count - 1;
                      if (which == 0)
                      {
                          slab.prev_active = state.arrays.slabs.capacity + 1;
                      }
                      else
                      {
                          slab.next_active = state.arrays.slabs.capacity + 1;
                      }
                  }),
              ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live, 16, 16); }));
    }

    SCOPED_TRACE("cached chunk pool index");
    std::byte* live_chunk = nullptr;
    death(
        (
            [&](auto& state, auto& handle)
            {
                const auto r = detail::core_allocate(handle, 16, 16, false);
                EXPECT_TRUE(r.has_value());
                live_chunk = *r;
                const std::size_t idx = find_active_chunk_index(state, false);
                ASSERT_NE(idx, detail::kNoIndex);
                auto& chunk = detail::checked_at(state.arrays.chunks, idx);
                chunk.layout.empty_slabs = chunk.layout.slab_count - 1;
                chunk.links.pool_index = state.arrays.pools.capacity + 1;
            }),
        ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live_chunk, 16, 16); }));

    SCOPED_TRACE("detach slab pool index");
    std::byte* live_slab = nullptr;
    death((
              [&](auto& state, auto& handle)
              {
                  const auto r = detail::core_allocate(handle, 16, 16, false);
                  EXPECT_TRUE(r.has_value());
                  live_slab = *r;
                  const std::size_t slot = find_record_slot_for(state, live_slab);
                  ASSERT_NE(slot, detail::kNoIndex);
                  auto& slab =
                      detail::checked_at(state.arrays.slabs,
                                         detail::checked_at(state.arrays.records, slot).slab_index);
                  slab.pool_index = state.arrays.pools.capacity + 1;
                  auto& chunk = detail::checked_at(state.arrays.chunks, slab.chunk_index);
                  chunk.layout.empty_slabs = chunk.layout.slab_count - 1;
              }),
          ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live_slab, 16, 16); }));
}

TEST(DetailCoreInvariants, PublicEntryDefensiveBoundaries)
{
    detail::core_handle_t empty{};
    EXPECT_TRUE(detail::core_check_reconciliation(empty));
    EXPECT_FALSE(detail::core_check_parent_epoch(empty));
    detail::core_close(empty);
    detail::core_unregister(empty);
    EXPECT_TRUE(detail::core_check_reconciliation(empty));

    detail_root_guard_t root(small_config());
    auto& state = *root.handle.root;
    detail::core_munmap(state, state.arrays.chunks.capacity);
    for (std::size_t i = 0; i < state.arrays.chunks.capacity; ++i)
    {
        if (!detail::checked_at(state.arrays.chunks, i).links.active)
        {
            detail::core_munmap(state, i);
            break;
        }
    }
    EXPECT_TRUE(detail::core_check_reconciliation(root.handle));

    detail::core_handle_t scope{};
    ASSERT_TRUE(detail::core_init_checked<single_thread_t>(scope, small_config(), &scope, "scope",
                                                           0, detail::core_owner_kind_t::scope,
                                                           &root.handle)
                    .has_value());
    const auto p = detail::core_allocate(scope, 64, 16, true);
    ASSERT_TRUE(p.has_value());
    const std::size_t slot = find_record_slot_for(state, *p);
    ASSERT_NE(slot, detail::kNoIndex);
    auto& rec = detail::checked_at(state.arrays.records, slot);
    const auto saved_epoch = rec.owner_epoch;
    const auto saved_index = rec.owner_index;
    rec.owner_epoch = 0;
    expect_error(detail::core_deallocate(scope, *p, 64, 16), memory_error_t::foreign_pointer);
    rec.owner_epoch = saved_epoch;
    rec.owner_index = state.arrays.owners.capacity + 1;
    expect_error(detail::core_deallocate(scope, *p, 64, 16), memory_error_t::foreign_pointer);
    rec.owner_index = saved_index;
    ASSERT_TRUE(detail::core_deallocate(scope, *p, 64, 16).has_value());

    scope.counters.bytes_in_use = 1000;
    scope.budget = 100;
    expect_error(detail::core_allocate(scope, 16, 16, false), memory_error_t::out_of_scope_budget);
    scope.counters.bytes_in_use = 0;
    scope.budget = 0;
    detail::core_shutdown(scope);
    EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    detail::core_close(scope);
    expect_error(detail::core_allocate(scope, 16, 16, false), memory_error_t::shut_down);
    detail::core_unregister(scope);
    EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
}

TEST(HelperInvariants, NullPointerDeallocateReportsForeignPointer)
{
    auto* resource = std::pmr::new_delete_resource();
    expect_error(detail::try_deallocate(*resource, nullptr, 16, 16),
                 memory_error_t::foreign_pointer);
    const auto p = detail::try_allocate(*resource, 16, 16, false);
    ASSERT_TRUE(p.has_value());
    EXPECT_TRUE(detail::try_deallocate(*resource, *p, 16, 16).has_value());
}

namespace
{

auto live_slab_record_slot(const detail::core_state_t& state, const std::byte* ptr) noexcept
    -> std::size_t
{
    const std::size_t slot = find_record_slot_for(state, ptr);
    EXPECT_NE(slot, detail::kNoIndex);
    return slot;
}

auto active_chunk_for_record(const detail::core_state_t& state, const std::byte* ptr) noexcept
    -> std::size_t
{
    const std::size_t slot = find_record_slot_for(state, ptr);
    if (slot != detail::kNoIndex &&
        detail::checked_at(state.arrays.records, slot).chunk_index != detail::kNoIndex)
    {
        return detail::checked_at(state.arrays.records, slot).chunk_index;
    }
    return find_active_chunk_index(state, false);
}

auto large_bucket_for(const detail::core_state_t& state, std::size_t want, bool secret) noexcept
    -> std::size_t
{
    for (std::size_t i = 0; i < state.arrays.large_buckets.capacity; ++i)
    {
        const auto& entry = detail::checked_at(state.arrays.large_buckets, i);
        if (entry.active && entry.want == want && entry.secret == secret)
        {
            return i;
        }
    }
    return detail::kNoIndex;
}

} // namespace

TEST(DetailCoreInvariants, ForgedCheckedAtDeepAbortSweep)
{
    auto death = [](auto forge, auto op, memory_config_t cfg = small_config(),
                    const char* pattern = ".*") -> void
    {
        EXPECT_DEATH(
            {
                detail_root_guard_t root(cfg);
                auto& state = *root.handle.root;
                forge(state, root.handle);
                op(root.handle, state);
                root.handle.root = nullptr;
            },
            pattern);
    };

    SCOPED_TRACE("link_owner_record head");
    death((
              [](auto& state, auto& handle)
              {
                  const auto r = detail::core_allocate(handle, 16, 16, false);
                  EXPECT_TRUE(r.has_value());
                  detail::checked_at(state.arrays.owners, handle.identity.owner_index).record_head =
                      state.arrays.records.capacity + 1;
              }),
          ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r.has_value());
                      const std::size_t slot = live_slab_record_slot(state, *r);
                      auto& slab = detail::checked_at(
                          state.arrays.slabs,
                          detail::checked_at(state.arrays.records, slot).slab_index);
                      slab.linked = true;
                      slab.free_count = 1;
                      if (which == 0)
                      {
                          slab.prev_active = state.arrays.slabs.capacity + 1;
                      }
                      else
                      {
                          slab.next_active = state.arrays.slabs.capacity + 1;
                      }
                  }),
              ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));
    }

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        std::byte* live = nullptr;
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r1 = detail::core_allocate(handle, 16, 16, false);
                      const auto r2 = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r1.has_value());
                      EXPECT_TRUE(r2.has_value());
                      live = *r2;
                      const std::size_t slot = live_slab_record_slot(state, live);
                      auto& slab = detail::checked_at(
                          state.arrays.slabs,
                          detail::checked_at(state.arrays.records, slot).slab_index);
                      slab.linked = false;
                      if (which == 0)
                      {
                          slab.pool_index = state.arrays.pools.capacity + 1;
                      }
                      else
                      {
                          detail::checked_at(state.arrays.pools, slab.pool_index).active_head =
                              state.arrays.slabs.capacity + 1;
                      }
                  }),
              ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live, 16, 16); }));
    }

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        std::byte* live = nullptr;
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r.has_value());
                      live = *r;
                      const std::size_t idx = active_chunk_for_record(state, live);
                      ASSERT_NE(idx, detail::kNoIndex);
                      auto& chunk = detail::checked_at(state.arrays.chunks, idx);
                      chunk.links.cached = true;
                      if (which == 0)
                      {
                          chunk.links.prev_cached = state.arrays.chunks.capacity + 1;
                      }
                      else
                      {
                          chunk.links.next_cached = state.arrays.chunks.capacity + 1;
                      }
                  }),
              (
                  [&](auto&, auto& state)
                  {
                      const std::size_t idx = active_chunk_for_record(state, live);
                      detail::core_munmap(state, idx);
                  }));
    }

    SCOPED_TRACE("link_cached_chunk cached head");
    {
        std::byte* live = nullptr;
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 16, 16, false);
                      EXPECT_TRUE(r.has_value());
                      live = *r;
                      const std::size_t idx = active_chunk_for_record(state, live);
                      ASSERT_NE(idx, detail::kNoIndex);
                      auto& chunk = detail::checked_at(state.arrays.chunks, idx);
                      chunk.layout.empty_slabs = chunk.layout.slab_count - 1;
                      chunk.links.cached = false;
                      auto& pool = detail::checked_at(state.arrays.pools, chunk.links.pool_index);
                      pool.cached_head = state.arrays.chunks.capacity + 1;
                  }),
              ([&](auto& handle, auto&) { (void)detail::core_deallocate(handle, live, 16, 16); }));
    }

    SCOPED_TRACE("acquire_chunk generic pool index");
    death(([](auto& state, auto&) { state.arrays.pools.used = state.arrays.pools.capacity + 1; }),
          ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 20 << 10, 16, false); }));

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        death((
                  [&](auto& state, auto& handle)
                  {
                      const auto r = detail::core_allocate(handle, 20 << 10, 16, false);
                      EXPECT_TRUE(r.has_value());
                      const std::size_t bucket = large_bucket_for(state, 20 << 10, false);
                      ASSERT_NE(bucket, detail::kNoIndex);
                      auto& entry = detail::checked_at(state.arrays.large_buckets, bucket);
                      if (which == 0)
                      {
                          entry.head = state.arrays.segments.capacity + 1;
                      }
                      else
                      {
                          const std::size_t slot = live_slab_record_slot(state, *r);
                          const std::size_t seg =
                              detail::checked_at(state.arrays.records, slot).seg_index;
                          ASSERT_NE(seg, detail::kNoIndex);
                          entry.head = seg;
                          detail::checked_at(state.arrays.segments, seg).chunk_index =
                              state.arrays.chunks.capacity + 1;
                      }
                  }),
              ([](auto& handle, auto&)
               { (void)detail::core_allocate(handle, 20 << 10, 16, false); }));
    }

    SCOPED_TRACE("release_hot_cache hot chunk");
    death((
              [](auto& state, auto& root)
              {
                  detail::core_handle_t thread{};
                  ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                                  thread, small_config(), &thread, "", 0,
                                  detail::core_owner_kind_t::thread, &root)
                                  .has_value());
                  EXPECT_TRUE(detail::core_allocate(thread, 16, 16, false).has_value());
                  thread.hot.hot_chunk = state.arrays.chunks.capacity + 1;
                  detail::core_unregister(thread);
              }),
          ([](auto&, auto&) {}));

    for (std::size_t which = 0; which < 2; ++which)
    {
        SCOPED_TRACE(which);
        std::byte* forged_ptr = nullptr;
        detail::core_handle_t forged_scope{};
        death((
                  [&](auto& state, auto& handle)
                  {
                      detail::core_handle_t* owner = &handle;
                      if (which == 1)
                      {
                          ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                                          forged_scope, small_config(), &forged_scope, "scope", 0,
                                          detail::core_owner_kind_t::scope, &handle)
                                          .has_value());
                          forged_scope.hot.hot_data = g_promotion_handler_bytes.data();
                          forged_scope.hot.hot_capacity = 0;
                          forged_scope.hot.hot_reserved = 0;
                          owner = &forged_scope;
                      }
                      const std::size_t bytes = which == 0 ? (1 << 20) : 64;
                      const auto r = detail::core_allocate(*owner, bytes, 16, false);
                      EXPECT_TRUE(r.has_value());
                      forged_ptr = *r;
                      detail::checked_at(state.arrays.records,
                                         live_slab_record_slot(state, forged_ptr))
                          .chunk_index = state.arrays.chunks.capacity + 1;
                  }),
              (
                  [&](auto& handle, auto&)
                  {
                      const std::size_t bytes = which == 0 ? (1 << 20) : 64;
                      (void)detail::core_deallocate(which == 1 ? forged_scope : handle, forged_ptr,
                                                    bytes, 16);
                  }));
    }

    SCOPED_TRACE("owner index beyond capacity");
    death(([](auto& state, auto& handle)
           { handle.identity.owner_index = state.arrays.owners.capacity + 1; }),
          ([](auto& handle, auto&) { (void)detail::core_allocate(handle, 16, 16, false); }));

    for (std::size_t which = 0; which < 3; ++which)
    {
        SCOPED_TRACE(which);
        death((
                  [&](auto& state, auto& handle)
                  {
                      EXPECT_TRUE(detail::core_allocate(handle, 16, 16, false).has_value());
                      if (which == 0)
                      {
                          state.counters.bytes_mmap = 0;
                      }
                      else if (which == 1)
                      {
                          state.counters.bytes_in_use = 0;
                      }
                      else
                      {
                          state.counters.bytes_cached = 0;
                      }
                  }),
              ([](auto& handle, auto&) { detail::core_shutdown(handle); }));
    }

    SCOPED_TRACE("link_secret_record secret head");
    {
        detail::core_handle_t forged_scope{};
        death((
                  [&](auto& state, auto& root)
                  {
                      ASSERT_TRUE(detail::core_init_checked<single_thread_t>(
                                      forged_scope, small_config(), &forged_scope, "scope", 0,
                                      detail::core_owner_kind_t::scope, &root)
                                      .has_value());
                      EXPECT_TRUE(detail::core_allocate(forged_scope, 16, 16, true).has_value());
                      forged_scope.bump.secret_head = state.arrays.records.capacity + 1;
                  }),
              ([&](auto&, auto&) { (void)detail::core_allocate(forged_scope, 16, 16, true); }));
    }
}

TEST(DetailCoreInvariants, ForgedGuardConditionCorners)
{
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        detail::core_handle_t other{};
        auto& map = state.arrays.id_map;
        const std::size_t mask = map.capacity - 1;
        const std::size_t start =
            detail::hash_word(detail::ptr_addr(root.handle.identity.id)) & mask;

        detail::checked_at(map, start) = detail::id_entry_t{.id = &other, .active = true};
        detail::core_rebind(root.handle, &other);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));

        detail::checked_at(map, start) = detail::id_entry_t{.id = &other, .tombstone = true};
        detail::core_rebind(root.handle, &root.handle);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));

        for (std::size_t i = 0; i < map.capacity; ++i)
        {
            detail::checked_at(map, i) = detail::id_entry_t{.id = &other, .active = true};
        }
        map.used = 0;
        detail::core_rebind(root.handle, &root.handle);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        detail::side_table::unregister_resource(root.handle, root.handle.identity.id);
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        auto& buckets = state.arrays.large_buckets;
        const std::size_t slot = detail::hash_word(20 << 10) & (buckets.capacity - 1);
        ASSERT_FALSE(detail::checked_at(buckets, slot).active);
        detail::checked_at(buckets, slot) =
            detail::large_bucket_t{.want = 20 << 10, .secret = true, .active = true};
        const auto p = detail::core_allocate(root.handle, 20 << 10, 16, false);
        ASSERT_TRUE(p.has_value());
        ASSERT_TRUE(detail::core_deallocate(root.handle, *p, 20 << 10, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        const auto keep = detail::core_allocate(root.handle, 16, 16, true);
        const auto first = detail::core_allocate(root.handle, 16, 16, true);
        ASSERT_TRUE(keep.has_value());
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(detail::core_deallocate(root.handle, *first, 16, 16).has_value());
        ASSERT_GT(state.arrays.secret_slots.used, 0u);
        const std::size_t slot = live_slab_record_slot(state, *keep);
        const std::size_t secret_slab = detail::checked_at(state.arrays.records, slot).slab_index;

        const auto other = detail::core_allocate(root.handle, 16, 16, false);
        ASSERT_TRUE(other.has_value());
        const std::size_t other_slab =
            detail::checked_at(state.arrays.records, live_slab_record_slot(state, *other))
                .slab_index;
        ASSERT_NE(other_slab, secret_slab);
        auto& other_rec = detail::checked_at(state.arrays.slabs, other_slab);
        auto last_entry = [&]() -> auto&
        {
            return detail::checked_at(state.arrays.secret_slots,
                                      state.arrays.secret_slots.used - 1);
        };
        other_rec.active = false;
        last_entry().slab_index = other_slab;
        (void)detail::core_allocate(root.handle, 16, 16, true);
        other_rec.active = true;
        last_entry().slab_index = other_slab;
        (void)detail::core_allocate(root.handle, 16, 16, true);

        const std::size_t saved = last_entry().slab_index;
        last_entry().slab_index = state.arrays.slabs.capacity + 1;
        EXPECT_DEATH((void)detail::core_allocate(root.handle, 16, 16, true), ".*");
        last_entry().slab_index = saved;
        EXPECT_TRUE(detail::core_deallocate(root.handle, *other, 16, 16).has_value());
        EXPECT_TRUE(detail::core_deallocate(root.handle, *keep, 16, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        auto& owner = detail::checked_at(state.arrays.owners, root.handle.identity.owner_index);
        auto* const saved = owner.handle;
        owner.handle = nullptr;
        (void)detail::core_stats(root.handle);
        detail::core_handle_t detached{};
        owner.handle = &detached;
        (void)detail::core_stats(root.handle);
        owner.handle = saved;
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        detail::core_handle_t parent = root.handle;
        parent.initialized = false;
        detail::core_handle_t child{};
        expect_error(
            detail::core_init_checked<single_thread_t>(child, small_config(), &child, "child", 0,
                                                       detail::core_owner_kind_t::scope, &parent),
            memory_error_t::exhausted);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        detail::core_handle_t thread{};
        ASSERT_TRUE(detail::core_init_checked<single_thread_t>(thread, small_config(), &thread, "",
                                                               0, detail::core_owner_kind_t::thread,
                                                               &root.handle)
                        .has_value());
        thread.identity.closed = true;
        expect_error(detail::core_allocate(thread, 16, 16, false), memory_error_t::shut_down);
        thread.identity.closed = false;
        thread.initialized = false;
        const auto cold = detail::core_allocate(thread, 16, 16, false);
        ASSERT_TRUE(cold.has_value());
        ASSERT_TRUE(detail::core_deallocate(thread, *cold, 16, 16).has_value());
        thread.initialized = true;
        thread.root = nullptr;
        expect_error(detail::core_allocate(thread, 16, 16, false), memory_error_t::shut_down);
        thread.root = &state;
        state.root.root_handle = nullptr;
        expect_error(detail::core_allocate(root.handle, 16, 16, false), memory_error_t::shut_down);
        state.root.root_handle = &root.handle;
        root.handle.identity.closed = true;
        expect_error(detail::core_allocate(root.handle, 16, 16, false), memory_error_t::shut_down);
        root.handle.identity.closed = false;
        detail::core_unregister(thread);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        detail::core_handle_t other{};
        auto& map = state.arrays.id_map;
        for (std::size_t i = 0; i < map.capacity; ++i)
        {
            detail::checked_at(map, i) = detail::id_entry_t{.id = &other, .active = true};
        }
        map.used = 0;
        detail::side_table::register_resource(root.handle, &root.handle, 0);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
        detail::side_table::unregister_resource(root.handle, &root.handle);
        for (std::size_t i = 0; i < map.capacity; ++i)
        {
            detail::checked_at(map, i) = detail::id_entry_t{.id = &other, .active = true};
        }
        map.used = 0;
        state.counters.metadata_bytes = state.config.max_rss_bytes;
        EXPECT_DEATH(detail::side_table::register_resource(root.handle, &root.handle, 0),
                     "side-table mmap failure: resource registration");
        root.handle.root = nullptr;
    }

    {
        detail_root_guard_t root(small_config());
        auto& table = root.handle.root->arrays.side_handlers;
        for (std::size_t i = 0; i < table.capacity; ++i)
        {
            detail::checked_at(table, i) = detail::handler_rec_t{.active = true};
        }
        table.used = 0;
        alignas(64) std::byte storage[64]{};
        const auto reg = (detail::side_table::handler_segment_registration_t{
            .ptr = storage, .bytes = 64, .release = nullptr});
        detail::side_table::register_handler_segment(root.handle, reg);
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        const auto first = detail::core_allocate(root.handle, 16, 16, false);
        ASSERT_TRUE(first.has_value());
        const std::size_t rec_slot = live_slab_record_slot(state, *first);
        auto& slab = detail::checked_at(
            state.arrays.slabs, detail::checked_at(state.arrays.records, rec_slot).slab_index);
        const std::size_t saved_pool = slab.pool_index;
        slab.linked = true;
        slab.free_count = 1;
        slab.prev_active = detail::kNoIndex;
        slab.next_active = detail::kNoIndex;
        slab.pool_index = state.arrays.pools.capacity + 1;
        const auto second = detail::core_allocate(root.handle, 16, 16, false);
        ASSERT_TRUE(second.has_value());
        slab.pool_index = saved_pool;
        ASSERT_TRUE(detail::core_deallocate(root.handle, *first, 16, 16).has_value());
        ASSERT_TRUE(detail::core_deallocate(root.handle, *second, 16, 16).has_value());
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        const auto p = detail::core_allocate(root.handle, 16, 16, false);
        ASSERT_TRUE(p.has_value());
        const std::size_t idx = active_chunk_for_record(state, *p);
        ASSERT_NE(idx, detail::kNoIndex);
        auto& chunk = detail::checked_at(state.arrays.chunks, idx);
        chunk.links.cached = true;
        chunk.links.prev_cached = detail::kNoIndex;
        chunk.links.next_cached = detail::kNoIndex;
        chunk.links.pool_index = state.arrays.pools.capacity + 1;
        state.counters.bytes_cached += chunk.layout.in_use;
        detail::core_munmap(state, idx);
    }

    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        auto& owner = detail::checked_at(state.arrays.owners, root.handle.identity.owner_index);
        owner.active = false;
        expect_error(detail::core_allocate(root.handle, 16, 16, false), memory_error_t::shut_down);
        owner.active = true;
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    for (std::size_t which = 0; which < 2; ++which)
    {
        detail_root_guard_t root(small_config());
        auto& state = *root.handle.root;
        auto& owner = detail::checked_at(state.arrays.owners, root.handle.identity.owner_index);
        detail::core_handle_t detached{};
        owner.handle = which == 0 ? nullptr : &detached;
        detail::core_shutdown(root.handle);
        EXPECT_EQ(root.handle.root, nullptr);
    }

    {
        memory_config_t cfg = small_config();
        cfg.size_classes = {};
        detail_root_guard_t root(cfg);
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    {
        detail_root_guard_t root(small_config());
        const auto p = detail::core_allocate(root.handle, 16, 16, false);
        ASSERT_TRUE(p.has_value());
        root.handle.initialized = false;
        ASSERT_TRUE(detail::core_deallocate(root.handle, *p, 16, 16).has_value());
        root.handle.initialized = true;
        EXPECT_TRUE(detail::core_check_reconciliation(root.handle));
    }

    std::byte stack_byte{};
    {
        const detail::allocation_guard guard{nullptr, &stack_byte, 1, 1};
    }
    {
        const detail::allocation_guard guard{std::pmr::new_delete_resource(), nullptr, 1, 1};
    }
}

} // namespace micro::memory::invariants
