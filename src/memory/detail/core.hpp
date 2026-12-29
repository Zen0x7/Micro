// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_CORE_HPP
#define MICRO_MEMORY_DETAIL_CORE_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <span>
#include <string_view>
#include <strings.h>
#include <sys/mman.h>
#include <thread>
#include <type_traits>
#include <utility>
#include <unistd.h>

namespace micro::memory::detail
{

inline constexpr std::size_t kNoIndex = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t kNoOffset = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t kNameBytes = 32;
inline constexpr std::size_t kMinClassBytes = 16;
inline constexpr std::size_t kLoadPercent = 70;
inline constexpr std::size_t kPercent = 100;
inline constexpr std::uint64_t kHashMixOne = 0xff51afd7ed558ccdULL;
inline constexpr std::uint64_t kHashMixTwo = 0xc4ceb9fe1a85ec53ULL;
inline constexpr std::uint64_t kCanaryMixOne = 0x9E3779B97F4A7C15ULL;
inline constexpr std::uint64_t kCanaryMixTwo = 0xBF58476D1CE4E5B9ULL;
inline constexpr std::size_t kHashShift = 33;
inline constexpr unsigned char kCanaryMaskByte = 0xFFU;
inline constexpr std::size_t kMinInitialCapacity = 16;
inline constexpr std::size_t kHotSlots = 16;
inline constexpr std::size_t kHotCacheBytes = 8 << 10;
inline constexpr std::size_t kHotAtomicSlots = 64;
inline constexpr std::size_t kCacheLineBytes = 64;

[[nodiscard]] inline auto needs_growth(std::size_t used, std::size_t capacity) noexcept -> bool
{
    return capacity == 0 || (used + 1) * kPercent > capacity * kLoadPercent;
}

struct core_state_t;
struct core_handle_t;

template <class T>
struct mmap_array_t
{
    T* data = nullptr;
    std::size_t bytes = 0;
    std::size_t capacity = 0;
    std::size_t used = 0;
};

[[nodiscard]] constexpr auto align_up(std::size_t value, std::size_t alignment) noexcept
    -> std::size_t
{
    return (value + (alignment - 1)) & ~(alignment - 1);
}

[[nodiscard]] inline auto hash_word(std::uintptr_t value) noexcept -> std::size_t
{
    auto mixed = static_cast<std::uint64_t>(value);
    mixed ^= mixed >> kHashShift;
    mixed *= kHashMixOne;
    mixed ^= mixed >> kHashShift;
    mixed *= kHashMixTwo;
    mixed ^= mixed >> kHashShift;
    return static_cast<std::size_t>(mixed);
}

[[nodiscard]] inline auto ptr_addr(const void* ptr) noexcept -> std::uintptr_t
{
    return std::bit_cast<std::uintptr_t>(ptr);
}

[[nodiscard]] inline auto addr_ptr(std::uintptr_t addr) noexcept -> void*
{
    return std::bit_cast<void*>(addr);
}

[[nodiscard]] inline auto byte_slice(std::byte* base, std::size_t length, std::size_t offset,
                                     std::size_t count) noexcept -> std::span<std::byte>
{
    return std::span<std::byte>(base, length).subspan(offset, count);
}

[[nodiscard]] inline auto byte_end(std::byte* base, std::size_t length) noexcept -> std::byte*
{
    return std::to_address(std::span<std::byte>(base, length).end());
}

[[nodiscard]] inline auto const_byte_end(const void* base, std::size_t length) noexcept
    -> const void*
{
    return std::to_address(
        std::span<const std::byte>(static_cast<const std::byte*>(base), length).end());
}

template <class T> inline auto checked_at(mmap_array_t<T>& array, std::size_t index) noexcept -> T&
{
    if (index >= array.capacity)
    {
        std::abort();
    }
    return std::span<T>(array.data, array.capacity)[index];
}

template <class T>
inline auto checked_at(const mmap_array_t<T>& array, std::size_t index) noexcept -> const T&
{
    if (index >= array.capacity)
    {
        std::abort();
    }
    return std::span<const T>(array.data, array.capacity)[index];
}

enum class core_owner_kind_t : std::uint8_t
{
    root,
    region,
    thread,
    scope
};

enum class sync_kind_t : std::uint8_t
{
    single_thread,
    lock_free,
    thread_safe
};

enum class path_t : std::uint8_t
{
    slab,
    bump,
    large,
    huge,
    handler
};

struct pool_t
{
    std::size_t active_head = kNoIndex;
    std::size_t cached_head = kNoIndex;
    std::size_t class_bytes = 0;
    std::size_t base_alignment = 0;
    std::size_t slabs = 0;
    std::size_t free_slots = 0;
    bool secret = false;
    bool initialized = false;
};

struct chunk_t
{
    std::byte* data = nullptr;
    std::byte* map_base = nullptr;
    std::size_t bytes = 0;
    std::size_t map_len = 0;
    std::size_t alignment = 0;
    std::size_t pool_index = kNoIndex;
    std::size_t class_index = kNoIndex;
    std::size_t slab_head = kNoIndex;
    std::size_t slab_count = 0;
    std::size_t empty_slabs = 0;
    std::size_t segment_count = 0;
    std::size_t free_segments = 0;
    std::size_t want = 0;
    std::size_t range_index = kNoIndex;
    std::size_t bump_used = 0;
    std::size_t in_use = 0; // bytes of map_len currently charged to bytes_in_use
    std::size_t bump_generation = 0;
    std::size_t hot_owner = kNoIndex;
    std::size_t bump_next = kNoIndex;
    std::size_t next_free = kNoIndex;
    std::size_t prev_cached = kNoIndex;
    std::size_t next_cached = kNoIndex;
    segment_origin_t origin = segment_origin_t::root_chunk;
    bool secret = false;
    bool cached = false;
    bool active = false;
};

struct slab_t
{
    std::byte* data = nullptr;
    std::size_t bytes = 0;
    std::size_t slot_bytes = 0;
    std::size_t slot_count = 0;
    std::size_t free_count = 0;
    std::size_t free_head = kNoOffset;
    std::size_t class_index = 0;
    std::size_t pool_index = kNoIndex;
    std::size_t chunk_index = kNoIndex;
    std::size_t prev_active = kNoIndex;
    std::size_t next_active = kNoIndex;
    std::size_t chunk_next = kNoIndex;
    bool secret = false;
    bool linked = false;
    bool active = false;
};

struct large_seg_t
{
    std::byte* base = nullptr;
    std::size_t bytes = 0;
    std::size_t chunk_index = kNoIndex;
    std::size_t next_free = kNoIndex;
    bool in_use = false;
    bool active = false;
    bool secret = false;
};

struct large_bucket_t
{
    std::size_t want = 0;
    std::size_t head = kNoIndex;
    std::size_t count = 0;
    bool secret = false;
    bool active = false;
    bool tombstone = false;
};

struct record_t
{
    std::uintptr_t ptr = 0;
    std::size_t owner_index = kNoIndex;
    std::size_t owner_epoch = 0;
    std::size_t requested = 0;
    std::size_t charged = 0;
    std::size_t alignment = 0;
    std::size_t epoch = 0;
    std::size_t canary = 0;
    std::size_t slab_index = kNoIndex;
    std::size_t seg_index = kNoIndex;
    std::size_t chunk_index = kNoIndex;
    std::size_t handler_index = kNoIndex;
    std::size_t next_secret = kNoIndex;
    std::size_t prev_secret = kNoIndex;
    std::size_t next_owner = kNoIndex;
    std::size_t prev_owner = kNoIndex;
    path_t path = path_t::slab;
    bool secret = false;
    bool occupied = false;
};

struct handler_rec_t
{
    void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t alignment = 0;
    bool secret = false;
    bool active = false;
    bool tombstone = false;
    void (*release)(segment_t&) noexcept = nullptr;
};

// Sorted, non-overlapping secret address range in the root's compact table.
struct secret_range_t
{
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
};

struct owner_rec_t
{
    const void* id = nullptr;
    core_handle_t* handle = nullptr;
    std::thread::id owner_tid;
    std::size_t epoch = 0;
    std::size_t record_head = kNoIndex;
    core_owner_kind_t kind = core_owner_kind_t::root;
    bool active = false;
    bool tombstone = false;
};

struct id_entry_t
{
    const void* id = nullptr;
    std::size_t owner_index = kNoIndex;
    bool active = false;
    bool tombstone = false;
};

struct alloc_entry_t
{
    const void* id = nullptr;
    void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t alignment = 0;
    std::size_t epoch = 0;
    std::size_t canary = 0;
    bool secret = false;
    bool active = false;
    bool tombstone = false;
};

struct canary_entry_t
{
    const void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t canary = 0;
    bool active = false;
    bool tombstone = false;
};

struct secret_slot_t
{
    std::size_t slab_index = kNoIndex;
    std::size_t offset = 0;
};

struct core_handle_t;

// Root-owned stable slot for one owner's published hot state. Slots are inline
// in the root's mmap'd core_state_t (never relocated), so hot paths publish
// with atomics while cold paths read them under the root lock. No thread ever
// reads or writes another thread's stack core_handle_t hot fields.
struct alignas(kCacheLineBytes) hot_owner_atomic_t
{
    std::atomic<std::size_t> live_bytes{0};
    std::atomic<std::size_t> pending_allocs{0};
    std::atomic<std::size_t> pending_deallocs{0};
    std::size_t reserved_bytes = 0; // root-lock only
};

#if defined(MICRO_MEMORY_DEBUG)
// Core-owned instrumentation counters; no globals. Counts synchronization
// acquisitions (mutex lock, spin test_and_set), mapping syscalls and
// unoptimisable zeroing calls. Atomic so publishing before a lock or after
// unlock is race-free. Publication stores to hot_owner_atomic_t are not
// acquisitions.
struct core_debug_counters_t
{
    std::size_t lock_acquisitions = 0;
    std::size_t atomic_acquisitions = 0;
    std::size_t bzero_calls = 0;
    std::size_t mmap_calls = 0;
    std::size_t munmap_calls = 0;
};

struct core_debug_counters_atomic_t
{
    std::atomic<std::size_t> lock_acquisitions{0};
    std::atomic<std::size_t> atomic_acquisitions{0};
    std::atomic<std::size_t> bzero_calls{0};
    std::atomic<std::size_t> mmap_calls{0};
    std::atomic<std::size_t> munmap_calls{0};

    [[nodiscard]] auto snapshot() const noexcept -> core_debug_counters_t
    {
        return {.lock_acquisitions = lock_acquisitions.load(std::memory_order_relaxed),
                .atomic_acquisitions = atomic_acquisitions.load(std::memory_order_relaxed),
                .bzero_calls = bzero_calls.load(std::memory_order_relaxed),
                .mmap_calls = mmap_calls.load(std::memory_order_relaxed),
                .munmap_calls = munmap_calls.load(std::memory_order_relaxed)};
    }
};
#endif

struct core_state_t
{
    core_handle_t* root_handle = nullptr;
    memory_config_t config{};
    void* sync_storage = nullptr;
    std::size_t sync_bytes = 0;
    sync_kind_t sync_kind = sync_kind_t::single_thread;
    std::size_t root_mmap_bytes = 0;
    std::size_t page_size = 0;
    std::size_t epoch_counter = 0;
    std::size_t live_children = 0;
    std::size_t next_chunk_bytes = 0;

    mmap_array_t<std::size_t> classes{};
    mmap_array_t<pool_t> pools{};
    mmap_array_t<chunk_t> chunks{};
    mmap_array_t<slab_t> slabs{};
    mmap_array_t<large_seg_t> segments{};
    mmap_array_t<large_bucket_t> large_buckets{};
    mmap_array_t<record_t> records{};
    mmap_array_t<handler_rec_t> handlers{};
    mmap_array_t<handler_rec_t> side_handlers{};
    mmap_array_t<secret_range_t> ranges{};
    mmap_array_t<owner_rec_t> owners{};
    std::array<hot_owner_atomic_t, kHotAtomicSlots> hot_atomics{};
    mmap_array_t<id_entry_t> id_map{};
    mmap_array_t<alloc_entry_t> debug_allocs{};
    mmap_array_t<canary_entry_t> debug_canaries{};
    mmap_array_t<secret_slot_t> secret_slots{};
    mmap_array_t<std::size_t> free_chunks{};
    mmap_array_t<std::size_t> free_slabs{};
    mmap_array_t<std::size_t> free_segments{};
    mmap_array_t<std::size_t> free_owners{};

    std::size_t bytes_mmap = 0;
    std::size_t bytes_in_use = 0;
    std::size_t bytes_cached = 0;
    std::size_t metadata_bytes = 0;
    std::size_t heap_bytes = 0;
    std::size_t peak_resident = 0;
    std::size_t chunk_count = 0;
    std::size_t slab_count = 0;
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
#if defined(MICRO_MEMORY_DEBUG)
    core_debug_counters_atomic_t debug_counters{};
#endif
};

struct hot_alloc_t
{
    void* ptr = nullptr;
    std::size_t charged = 0;
    bool active = false;
};

struct core_handle_t
{
    core_state_t* root = nullptr;
    core_handle_t* parent = nullptr;
    const void* id = nullptr;
    std::size_t owner_index = kNoIndex;
    std::size_t epoch = 0;
    std::size_t parent_epoch = 0;
    std::size_t scope_depth = 0;
    std::size_t budget = 0;
    std::size_t bytes_in_use = 0;
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
    std::size_t bump_chunk = kNoIndex;
    std::size_t bump_offset = 0;
    std::size_t bump_generation = 0;
    std::size_t secret_head = kNoIndex;
    std::array<char, kNameBytes> name{};
    // Private hot-path cache: lives inside this resource's own storage and is
    // touched ONLY by the owning thread (no lock, no atomic, no shared state).
    // Budget headroom is reserved on the cold path and published to root-owned
    // hot_publish state so other threads never access these stack fields.
    std::byte* hot_data = nullptr;
    std::size_t hot_chunk = kNoIndex;
    std::size_t hot_capacity = 0;
    std::size_t hot_cursor = 0;
    std::size_t hot_live = 0;
    std::size_t hot_reserved = 0;
    std::size_t pending_allocs = 0;
    std::size_t pending_deallocs = 0;
    std::array<hot_alloc_t, kHotSlots> hot_slots{};
    sync_kind_t sync_kind = sync_kind_t::single_thread;
    core_owner_kind_t kind = core_owner_kind_t::root;
    bool closed = false;
    bool initialized = false;
#if defined(MICRO_MEMORY_DEBUG)
    core_debug_counters_t final_counters{};
#endif
};

inline constexpr std::size_t kLockFreeOwnershipBudget = 64;

// Core state is root-owned: the root's compile-time Policy selects its
// synchronization. single_thread_t takes no lock; lock_free_t transfers
// ownership with a bounded atomic acquisition (atomics only, no unbounded spin
// and no mutex); thread_safe_t uses the root's recursive_mutex. A child
// resource never inherits the root's lock on its private hot path. Contention
// beyond the bounded budget is a hard contract violation, never a silent
// fallback to a locked path.
class spin_guard_t
{
  public:
    explicit spin_guard_t(core_state_t& state) noexcept
        : sync_(*std::launder(static_cast<sync_members<lock_free_t>*>(state.sync_storage))),
          held_(acquire(state))
    {
    }

    spin_guard_t(const spin_guard_t&) = delete;
    auto operator=(const spin_guard_t&) -> spin_guard_t& = delete;
    spin_guard_t(spin_guard_t&&) = delete;
    auto operator=(spin_guard_t&&) -> spin_guard_t& = delete;

    ~spin_guard_t()
    {
        if (held_)
        {
            sync_.spin.clear(std::memory_order_release);
        }
    }

  private:
    [[nodiscard]] auto acquire(core_state_t& state) noexcept -> bool
    {
        for (std::size_t attempt = 0; attempt < kLockFreeOwnershipBudget; ++attempt)
        {
#if defined(MICRO_MEMORY_DEBUG)
            state.debug_counters.atomic_acquisitions.fetch_add(1, std::memory_order_relaxed);
#endif
            if (!sync_.spin.test_and_set(std::memory_order_acquire))
            {
#if defined(MICRO_MEMORY_DEBUG)
                state.debug_counters.lock_acquisitions.fetch_add(1, std::memory_order_relaxed);
#endif
                sync_.spin_owner.store(std::this_thread::get_id(), std::memory_order_release);
                return true;
            }
        }
        std::abort();
    }

    sync_members<lock_free_t>& sync_;
    bool held_;
};

static_assert(sizeof(core_handle_t) <= storage_bytes);
static_assert(std::is_trivially_destructible_v<core_handle_t>);
static_assert(std::is_trivially_copyable_v<core_handle_t>);

[[nodiscard]] inline auto total_mapped(const core_state_t& state) noexcept -> std::size_t
{
    return state.bytes_mmap + state.metadata_bytes;
}

inline auto map_bytes(core_state_t& state, std::size_t length) noexcept -> void*
{
    const std::size_t mapped = total_mapped(state) + state.heap_bytes;
    if (length == 0 || mapped >= state.config.max_rss_bytes ||
        length > state.config.max_rss_bytes - mapped)
    {
        return nullptr;
    }
    void* base = ::mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                        0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
#if defined(MICRO_MEMORY_DEBUG)
    state.debug_counters.mmap_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    state.metadata_bytes += length;
    return base;
}

inline auto map_pool_bytes(core_state_t& state, std::size_t length) noexcept -> void*
{
    const std::size_t mapped = total_mapped(state) + state.heap_bytes;
    if (length == 0 || mapped >= state.config.max_rss_bytes ||
        length > state.config.max_rss_bytes - mapped)
    {
        return nullptr;
    }
    void* base = ::mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                        0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
#if defined(MICRO_MEMORY_DEBUG)
    state.debug_counters.mmap_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    state.bytes_mmap += length;
    return base;
}

inline auto unmap_bytes(core_state_t& state, void* base, std::size_t length) noexcept -> void
{
    if (base == nullptr || length == 0)
    {
        return;
    }
    if (length > state.metadata_bytes)
    {
        std::abort();
    }
    (void)::munmap(base, length);
#if defined(MICRO_MEMORY_DEBUG)
    state.debug_counters.munmap_calls.fetch_add(1, std::memory_order_relaxed);
#endif
    state.metadata_bytes -= length;
}

template <std::size_t InitialCapacity, class T>
inline auto array_reserve(core_state_t& state, mmap_array_t<T>& array,
                          std::size_t needed) noexcept -> bool
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (needed <= array.capacity)
    {
        return true;
    }
    std::size_t grown = array.capacity == 0 ? InitialCapacity : array.capacity;
    const std::size_t factor = state.config.growth_factor > 1 ? state.config.growth_factor : 2;
    while (grown < needed)
    {
        if (grown > (std::numeric_limits<std::size_t>::max() / factor))
        {
            return false;
        }
        grown *= factor;
    }
    const std::size_t elem_bytes = sizeof(T);
    if (grown > std::numeric_limits<std::size_t>::max() / elem_bytes)
    {
        return false;
    }
    const std::size_t length = grown * elem_bytes;
    void* fresh = map_bytes(state, length);
    if (fresh == nullptr)
    {
        return false;
    }
    if (array.data != nullptr && array.capacity != 0)
    {
        const std::size_t copy_bytes = std::min(array.capacity, grown) * elem_bytes;
        std::memcpy(fresh, array.data, copy_bytes);
    }
    if (array.data != nullptr)
    {
        unmap_bytes(state, array.data, array.bytes);
    }
    array.data = static_cast<T*>(fresh);
    array.bytes = length;
    array.capacity = grown;
    return true;
}

template <class T, class Inserter>
inline auto grow_hash(core_state_t& state, mmap_array_t<T>& table, std::size_t new_capacity,
                      Inserter insert_entry) noexcept -> bool
{
    if (new_capacity > std::numeric_limits<std::size_t>::max() / sizeof(T))
    {
        return false;
    }
    const std::size_t length = new_capacity * sizeof(T);
    void* fresh = map_bytes(state, length);
    if (fresh == nullptr)
    {
        return false;
    }
    mmap_array_t<T> fresh_table{static_cast<T*>(fresh), length, new_capacity, 0};
    for (auto& slot : std::span<T>(fresh_table.data, new_capacity))
    {
        slot = T{};
    }
    for (std::size_t idx = 0; idx < table.capacity; ++idx)
    {
        const T& entry = checked_at(table, idx);
        if (entry.active)
        {
            insert_entry(fresh_table, entry);
        }
    }
    if (table.data != nullptr)
    {
        unmap_bytes(state, table.data, table.bytes);
    }
    table = fresh_table;
    return true;
}

inline auto secure_zero(core_state_t& state, void* ptr, std::size_t length) noexcept -> void
{
    if (ptr == nullptr || length == 0)
    {
        return;
    }
#if defined(MICRO_MEMORY_DEBUG)
    state.debug_counters.bzero_calls.fetch_add(1, std::memory_order_relaxed);
#endif
#if defined(__GLIBC__)
    ::explicit_bzero(ptr, length);
#else
    volatile auto* target = static_cast<volatile unsigned char*>(ptr);
    for (std::size_t idx = 0; idx < length; ++idx)
    {
        target[idx] = 0;
    }
    asm volatile("" : : "r"(ptr) : "memory");
#endif
}

inline auto debug_poison(std::span<std::byte> region, std::size_t canary) noexcept -> void
{
#if defined(MICRO_MEMORY_DEBUG)
    const std::size_t width = sizeof(std::size_t);
    const std::size_t count = region.size() < width ? region.size() : width;
    if (count == 0)
    {
        return;
    }
    const auto fill = static_cast<std::byte>(canary & kCanaryMaskByte);
    for (auto& byte : region.subspan(region.size() - count))
    {
        byte = fill;
    }
#else
    (void)region;
    (void)canary;
#endif
}

auto core_thread_token() noexcept -> std::size_t;

template <memory_policy Policy>
auto core_init_checked(core_handle_t& handle, const memory_config_t& cfg, const void* owner_id,
                       std::string_view name, std::size_t budget, core_owner_kind_t kind,
                       core_handle_t* parent) noexcept -> std::expected<void, memory_error_t>;

template <memory_policy Policy>
auto core_init(core_handle_t& handle, const memory_config_t& cfg, const void* owner_id,
               std::string_view name, std::size_t budget, core_owner_kind_t kind,
               core_handle_t* parent) noexcept -> bool;

auto core_rebind(core_handle_t& handle, const void* new_id) noexcept -> void;
auto core_unregister(core_handle_t& handle) noexcept -> void;
auto core_allocate(core_handle_t& handle, std::size_t bytes, std::size_t alignment,
                   bool secret) noexcept -> std::expected<void*, memory_error_t>;
auto core_deallocate(core_handle_t& handle, void* ptr, std::size_t bytes,
                     std::size_t alignment) noexcept -> std::expected<void, memory_error_t>;
auto core_scope_reset(core_handle_t& handle) noexcept -> std::expected<void, memory_error_t>;
auto core_stats(const core_handle_t& handle) noexcept -> memory_stats_t;
auto core_close(core_handle_t& handle) noexcept -> void;
auto core_shutdown(core_handle_t& handle) noexcept -> void;
auto core_check_reconciliation(const core_handle_t& handle) noexcept -> bool;
auto core_check_parent_epoch(const core_handle_t& handle) noexcept -> bool;
#if defined(MICRO_MEMORY_DEBUG)
auto core_debug_counters(const core_handle_t& handle) noexcept -> core_debug_counters_t;
#endif

auto core_munmap(core_state_t& state, std::size_t chunk_index) noexcept -> void;
auto core_register_secret_range(core_handle_t& handle, const void* begin,
                                const void* end) noexcept -> void;
auto core_unregister_secret_range(core_handle_t& handle, const void* begin,
                                  const void* end) noexcept -> void;
auto core_is_secret_address(const core_handle_t& handle, const void* ptr) noexcept -> bool;

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_CORE_HPP
