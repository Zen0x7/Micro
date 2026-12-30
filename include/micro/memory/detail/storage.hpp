// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_STORAGE_HPP
#define MICRO_MEMORY_DETAIL_STORAGE_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <micro/memory/types.hpp>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <type_traits>

namespace micro::memory::detail
{

inline constexpr std::size_t storage_bytes = 1024;
inline constexpr std::size_t kNoIndex = std::numeric_limits<std::size_t>::max();
inline constexpr std::size_t kNameBytes = 32;
inline constexpr std::size_t kHotSlots = 16;

struct core_state_t;
struct core_handle_t;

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

#ifdef MICRO_MEMORY_DEBUG
struct core_debug_counters_t
{
    std::size_t lock_acquisitions = 0;
    std::size_t atomic_acquisitions = 0;
    std::size_t bzero_calls = 0;
    std::size_t mmap_calls = 0;
    std::size_t munmap_calls = 0;
};
#endif

struct hot_alloc_t
{
    std::byte* ptr = nullptr;
    std::size_t charged = 0;
    bool active = false;
};

struct core_handle_identity_t
{
    core_handle_t* parent = nullptr;
    const core_handle_t* id = nullptr;
    std::size_t owner_index = kNoIndex;
    std::size_t epoch = 0;
    std::size_t parent_epoch = 0;
    std::size_t scope_depth = 0;
    sync_kind_t sync_kind = sync_kind_t::single_thread;
    core_owner_kind_t kind = core_owner_kind_t::root;
    bool closed = false;
};

struct core_handle_counters_t
{
    std::size_t bytes_in_use = 0;
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
    std::size_t pending_allocs = 0;
    std::size_t pending_deallocs = 0;
};

struct core_handle_bump_t
{
    std::size_t bump_chunk = kNoIndex;
    std::size_t bump_offset = 0;
    std::size_t bump_generation = 0;
    std::size_t secret_head = kNoIndex;
};

// Private hot-path cache: lives inside this resource's own storage and is
// touched ONLY by the owning thread (no lock, no atomic, no shared state).
// Budget headroom is reserved on the cold path and published to root-owned
// hot_publish state so other threads never access these stack fields.
struct core_handle_hot_t
{
    std::byte* hot_data = nullptr;
    std::size_t hot_chunk = kNoIndex;
    std::size_t hot_capacity = 0;
    std::size_t hot_cursor = 0;
    std::size_t hot_live = 0;
    std::size_t hot_reserved = 0;
    std::array<hot_alloc_t, kHotSlots> hot_slots{};
};

// Per-resource handle stored directly in its typed storage; no byte-array
// placement or pointer casting. Owned by the storage's enclosing resource.
struct core_handle_t
{
    core_state_t* root = nullptr;
    std::array<char, kNameBytes> name{};
    std::size_t budget = 0;
    bool initialized = false;
    core_handle_identity_t identity{};
    core_handle_counters_t counters{};
    core_handle_bump_t bump{};
    core_handle_hot_t hot{};
#ifdef MICRO_MEMORY_DEBUG
    core_debug_counters_t final_counters{};
#endif
};

static_assert(sizeof(core_handle_t) <= storage_bytes);
static_assert(std::is_trivially_destructible_v<core_handle_t>);
static_assert(std::is_trivially_copyable_v<core_handle_t>);

auto core_rebind(core_handle_t& handle, const core_handle_t* new_id) noexcept -> void;
auto cleanup_thread_handle(core_handle_t& handle) noexcept -> void;
auto cleanup_scope_handle(core_handle_t& handle) noexcept -> void;

enum class guard_kind_t : std::uint8_t
{
    thread,
    scope
};

// Owner of a resource handle, specialized at compile time by cleanup kind. Its
// destructor releases the handle and its move constructor rebinds the handle to
// the new resource address, so class templates that hold it need neither a
// custom move constructor nor a custom virtual destructor.
template <guard_kind_t Kind> class handle_guard_t
{
  public:
    handle_guard_t() noexcept = default;

    handle_guard_t(const handle_guard_t&) = delete;
    auto operator=(const handle_guard_t&) -> handle_guard_t& = delete;
    handle_guard_t(handle_guard_t&& other) noexcept : handle_(other.handle_)
    {
        other.handle_ = core_handle_t{};
        if (handle_.initialized)
        {
            core_rebind(handle_, &handle_);
        }
    }
    auto operator=(handle_guard_t&&) -> handle_guard_t& = delete;

    ~handle_guard_t() noexcept
    {
        if constexpr (Kind == guard_kind_t::thread)
        {
            cleanup_thread_handle(handle_);
        }
        else
        {
            cleanup_scope_handle(handle_);
        }
    }

    [[nodiscard]] auto handle() noexcept -> core_handle_t&
    {
        return handle_;
    }

    [[nodiscard]] auto handle() const noexcept -> const core_handle_t&
    {
        return handle_;
    }

    auto init_handle() noexcept -> core_handle_t&
    {
        handle_ = core_handle_t{};
        return handle_;
    }

  private:
    alignas(std::max_align_t) core_handle_t handle_{};
};

struct no_sync_t
{
};

template <memory_policy Policy> struct sync_members;

template <> struct sync_members<single_thread_t> : no_sync_t
{
};

template <> struct sync_members<lock_free_t>
{
    std::atomic<std::size_t> producer_seq{0};
    std::atomic<std::size_t> consumer_seq{0};
    std::atomic_flag spin;
    std::atomic<std::thread::id> spin_owner;
    std::atomic_flag side_spin;
};

template <> struct sync_members<thread_safe_t>
{
    std::mutex mutex;
    std::mutex side_mutex;
    std::shared_mutex shared_mutex;
};

template <class T> struct is_lock_or_atomic : std::false_type
{
};

template <class T> struct is_lock_or_atomic<std::atomic<T>> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::atomic_flag> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::mutex> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::shared_mutex> : std::true_type
{
};

template <class T> inline constexpr bool is_lock_or_atomic_v = is_lock_or_atomic<T>::value;

struct spsc_ring_t
{
    static constexpr std::size_t kCapacity = 16;
    static constexpr std::size_t kMask = kCapacity - 1;

    std::pmr::memory_resource* parent = nullptr;
    std::array<segment_t, kCapacity> slots{};
};

static_assert(sizeof(spsc_ring_t) <= storage_bytes);

template <memory_policy Policy> struct process_memory_storage : sync_members<Policy>
{
    core_handle_t handle{};
};

template <memory_policy Policy> struct region_storage : sync_members<Policy>
{
    core_handle_t handle{};
};

template <memory_policy Policy> struct thread_memory_storage : sync_members<Policy>
{
    core_handle_t handle{};
};

template <memory_policy Policy> struct scoped_memory_storage : sync_members<Policy>
{
    core_handle_t handle{};
};

template <memory_policy Policy> struct spsc_chunk_queue_storage : sync_members<Policy>
{
    core_handle_t handle{};
    spsc_ring_t ring{};
};

template <class Storage> auto core_handle_of(Storage& storage) noexcept -> core_handle_t&
{
    return storage.handle;
}

template <class Storage>
auto core_handle_of(const Storage& storage) noexcept -> const core_handle_t&
{
    return storage.handle;
}

template <class Storage> auto init_core_handle(Storage& storage) noexcept -> core_handle_t&
{
    storage.handle = core_handle_t{};
    return storage.handle;
}

template <class S>
concept no_lock_no_atomic_storage = !is_lock_or_atomic_v<S> && std::is_base_of_v<no_sync_t, S> &&
                                    std::is_trivially_copyable_v<decltype(S::handle)>;

static_assert(std::is_empty_v<sync_members<single_thread_t>>);
static_assert(!is_lock_or_atomic_v<sync_members<single_thread_t>>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::producer_seq)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::consumer_seq)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::spin)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::spin_owner)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::side_spin)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<thread_safe_t>::mutex)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<thread_safe_t>::side_mutex)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<thread_safe_t>::shared_mutex)>);
static_assert(no_lock_no_atomic_storage<process_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<region_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<thread_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<scoped_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<spsc_chunk_queue_storage<single_thread_t>>);

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_STORAGE_HPP
