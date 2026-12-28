// SPDX-License-Identifier: AGPL-3.0-only

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <micro/memory/detail/side_table.hpp>
#include <optional>
#include <thread>

namespace micro::memory::detail::side_table
{

namespace
{

class spin_lock_t
{
  public:
    auto lock() noexcept -> void
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
            while (flag_.test(std::memory_order_relaxed))
            {
            }
        }
    }

    auto unlock() noexcept -> void
    {
        flag_.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
};

struct guard_t
{
    explicit guard_t(spin_lock_t& lock) noexcept : lock_(&lock)
    {
        lock_->lock();
    }

    guard_t(const guard_t&) = delete;
    auto operator=(const guard_t&) -> guard_t& = delete;

    ~guard_t()
    {
        lock_->unlock();
    }

    spin_lock_t* lock_;
};

inline constexpr std::size_t kAllocCapacity = 65536;
inline constexpr std::size_t kAllocMask = kAllocCapacity - 1;
inline constexpr std::size_t kCanaryCapacity = 65536;
inline constexpr std::size_t kCanaryMask = kCanaryCapacity - 1;
inline constexpr std::size_t kResourceCapacity = 4096;
inline constexpr std::size_t kRangeCapacity = 4096;
inline constexpr std::size_t kHandlerCapacity = 4096;

struct alloc_entry_t
{
    const void* id = nullptr;
    void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t alignment = 0;
    std::size_t epoch = 0;
    std::size_t canary = 0;
    bool secret = false;
};

struct canary_entry_t
{
    const void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t canary = 0;
};

struct resource_entry_t
{
    const void* id = nullptr;
    std::size_t thread_token = 0;
    std::thread::id owner_tid{};
    bool active = false;
};

struct range_entry_t
{
    const void* begin = nullptr;
    const void* end = nullptr;
};

struct handler_entry_t
{
    void* ptr = nullptr;
    std::size_t bytes = 0;
    void (*release)(segment_t&) noexcept = nullptr;
};

alloc_entry_t g_allocs[kAllocCapacity];
canary_entry_t g_canaries[kCanaryCapacity];
resource_entry_t g_resources[kResourceCapacity];
range_entry_t g_ranges[kRangeCapacity];
handler_entry_t g_handlers[kHandlerCapacity];
std::size_t g_range_count = 0;

spin_lock_t g_alloc_lock;
spin_lock_t g_canary_lock;
spin_lock_t g_resource_lock;
spin_lock_t g_range_lock;
spin_lock_t g_handler_lock;
std::atomic<std::size_t> g_epoch{0};

auto hash_ptr(const void* p) noexcept -> std::size_t
{
    auto x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return static_cast<std::size_t>(x);
}

auto probe_alloc(const void* ptr) noexcept -> std::size_t
{
    const std::size_t start = hash_ptr(ptr) & kAllocMask;
    for (std::size_t step = 0; step < kAllocCapacity; ++step)
    {
        const std::size_t idx = (start + step) & kAllocMask;
        if (g_allocs[idx].id == nullptr || g_allocs[idx].ptr == ptr)
        {
            return idx;
        }
    }
    return kAllocCapacity;
}

auto erase_alloc(std::size_t hole) noexcept -> void
{
    std::size_t i = hole;
    for (;;)
    {
        g_allocs[i] = alloc_entry_t{};
        std::size_t j = i;
        for (;;)
        {
            j = (j + 1) & kAllocMask;
            if (g_allocs[j].id == nullptr)
            {
                return;
            }
            const std::size_t home = hash_ptr(g_allocs[j].ptr) & kAllocMask;
            const std::size_t to_j = (j - i) & kAllocMask;
            const std::size_t from_home = (j - home) & kAllocMask;
            if (from_home >= to_j)
            {
                g_allocs[i] = g_allocs[j];
                i = j;
                break;
            }
        }
    }
}

auto probe_canary(const void* ptr) noexcept -> std::size_t
{
    const std::size_t start = hash_ptr(ptr) & kCanaryMask;
    for (std::size_t step = 0; step < kCanaryCapacity; ++step)
    {
        const std::size_t idx = (start + step) & kCanaryMask;
        if (g_canaries[idx].ptr == nullptr || g_canaries[idx].ptr == ptr)
        {
            return idx;
        }
    }
    return kCanaryCapacity;
}

auto find_resource(const void* id) noexcept -> std::size_t
{
    for (std::size_t i = 0; i < kResourceCapacity; ++i)
    {
        if (g_resources[i].active && g_resources[i].id == id)
        {
            return i;
        }
    }
    return kResourceCapacity;
}

auto find_handler(void* ptr) noexcept -> std::size_t
{
    for (std::size_t i = 0; i < kHandlerCapacity; ++i)
    {
        if (g_handlers[i].ptr == ptr)
        {
            return i;
        }
    }
    return kHandlerCapacity;
}

} // namespace

auto register_resource(const void* id, std::size_t thread_token) noexcept -> void
{
    if (id == nullptr)
    {
        return;
    }
    guard_t guard(g_resource_lock);
    const std::size_t existing = find_resource(id);
    const std::size_t idx = existing < kResourceCapacity ? existing : find_resource(nullptr);
    if (idx == kResourceCapacity)
    {
        return;
    }
    g_resources[idx].id = id;
    g_resources[idx].thread_token = thread_token;
    g_resources[idx].owner_tid = std::this_thread::get_id();
    g_resources[idx].active = true;
}

auto unregister_resource(const void* id) noexcept -> void
{
    if (id == nullptr)
    {
        return;
    }
    guard_t guard(g_resource_lock);
    const std::size_t idx = find_resource(id);
    if (idx < kResourceCapacity)
    {
        g_resources[idx] = resource_entry_t{};
    }
}

auto next_epoch() noexcept -> std::size_t
{
    return g_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
}

auto register_allocation(const void* id, void* ptr, std::size_t bytes, std::size_t alignment,
                         bool secret, std::size_t epoch, std::size_t canary) noexcept -> void
{
    if (id == nullptr || ptr == nullptr)
    {
        return;
    }
#if !defined(MICRO_MEMORY_DEBUG)
    (void)bytes;
    (void)alignment;
    (void)secret;
    (void)epoch;
    (void)canary;
#endif
    guard_t guard(g_alloc_lock);
    const std::size_t idx = probe_alloc(ptr);
    if (idx == kAllocCapacity)
    {
        return;
    }
#if defined(MICRO_MEMORY_DEBUG)
    g_allocs[idx] = alloc_entry_t{id, ptr, bytes, alignment, epoch, canary, secret};
#else
    g_allocs[idx] = alloc_entry_t{id, ptr, 0, 0, 0, 0, false};
#endif
}

auto unregister_allocation(const void* id, void* ptr) noexcept -> void
{
    if (id == nullptr || ptr == nullptr)
    {
        return;
    }
    guard_t guard(g_alloc_lock);
    const std::size_t idx = probe_alloc(ptr);
    if (idx < kAllocCapacity && g_allocs[idx].id == id)
    {
        erase_alloc(idx);
    }
}

auto query_allocation(const void* id, const void* ptr) noexcept -> std::optional<allocation_info_t>
{
    if (id == nullptr || ptr == nullptr)
    {
        return std::nullopt;
    }
    guard_t guard(g_alloc_lock);
    const std::size_t idx = probe_alloc(ptr);
    if (idx < kAllocCapacity && g_allocs[idx].id == id)
    {
        return allocation_info_t{g_allocs[idx].epoch, g_allocs[idx].canary, g_allocs[idx].secret};
    }
    return std::nullopt;
}

auto register_canary(void* ptr, std::size_t bytes, std::size_t canary) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    guard_t guard(g_canary_lock);
    const std::size_t idx = probe_canary(ptr);
    if (idx < kCanaryCapacity)
    {
        g_canaries[idx] = canary_entry_t{ptr, bytes, canary};
    }
}

auto check_canary(const void* ptr, std::size_t canary) noexcept -> bool
{
    if (ptr == nullptr)
    {
        return false;
    }
    guard_t guard(g_canary_lock);
    const std::size_t idx = probe_canary(ptr);
    if (idx == kCanaryCapacity || g_canaries[idx].ptr != ptr)
    {
        return false;
    }
    const canary_entry_t entry = g_canaries[idx];
    if (entry.canary != canary)
    {
        return false;
    }
#if defined(MICRO_MEMORY_DEBUG)
    constexpr std::size_t kWord = sizeof(std::size_t);
    const std::size_t n = entry.bytes < kWord ? entry.bytes : kWord;
    if (n == 0)
    {
        return true;
    }
    const auto expected = static_cast<unsigned char>(entry.canary & 0xFFu);
    const volatile auto* tail = static_cast<const volatile unsigned char*>(ptr) + (entry.bytes - n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (tail[i] != expected)
        {
            return false;
        }
    }
#endif
    return true;
}

auto check_thread_token(const void* id) noexcept -> bool
{
#if defined(MICRO_MEMORY_DEBUG)
    if (id == nullptr)
    {
        return false;
    }
    guard_t guard(g_resource_lock);
    const std::size_t idx = find_resource(id);
    if (idx == kResourceCapacity)
    {
        return true;
    }
    (void)g_resources[idx].thread_token;
    return g_resources[idx].owner_tid == std::this_thread::get_id();
#else
    (void)id;
    return true;
#endif
}

auto register_secret_range(const void* begin, const void* end) noexcept -> void
{
    if (begin == nullptr || end == nullptr || begin >= end)
    {
        return;
    }
    guard_t guard(g_range_lock);
    for (std::size_t i = 0; i < g_range_count; ++i)
    {
        if (g_ranges[i].begin == begin && g_ranges[i].end == end)
        {
            return;
        }
    }
    if (g_range_count < kRangeCapacity)
    {
        g_ranges[g_range_count++] = range_entry_t{begin, end};
    }
}

auto unregister_secret_range(const void* begin, const void* end) noexcept -> void
{
    if (begin == nullptr || end == nullptr)
    {
        return;
    }
    guard_t guard(g_range_lock);
    for (std::size_t i = 0; i < g_range_count; ++i)
    {
        if (g_ranges[i].begin == begin && g_ranges[i].end == end)
        {
            g_ranges[i] = g_ranges[--g_range_count];
            return;
        }
    }
}

auto is_secret_range(const void* ptr) noexcept -> bool
{
    if (ptr == nullptr)
    {
        return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    guard_t guard(g_range_lock);
    for (std::size_t i = 0; i < g_range_count; ++i)
    {
        if (addr >= reinterpret_cast<std::uintptr_t>(g_ranges[i].begin) &&
            addr < reinterpret_cast<std::uintptr_t>(g_ranges[i].end))
        {
            return true;
        }
    }
    return false;
}

auto register_handler_segment(void* ptr, std::size_t bytes,
                              void (*release)(segment_t&) noexcept) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    guard_t guard(g_handler_lock);
    const std::size_t existing = find_handler(ptr);
    const std::size_t idx = existing < kHandlerCapacity ? existing : find_handler(nullptr);
    if (idx < kHandlerCapacity)
    {
        g_handlers[idx] = handler_entry_t{ptr, bytes, release};
    }
}

auto unregister_handler_segment(void* ptr) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    guard_t guard(g_handler_lock);
    const std::size_t idx = find_handler(ptr);
    if (idx < kHandlerCapacity)
    {
        g_handlers[idx] = handler_entry_t{};
    }
}

auto release_handler_segment(segment_t& seg) noexcept -> void
{
    if (seg.data == nullptr)
    {
        return;
    }
    void (*release)(segment_t&) noexcept = nullptr;
    {
        guard_t guard(g_handler_lock);
        const std::size_t idx = find_handler(seg.data);
        if (idx == kHandlerCapacity)
        {
            return;
        }
        release = g_handlers[idx].release;
        g_handlers[idx] = handler_entry_t{};
    }
    if (release != nullptr)
    {
        release(seg);
    }
}

} // namespace micro::memory::detail::side_table
