// SPDX-License-Identifier: AGPL-3.0-only

#include "core.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <functional>
#include <limits>
#include <micro/memory/detail/side_table.hpp>
#include <mutex>
#include <optional>
#include <span>
#include <sys/mman.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace micro::memory::detail
{

namespace
{

inline constexpr std::size_t kDefaultPageBytes = 4096;
inline constexpr std::size_t kInitialClasses = 16;
inline constexpr std::size_t kInitialChunks = 8;
inline constexpr std::size_t kInitialSlabs = 16;
inline constexpr std::size_t kInitialSegments = 8;
inline constexpr std::size_t kInitialBuckets = 8;
inline constexpr std::size_t kInitialRecords = 32;
inline constexpr std::size_t kInitialOwners = 8;
inline constexpr std::size_t kInitialIdMap = 16;
inline constexpr std::size_t kInitialRanges = 8;
inline constexpr std::size_t kInitialSecretSlots = 16;
inline constexpr std::size_t kTwo = 2;
inline constexpr std::size_t kWordBytes = sizeof(std::size_t);
inline constexpr std::size_t kNameLimit = kNameBytes - 1;
inline constexpr std::size_t kCanaryByteBits = 8;
inline constexpr std::size_t kWordBits = 64;
inline constexpr std::size_t kChunkBudgetSlots = 32;
// Every size class and pool segment is at least kMinClassBytes aligned; the
// base alignment must never drop below it just because max_align_t is smaller
// on the target ABI (e.g. 8 bytes on s390x/armv7/ppc64le/riscv64).
inline constexpr std::size_t kBaseAlignment = alignof(std::max_align_t) > kMinClassBytes
                                                  ? alignof(std::max_align_t)
                                                  : kMinClassBytes;

auto release_root_arrays(core_state_t& state) noexcept -> void;

template <memory_policy Policy> [[nodiscard]] constexpr auto sync_kind_of() noexcept -> sync_kind_t
{
    using enum sync_kind_t;
    if constexpr (std::same_as<Policy, single_thread_t>)
    {
        return single_thread;
    }
    else if constexpr (std::same_as<Policy, lock_free_t>)
    {
        return lock_free;
    }
    else
    {
        return thread_safe;
    }
}

// Shared core state is protected by the root's compile-time policy, never by a
// child's policy. A single_thread_t or lock_free_t child takes no root mutex.
class root_lock_t
{
  public:
    explicit root_lock_t(core_state_t& state) noexcept
        : spin_(make_spin(state)), lock_(make_lock(state))
    {
    }

    root_lock_t(const root_lock_t&) = delete;
    auto operator=(const root_lock_t&) -> root_lock_t& = delete;
    root_lock_t(root_lock_t&&) = delete;
    auto operator=(root_lock_t&&) -> root_lock_t& = delete;
    ~root_lock_t() = default;

  private:
    [[nodiscard]] static auto make_spin(core_state_t& state) noexcept -> std::optional<spin_guard_t>
    {
        using enum sync_kind_t;
        if (state.root.sync_kind == lock_free)
        {
            return std::optional<spin_guard_t>(std::in_place, state);
        }
        return std::nullopt;
    }

    [[nodiscard]] static auto make_lock(core_state_t& state) noexcept
        -> std::optional<std::unique_lock<std::mutex>>
    {
        using enum sync_kind_t;
        if (state.root.sync_kind != thread_safe)
        {
            return std::nullopt;
        }
        auto& sync = *state.root.thread_safe_sync;
#ifdef MICRO_MEMORY_DEBUG
        state.counters.debug_counters.lock_acquisitions.fetch_add(1);
#endif
        return std::optional<std::unique_lock<std::mutex>>(std::in_place, sync.mutex);
    }

    std::optional<spin_guard_t> spin_;
    std::optional<std::unique_lock<std::mutex>> lock_;
};

[[nodiscard]] auto native_page_size() noexcept -> std::size_t
{
    const long value = ::sysconf(_SC_PAGESIZE);
    return value > 0 ? static_cast<std::size_t>(value) : kDefaultPageBytes;
}

[[nodiscard]] auto total_resident(const core_state_t& state) noexcept -> std::size_t
{
    return state.counters.bytes_mmap + state.counters.heap_bytes;
}

// Hard RSS ceiling: mapped pool bytes + mapped metadata + handler-supplied heap.
[[nodiscard]] auto total_accounted(const core_state_t& state) noexcept -> std::size_t
{
    return total_mapped(state) + state.counters.heap_bytes;
}

auto update_peak(core_state_t& state) noexcept -> void
{
    state.counters.peak_resident = std::max(state.counters.peak_resident, total_resident(state));
}

[[nodiscard]] auto is_reconciled(const core_state_t& state) noexcept -> bool
{
    return state.counters.bytes_in_use <= state.counters.bytes_mmap &&
           state.counters.bytes_in_use + state.counters.bytes_cached == state.counters.bytes_mmap &&
           total_resident(state) == state.counters.bytes_mmap + state.counters.heap_bytes &&
           total_accounted(state) <= state.config.max_rss_bytes;
}

auto check_owner_lists(const core_state_t& state) noexcept -> bool
{
    for (std::size_t owner_idx = 0; owner_idx < state.arrays.owners.capacity; ++owner_idx)
    {
        const auto& owner = checked_at(state.arrays.owners, owner_idx);
        if (!owner.active)
        {
            continue;
        }
        std::size_t cursor = owner.record_head;
        std::size_t prev = kNoIndex;
        std::size_t steps = 0;
        while (cursor != kNoIndex)
        {
            if (cursor >= state.arrays.records.capacity || steps > state.arrays.records.capacity)
            {
                return false;
            }
            const auto& rec = checked_at(state.arrays.records, cursor);
            if (!rec.occupied || rec.owner_epoch == 0 || rec.owner_index != owner_idx ||
                rec.prev_owner != prev)
            {
                return false;
            }
            prev = cursor;
            cursor = rec.next_owner;
            ++steps;
        }
    }
    return true;
}

auto debug_reconcile(const core_handle_t& handle) noexcept -> void
{
#ifdef MICRO_MEMORY_DEBUG
    if (handle.root == nullptr)
    {
        return;
    }
    if (!is_reconciled(*handle.root) || !check_owner_lists(*handle.root))
    {
        std::abort();
    }
#else
    (void)handle;
#endif
}

auto push_index(mmap_array_t<std::size_t>& stack, std::size_t index) noexcept -> bool
{
    if (stack.used >= stack.capacity)
    {
        return false;
    }
    checked_at(stack, stack.used) = index;
    stack.used += 1;
    return true;
}

template <std::size_t Capacity>
auto push_index_grow(core_state_t& state, mmap_array_t<std::size_t>& stack,
                     std::size_t index) noexcept -> void
{
    if (!array_reserve<Capacity>(state, stack, stack.used + 1))
    {
        std::abort();
    }
    (void)push_index(stack, index);
}

auto pop_index(mmap_array_t<std::size_t>& stack, std::size_t& out) noexcept -> bool
{
    if (stack.used == 0)
    {
        return false;
    }
    stack.used -= 1;
    out = checked_at(stack, stack.used);
    return true;
}

auto copy_name(std::array<char, kNameBytes>& dst, std::string_view src) noexcept -> void
{
    const std::size_t count = std::min(src.size(), kNameLimit);
    auto target = std::span<char>(dst.data(), dst.size());
    for (std::size_t idx = 0; idx < count; ++idx)
    {
        target[idx] = src[idx];
    }
    target[count] = '\0';
}

// Root-owned stable hot-accounting slots, inline in core_state_t so slot
// addresses never change while other threads publish atomically.
[[nodiscard]] auto hot_atomic(core_state_t& state, std::size_t owner_index) noexcept
    -> hot_owner_atomic_t&
{
    return std::span<hot_owner_atomic_t>(state.hot.hot_atomics.data(),
                                         state.hot.hot_atomics.size())[owner_index];
}

// Hot-path primitives: cursor, slot table and counters are private to the
// owning thread's core_handle_t (no lock, no atomic). Publication to the
// root-owned atomic slot uses release/relaxed stores so other threads' cold
// paths can read exact stats without touching another thread's stack.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) - (bytes, alignment) is the public API order
[[nodiscard]] auto hot_allocate(core_state_t& state, core_handle_t& handle, std::size_t bytes,
                                std::size_t alignment) noexcept -> std::byte*
{
    const std::size_t span = bytes == 0 ? 1 : bytes;
    if (handle.hot.hot_data == nullptr || span > handle.hot.hot_capacity ||
        span > handle.hot.hot_reserved - handle.hot.hot_live)
    {
        return nullptr;
    }
    const std::size_t align = alignment > kBaseAlignment ? alignment : kBaseAlignment;
    const std::size_t offset = align_up(handle.hot.hot_cursor, align);
    if (offset > handle.hot.hot_capacity || span > handle.hot.hot_capacity - offset)
    {
        return nullptr;
    }
    auto slots = std::span<hot_alloc_t>(handle.hot.hot_slots.data(), handle.hot.hot_slots.size());
    std::size_t slot = kNoIndex;
    for (std::size_t idx = 0; idx < slots.size(); ++idx)
    {
        if (!slots[idx].active)
        {
            slot = idx;
            break;
        }
    }
    if (slot == kNoIndex)
    {
        return nullptr;
    }
    std::byte* ptr = std::span<std::byte>(handle.hot.hot_data, handle.hot.hot_capacity)
                         .subspan(offset, span)
                         .data();
    slots[slot] = hot_alloc_t{.ptr = ptr, .charged = span, .active = true};
    handle.hot.hot_cursor = offset + span;
    handle.hot.hot_live += span;
    handle.counters.pending_allocs += 1;
    if (handle.identity.owner_index < kHotAtomicSlots)
    {
        auto& published = hot_atomic(state, handle.identity.owner_index);
        published.live_bytes.store(handle.hot.hot_live);
        published.pending_allocs.store(handle.counters.pending_allocs);
    }
    return ptr;
}

[[nodiscard]] auto hot_deallocate(core_state_t& state, core_handle_t& handle,
                                  std::byte* ptr) noexcept -> bool
{
    if (handle.hot.hot_data == nullptr || ptr == nullptr)
    {
        return false;
    }
    for (auto& entry : handle.hot.hot_slots)
    {
        if (entry.active && entry.ptr == ptr)
        {
            const std::size_t charged = entry.charged;
            debug_poison(std::span<std::byte>(ptr, charged), 0);
            entry = hot_alloc_t{};
            handle.hot.hot_live -= charged;
            if (handle.hot.hot_live == 0)
            {
                handle.hot.hot_cursor = 0;
            }
            handle.counters.pending_deallocs += 1;
            if (handle.identity.owner_index < kHotAtomicSlots)
            {
                auto& published = hot_atomic(state, handle.identity.owner_index);
                published.live_bytes.store(handle.hot.hot_live);
                published.pending_deallocs.store(handle.counters.pending_deallocs);
            }
            return true;
        }
    }
    return false;
}

// Called by the owning thread's cold path under the root lock. Publishes that
// thread's private hot state into root-owned mmap memory; other threads only
// ever read the published copy under the same lock.
auto publish_hot(hot_owner_atomic_t& pub, const core_handle_t& handle) noexcept -> void
{
    pub.live_bytes.store(handle.hot.hot_live);
    pub.pending_allocs.store(handle.counters.pending_allocs);
    pub.pending_deallocs.store(handle.counters.pending_deallocs);
    pub.reserved_bytes = handle.hot.hot_reserved;
}

auto publish_hot_if_owner(core_state_t& state, const core_handle_t& handle) noexcept -> void
{
    if (handle.identity.owner_index < kHotAtomicSlots)
    {
        publish_hot(hot_atomic(state, handle.identity.owner_index), handle);
    }
}

auto flush_pending(core_handle_t& handle) noexcept -> void
{
    const std::size_t allocs = handle.counters.pending_allocs;
    if (const std::size_t deallocs = handle.counters.pending_deallocs; allocs != 0 || deallocs != 0)
    {
        for (core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
        {
            cursor->counters.allocations += allocs;
            cursor->counters.deallocations += deallocs;
        }
        if (handle.root != nullptr)
        {
            handle.root->counters.allocations += allocs;
            handle.root->counters.deallocations += deallocs;
        }
        handle.counters.pending_allocs = 0;
        handle.counters.pending_deallocs = 0;
    }
    if (handle.root != nullptr)
    {
        publish_hot_if_owner(*handle.root, handle);
    }
}

auto charge_owner_chain(core_handle_t& handle, std::size_t delta, bool increase,
                        bool count_operations) noexcept -> void
{
    for (core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
    {
        if (increase)
        {
            cursor->counters.bytes_in_use += delta;
            if (count_operations)
            {
                cursor->counters.allocations += 1;
            }
        }
        else
        {
            cursor->counters.bytes_in_use -= delta;
            if (count_operations)
            {
                cursor->counters.deallocations += 1;
            }
        }
    }
    if (handle.root != nullptr && count_operations)
    {
        if (increase)
        {
            handle.root->counters.allocations += 1;
        }
        else
        {
            handle.root->counters.deallocations += 1;
        }
    }
}

[[nodiscard]] auto budget_left(const core_handle_t& handle) noexcept -> std::size_t
{
    const core_state_t& state = *handle.root;
    for (const core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
    {
        if (cursor->identity.kind == core_owner_kind_t::scope && cursor->budget != 0)
        {
            return cursor->budget > cursor->counters.bytes_in_use
                       ? cursor->budget - cursor->counters.bytes_in_use
                       : 0;
        }
    }
    for (const core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
    {
        if (cursor->identity.kind == core_owner_kind_t::region && cursor->budget != 0)
        {
            return cursor->budget > cursor->counters.bytes_in_use
                       ? cursor->budget - cursor->counters.bytes_in_use
                       : 0;
        }
    }
    const std::size_t resident = total_accounted(state);
    return state.config.max_rss_bytes > resident ? state.config.max_rss_bytes - resident : 0;
}

[[nodiscard]] auto check_budgets(const core_handle_t& handle, std::size_t estimate) noexcept
    -> std::expected<void, memory_error_t>
{
    for (const core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
    {
        if (cursor->identity.kind == core_owner_kind_t::scope && cursor->budget != 0 &&
            cursor->counters.bytes_in_use + estimate > cursor->budget)
        {
            return std::unexpected(memory_error_t::out_of_scope_budget);
        }
    }
    for (const core_handle_t* cursor = &handle; cursor != nullptr; cursor = cursor->identity.parent)
    {
        if (cursor->identity.kind == core_owner_kind_t::region && cursor->budget != 0 &&
            cursor->counters.bytes_in_use + estimate > cursor->budget)
        {
            return std::unexpected(memory_error_t::out_of_region_budget);
        }
    }
    return {};
}

[[nodiscard]] auto find_id_slot(const mmap_array_t<id_entry_t>& table,
                                const core_handle_t* owner_id) noexcept -> std::size_t
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(owner_id)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        const auto& entry = checked_at(table, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.id == owner_id)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

auto insert_id_entry(mmap_array_t<id_entry_t>& table, const id_entry_t& entry) noexcept -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.id)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        if (auto& candidate = checked_at(table, slot); !candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

auto rehash_ids(core_state_t& state) noexcept -> bool
{
    const std::size_t grown =
        state.arrays.id_map.capacity == 0 ? kInitialIdMap : state.arrays.id_map.capacity * kTwo;
    return grow_hash(state, state.arrays.id_map, grown, insert_id_entry);
}

auto alloc_owner_index(core_state_t& state, std::size_t& out_index) noexcept -> bool
{
    if (std::size_t index = kNoIndex; pop_index(state.arrays.free_owners, index))
    {
        state.arrays.owners.used = std::max(state.arrays.owners.used, index + 1);
        out_index = index;
        return true;
    }
    const std::size_t new_index = state.arrays.owners.used;
    if (!array_reserve<kInitialOwners>(state, state.arrays.owners, new_index + 1))
    {
        return false;
    }
    state.arrays.owners.used = new_index + 1;
    if (!array_reserve<kInitialOwners>(state, state.arrays.free_owners,
                                       state.arrays.owners.capacity))
    {
        return false;
    }
    // Owners beyond kHotAtomicSlots simply have no root-owned hot_atomics slot;
    // their cold-path accounting remains exact.
    for (std::size_t cursor = state.arrays.owners.capacity; cursor-- > new_index + 1;)
    {
        (void)push_index(state.arrays.free_owners, cursor);
    }
    out_index = new_index;
    return true;
}

auto register_owner(core_state_t& state, core_handle_t& handle,
                    const core_handle_t* owner_id) noexcept -> bool
{
    if (needs_growth(state.arrays.id_map.used, state.arrays.id_map.capacity) && !rehash_ids(state))
    {
        return false;
    }
    if (const core_handle_t* old_id = handle.identity.id; old_id != nullptr)
    {
        const std::size_t old_slot = find_id_slot(state.arrays.id_map, old_id);
        if (old_slot < state.arrays.id_map.capacity)
        {
            checked_at(state.arrays.id_map, old_slot) = id_entry_t{};
            checked_at(state.arrays.id_map, old_slot).tombstone = true;
            if (state.arrays.id_map.used != 0)
            {
                --state.arrays.id_map.used;
            }
        }
    }
    checked_at(state.arrays.owners, handle.identity.owner_index) =
        owner_rec_t{.id = owner_id,
                    .handle = &handle,
                    .owner_tid = std::this_thread::get_id(),
                    .epoch = handle.identity.epoch,
                    .kind = handle.identity.kind,
                    .active = true};
    insert_id_entry(
        state.arrays.id_map,
        id_entry_t{.id = owner_id, .owner_index = handle.identity.owner_index, .active = true});
    handle.identity.id = owner_id;
    return true;
}

auto alloc_chunk_index(core_state_t& state, std::size_t& out_index) noexcept -> bool
{
    if (std::size_t index = kNoIndex; pop_index(state.arrays.free_chunks, index))
    {
        out_index = index;
        return true;
    }
    const std::size_t new_cap = state.arrays.chunks.capacity + 1;
    if (!array_reserve<kInitialChunks>(state, state.arrays.chunks, new_cap) ||
        !array_reserve<kInitialChunks>(state, state.arrays.free_chunks,
                                       state.arrays.chunks.capacity))
    {
        return false;
    }
    for (std::size_t cursor = state.arrays.chunks.capacity; cursor-- > new_cap - 1;)
    {
        (void)push_index(state.arrays.free_chunks, cursor);
    }
    return pop_index(state.arrays.free_chunks, out_index);
}

auto alloc_slab_index(core_state_t& state, std::size_t& out_index) noexcept -> bool
{
    if (std::size_t index = kNoIndex; pop_index(state.arrays.free_slabs, index))
    {
        out_index = index;
        return true;
    }
    const std::size_t new_cap = state.arrays.slabs.capacity + 1;
    if (!array_reserve<kInitialSlabs>(state, state.arrays.slabs, new_cap) ||
        !array_reserve<kInitialSlabs>(state, state.arrays.free_slabs, state.arrays.slabs.capacity))
    {
        return false;
    }
    for (std::size_t cursor = state.arrays.slabs.capacity; cursor-- > new_cap - 1;)
    {
        (void)push_index(state.arrays.free_slabs, cursor);
    }
    return pop_index(state.arrays.free_slabs, out_index);
}

auto alloc_segment_index(core_state_t& state, std::size_t& out_index) noexcept -> bool
{
    if (std::size_t index = kNoIndex; pop_index(state.arrays.free_segments, index))
    {
        out_index = index;
        return true;
    }
    const std::size_t new_cap = state.arrays.segments.capacity + 1;
    if (!array_reserve<kInitialSegments>(state, state.arrays.segments, new_cap) ||
        !array_reserve<kInitialSegments>(state, state.arrays.free_segments,
                                         state.arrays.segments.capacity))
    {
        return false;
    }
    for (std::size_t cursor = state.arrays.segments.capacity; cursor-- > new_cap - 1;)
    {
        (void)push_index(state.arrays.free_segments, cursor);
    }
    return pop_index(state.arrays.free_segments, out_index);
}

[[nodiscard]] auto find_bucket(core_state_t& state, std::size_t want, bool secret) noexcept
    -> std::size_t
{
    const std::size_t key = hash_word(
        static_cast<std::uintptr_t>(want ^ (secret ? static_cast<std::size_t>(kHashMixOne) : 0)));
    const std::size_t mask = state.arrays.large_buckets.capacity - 1;
    std::size_t slot = key & mask;
    for (std::size_t step = 0; step < state.arrays.large_buckets.capacity; ++step)
    {
        const auto& entry = checked_at(state.arrays.large_buckets, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.want == want && entry.secret == secret)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

auto insert_bucket_entry(mmap_array_t<large_bucket_t>& table, const large_bucket_t& entry) noexcept
    -> void
{
    const std::size_t key = hash_word(static_cast<std::uintptr_t>(
        entry.want ^ (entry.secret ? static_cast<std::size_t>(kHashMixOne) : 0)));
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = key & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        if (auto& candidate = checked_at(table, slot); !candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

[[nodiscard]] auto bucket_for(core_state_t& state, std::size_t want, bool secret) noexcept
    -> std::size_t
{
    if (const std::size_t existing = find_bucket(state, want, secret); existing != kNoIndex)
    {
        return existing;
    }
    if (needs_growth(state.arrays.large_buckets.used + 1, state.arrays.large_buckets.capacity))
    {
        const std::size_t grown = state.arrays.large_buckets.capacity == 0
                                      ? kInitialBuckets
                                      : state.arrays.large_buckets.capacity * kTwo;
        if (!grow_hash(state, state.arrays.large_buckets, grown, insert_bucket_entry))
        {
            return kNoIndex;
        }
    }
    insert_bucket_entry(state.arrays.large_buckets,
                        large_bucket_t{.want = want, .secret = secret, .active = true});
    return find_bucket(state, want, secret);
}

[[nodiscard]] auto is_live_record(const core_state_t& state, const record_t& entry) noexcept -> bool
{
    if (!entry.occupied || entry.owner_epoch == 0 ||
        entry.owner_index >= state.arrays.owners.capacity)
    {
        return false;
    }
    const auto& owner = checked_at(state.arrays.owners, entry.owner_index);
    return owner.active && owner.epoch == entry.owner_epoch;
}

[[nodiscard]] auto find_record(const core_state_t& state, const std::byte* ptr,
                               std::size_t owner_index = kNoIndex) noexcept -> std::size_t
{
    const std::size_t mask = state.arrays.records.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(ptr)) & mask;
    for (std::size_t step = 0; step < state.arrays.records.capacity; ++step)
    {
        const auto& entry = checked_at(state.arrays.records, slot);
        if (!entry.occupied)
        {
            return kNoIndex;
        }
        if (is_live_record(state, entry) && entry.ptr == ptr &&
            (owner_index == kNoIndex || entry.owner_index == owner_index))
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

[[nodiscard]] auto insert_record_into(const core_state_t& state, mmap_array_t<record_t>& table,
                                      const record_t& entry) noexcept -> std::size_t
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        if (auto& candidate = checked_at(table, slot);
            !candidate.occupied || !is_live_record(state, candidate))
        {
            if (!candidate.occupied)
            {
                ++table.used;
            }
            candidate = entry;
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

[[nodiscard]] auto insert_record_entry(core_state_t& state, const record_t& entry) noexcept
    -> std::size_t
{
    return insert_record_into(state, state.arrays.records, entry);
}

[[nodiscard]] auto translate_record_slot(const mmap_array_t<std::size_t>& remap,
                                         std::size_t old_slot) noexcept -> std::size_t
{
    return old_slot == kNoIndex ? kNoIndex : checked_at(remap, old_slot);
}

auto rehash_records(core_state_t& state) noexcept -> bool
{
    const std::size_t grown =
        state.arrays.records.capacity == 0 ? kInitialRecords : state.arrays.records.capacity * kTwo;
    const std::size_t length = grown * sizeof(record_t);
    auto* fresh = map_typed<record_t>(state, length);
    if (fresh == nullptr)
    {
        return false;
    }
    mmap_array_t<record_t> fresh_table{
        .data = fresh, .bytes = length, .capacity = grown, .used = 0};
    for (auto& slot : std::span<record_t>(fresh_table.data, grown))
    {
        slot = record_t{};
    }
    mmap_array_t<std::size_t> remap{};
    const std::size_t old_capacity = state.arrays.records.capacity;
    if (old_capacity != 0 && !array_reserve<kInitialRecords>(state, remap, old_capacity))
    {
        unmap_bytes(state, fresh, length);
        return false;
    }
    for (std::size_t idx = 0; idx < old_capacity; ++idx)
    {
        checked_at(remap, idx) = kNoIndex;
    }
    for (std::size_t idx = 0; idx < old_capacity; ++idx)
    {
        const auto& entry = checked_at(state.arrays.records, idx);
        if (entry.occupied && entry.owner_epoch != 0)
        {
            checked_at(remap, idx) = insert_record_into(state, fresh_table, entry);
        }
    }
    for (std::size_t idx = 0; idx < grown; ++idx)
    {
        auto& entry = checked_at(fresh_table, idx);
        if (entry.owner_epoch == 0)
        {
            continue;
        }
        entry.next_owner = translate_record_slot(remap, entry.next_owner);
        entry.prev_owner = translate_record_slot(remap, entry.prev_owner);
        entry.next_secret = translate_record_slot(remap, entry.next_secret);
        entry.prev_secret = translate_record_slot(remap, entry.prev_secret);
    }
    for (std::size_t idx = 0; idx < state.arrays.owners.capacity; ++idx)
    {
        auto& owner = checked_at(state.arrays.owners, idx);
        if (owner.active)
        {
            owner.record_head = translate_record_slot(remap, owner.record_head);
            if (owner.handle != nullptr)
            {
                owner.handle->bump.secret_head =
                    translate_record_slot(remap, owner.handle->bump.secret_head);
            }
        }
    }
    unmap_bytes(state, remap.data, remap.bytes);
    if (state.arrays.records.data != nullptr)
    {
        unmap_bytes(state, state.arrays.records.data, state.arrays.records.bytes);
    }
    state.arrays.records = fresh_table;
    return true;
}

auto ensure_record_capacity(core_state_t& state) noexcept -> bool
{
    if (needs_growth(state.arrays.records.used, state.arrays.records.capacity))
    {
        return rehash_records(state);
    }
    return true;
}

auto link_owner_record(core_state_t& state, std::size_t rec_slot) noexcept -> void
{
    auto& rec = checked_at(state.arrays.records, rec_slot);
    auto& owner = checked_at(state.arrays.owners, rec.owner_index);
    rec.prev_owner = kNoIndex;
    rec.next_owner = owner.record_head;
    if (owner.record_head != kNoIndex)
    {
        checked_at(state.arrays.records, owner.record_head).prev_owner = rec_slot;
    }
    owner.record_head = rec_slot;
}

auto unlink_owner_record(core_state_t& state, std::size_t rec_slot) noexcept -> void
{
    auto& rec = checked_at(state.arrays.records, rec_slot);
    if (rec.prev_owner != kNoIndex)
    {
        checked_at(state.arrays.records, rec.prev_owner).next_owner = rec.next_owner;
    }
    else if (rec.owner_index < state.arrays.owners.capacity)
    {
        checked_at(state.arrays.owners, rec.owner_index).record_head = rec.next_owner;
    }
    if (rec.next_owner != kNoIndex)
    {
        checked_at(state.arrays.records, rec.next_owner).prev_owner = rec.prev_owner;
    }
    rec.prev_owner = kNoIndex;
    rec.next_owner = kNoIndex;
}

auto link_secret_record(core_state_t& state, core_handle_t& handle, std::size_t rec_slot) noexcept
    -> void
{
    auto& rec = checked_at(state.arrays.records, rec_slot);
    rec.prev_secret = kNoIndex;
    rec.next_secret = handle.bump.secret_head;
    if (handle.bump.secret_head != kNoIndex)
    {
        checked_at(state.arrays.records, handle.bump.secret_head).prev_secret = rec_slot;
    }
    handle.bump.secret_head = rec_slot;
}

auto unlink_secret_record(core_state_t& state, core_handle_t& handle, std::size_t rec_slot) noexcept
    -> void
{
    auto& rec = checked_at(state.arrays.records, rec_slot);
    if (rec.prev_secret != kNoIndex)
    {
        checked_at(state.arrays.records, rec.prev_secret).next_secret = rec.next_secret;
    }
    else
    {
        handle.bump.secret_head = rec.next_secret;
    }
    if (rec.next_secret != kNoIndex)
    {
        checked_at(state.arrays.records, rec.next_secret).prev_secret = rec.prev_secret;
    }
    rec.prev_secret = kNoIndex;
    rec.next_secret = kNoIndex;
}

auto unlink_active_slab(core_state_t& state, std::size_t slab_index) noexcept -> void
{
    auto& slab = checked_at(state.arrays.slabs, slab_index);
    if (!slab.linked)
    {
        return;
    }
    if (slab.prev_active != kNoIndex)
    {
        checked_at(state.arrays.slabs, slab.prev_active).next_active = slab.next_active;
    }
    else if (slab.pool_index < state.arrays.pools.capacity)
    {
        checked_at(state.arrays.pools, slab.pool_index).active_head = slab.next_active;
    }
    if (slab.next_active != kNoIndex)
    {
        checked_at(state.arrays.slabs, slab.next_active).prev_active = slab.prev_active;
    }
    slab.prev_active = kNoIndex;
    slab.next_active = kNoIndex;
    slab.linked = false;
}

auto link_active_slab(core_state_t& state, std::size_t slab_index) noexcept -> void
{
    auto& slab = checked_at(state.arrays.slabs, slab_index);
    if (slab.linked)
    {
        return;
    }
    auto& pool = checked_at(state.arrays.pools, slab.pool_index);
    slab.prev_active = kNoIndex;
    slab.next_active = pool.active_head;
    if (pool.active_head != kNoIndex)
    {
        checked_at(state.arrays.slabs, pool.active_head).prev_active = slab_index;
    }
    pool.active_head = slab_index;
    slab.linked = true;
}

auto unlink_cached_chunk(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    if (!chunk.links.cached)
    {
        return;
    }
    if (chunk.links.prev_cached != kNoIndex)
    {
        checked_at(state.arrays.chunks, chunk.links.prev_cached).links.next_cached =
            chunk.links.next_cached;
    }
    else if (chunk.links.pool_index < state.arrays.pools.capacity)
    {
        checked_at(state.arrays.pools, chunk.links.pool_index).cached_head =
            chunk.links.next_cached;
    }
    if (chunk.links.next_cached != kNoIndex)
    {
        checked_at(state.arrays.chunks, chunk.links.next_cached).links.prev_cached =
            chunk.links.prev_cached;
    }
    chunk.links.prev_cached = kNoIndex;
    chunk.links.next_cached = kNoIndex;
    chunk.links.cached = false;
}

auto link_cached_chunk(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    auto& pool = checked_at(state.arrays.pools, chunk.links.pool_index);
    chunk.links.prev_cached = kNoIndex;
    chunk.links.next_cached = pool.cached_head;
    if (pool.cached_head != kNoIndex)
    {
        checked_at(state.arrays.chunks, pool.cached_head).links.prev_cached = chunk_index;
    }
    pool.cached_head = chunk_index;
    chunk.links.cached = true;
}

[[nodiscard]] auto class_index_for(const core_state_t& state, std::size_t bytes) noexcept
    -> std::size_t
{
    const std::size_t first = checked_at(state.arrays.classes, 0);
    if (bytes <= first)
    {
        return 0;
    }
    const std::size_t level = std::bit_width(bytes - 1) - std::bit_width(first - 1);
    return level < state.arrays.classes.used ? level : kNoIndex;
}

[[nodiscard]] auto pool_index_for(std::size_t class_index, bool secret) noexcept -> std::size_t
{
    return (class_index * kTwo) + (secret ? 1 : 0);
}

auto record_secret_slot(core_state_t& state, std::size_t slab_index, std::size_t offset) noexcept
    -> bool
{
    if (state.arrays.secret_slots.used >= state.arrays.secret_slots.capacity &&
        !array_reserve<kInitialSecretSlots>(state, state.arrays.secret_slots,
                                            state.arrays.secret_slots.used + 1))
    {
        return false;
    }
    checked_at(state.arrays.secret_slots, state.arrays.secret_slots.used) =
        secret_slot_t{.slab_index = slab_index, .offset = offset};
    state.arrays.secret_slots.used += 1;
    return true;
}

auto carve_class_chunk(core_state_t& state, std::size_t chunk_index, std::size_t pool_index,
                       std::size_t class_index) noexcept -> bool
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    auto& pool = checked_at(state.arrays.pools, pool_index);
    const std::size_t class_bytes = pool.class_bytes;
    const std::size_t page = state.root.page_size;
    std::size_t slab_slots =
        align_up(class_bytes * state.config.slabs_per_class, page) / class_bytes;
    if (slab_slots == 0)
    {
        slab_slots = 1;
    }
    std::size_t slab_bytes = slab_slots * class_bytes;
    if (slab_bytes > chunk.mapping.bytes)
    {
        slab_slots = chunk.mapping.bytes / class_bytes;
        if (slab_slots == 0)
        {
            return false;
        }
        slab_bytes = slab_slots * class_bytes;
    }
    const std::size_t slab_total = chunk.mapping.bytes / slab_bytes;
    for (std::size_t slab_num = 0; slab_num < slab_total; ++slab_num)
    {
        std::size_t slab_index = kNoIndex;
        if (!alloc_slab_index(state, slab_index))
        {
            return false;
        }
        auto& slab = checked_at(state.arrays.slabs, slab_index);
        slab = slab_t{.data = byte_slice(chunk.mapping.data, chunk.mapping.bytes,
                                         (slab_num * slab_bytes), slab_bytes)
                                  .data(),
                      .bytes = slab_bytes,
                      .slot_bytes = class_bytes,
                      .slot_count = slab_slots,
                      .free_count = slab_slots,
                      .free_head = 0,
                      .class_index = class_index,
                      .pool_index = pool_index,
                      .chunk_index = chunk_index,
                      .chunk_next = chunk.layout.slab_head,
                      .secret = pool.secret,
                      .active = true};
        chunk.layout.slab_head = slab_index;
        chunk.layout.slab_count += 1;
        chunk.layout.empty_slabs += 1;
        state.counters.slab_count += 1;
        pool.slabs += 1;
        pool.free_slots += slab_slots;
        for (std::size_t slot_num = 0; slot_num < slab_slots; ++slot_num)
        {
            const std::size_t offset = slot_num * class_bytes;
            if (pool.secret && !record_secret_slot(state, slab_index, offset))
            {
                return false;
            }
            if (!pool.secret)
            {
                const std::size_t next_offset =
                    slot_num + 1 < slab_slots ? (slot_num + 1) * class_bytes : kNoOffset;
                auto slot_span =
                    std::span<std::byte>(slab.data, slab.bytes).subspan(offset, class_bytes);
                std::memcpy(slot_span.data(), &next_offset, kWordBytes);
            }
        }
        link_active_slab(state, slab_index);
    }
    chunk.links.pool_index = pool_index;
    chunk.links.class_index = class_index;
    chunk.mapping.secret = pool.secret;
    if (pool.secret)
    {
        side_table::register_secret_range(*state.root.root_handle, chunk.mapping.data,
                                          byte_end(chunk.mapping.data, chunk.mapping.bytes));
    }
    return true;
}

struct large_carve_request_t
{
    std::size_t want;
    std::size_t bucket_index;
    bool secret;
};

auto carve_large_chunk(core_state_t& state, std::size_t chunk_index,
                       const large_carve_request_t& request) noexcept -> bool
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    auto& bucket = checked_at(state.arrays.large_buckets, request.bucket_index);
    const std::size_t seg_total = chunk.mapping.bytes / request.want;
    if (seg_total == 0)
    {
        return false;
    }
    for (std::size_t seg_num = 0; seg_num < seg_total; ++seg_num)
    {
        std::size_t seg_index = kNoIndex;
        if (!alloc_segment_index(state, seg_index))
        {
            return false;
        }
        auto& seg = checked_at(state.arrays.segments, seg_index);
        seg = large_seg_t{.base = byte_slice(chunk.mapping.data, chunk.mapping.bytes,
                                             (seg_num * request.want), request.want)
                                      .data(),
                          .bytes = request.want,
                          .chunk_index = chunk_index,
                          .next_free = bucket.head,
                          .secret = request.secret};
        bucket.head = seg_index;
        bucket.count += 1;
    }
    chunk.links.pool_index = state.arrays.pools.used - 1;
    chunk.links.class_index = kNoIndex;
    chunk.layout.want = request.want;
    chunk.layout.segment_count = seg_total;
    chunk.layout.free_segments = seg_total;
    chunk.mapping.secret = request.secret;
    if (request.secret)
    {
        side_table::register_secret_range(*state.root.root_handle, chunk.mapping.data,
                                          byte_end(chunk.mapping.data, chunk.mapping.bytes));
    }
    return true;
}

struct chunk_acquire_request_t
{
    std::size_t pool_index;
    std::size_t minimum_bytes;
};

auto acquire_chunk(core_state_t& state, const chunk_acquire_request_t& request) noexcept
    -> std::size_t
{
    if (const auto& pool = checked_at(state.arrays.pools, request.pool_index);
        pool.cached_head != kNoIndex)
    {
        const std::size_t chunk_index = pool.cached_head;
        unlink_cached_chunk(state, chunk_index);
        return chunk_index;
    }
    const std::size_t resident = total_accounted(state);
    if (state.config.max_rss_bytes <= resident)
    {
        return kNoIndex;
    }
    std::size_t size = std::max(state.config.chunk_bytes, state.root.next_chunk_bytes);
    size = std::max(size, request.minimum_bytes);
    if (size > state.config.max_rss_bytes - resident)
    {
        if (align_up(request.minimum_bytes, state.root.page_size) >
            state.config.max_rss_bytes - resident)
        {
            return kNoIndex;
        }
        size = align_up(request.minimum_bytes, state.root.page_size);
    }
    std::size_t chunk_index = kNoIndex;
    if (!alloc_chunk_index(state, chunk_index))
    {
        return kNoIndex;
    }
    const std::size_t length = align_up(size, state.root.page_size);
    auto* base = map_pool_bytes(state, length);
    if (base == nullptr)
    {
        push_index_grow<kInitialChunks>(state, state.arrays.free_chunks, chunk_index);
        return kNoIndex;
    }
    state.counters.bytes_cached += length;
    auto* bytes = base;
    checked_at(state.arrays.chunks, chunk_index) =
        chunk_t{.mapping = {.data = bytes,
                            .map_base = bytes,
                            .bytes = length,
                            .map_len = length,
                            .alignment = state.root.page_size},
                .links = {.pool_index = request.pool_index,
                          .origin = segment_origin_t::root_chunk,
                          .active = true}};
    state.counters.chunk_count += 1;
    const std::size_t factor = state.config.growth_factor > 1 ? state.config.growth_factor : 1;
    const std::size_t grown_limit =
        state.config.chunk_bytes > std::numeric_limits<std::size_t>::max() / factor
            ? std::numeric_limits<std::size_t>::max()
            : state.config.chunk_bytes * factor;
    const std::size_t cap = std::min(grown_limit, state.config.max_rss_bytes / kChunkBudgetSlots);
    const std::size_t doubled =
        state.root.next_chunk_bytes > std::numeric_limits<std::size_t>::max() / factor
            ? std::numeric_limits<std::size_t>::max()
            : state.root.next_chunk_bytes * factor;
    const std::size_t grown = std::min(doubled, cap);
    state.root.next_chunk_bytes = std::max(state.config.chunk_bytes, grown);
    update_peak(state);
    return chunk_index;
}

auto release_chunk(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    if (chunk_index >= state.arrays.chunks.capacity)
    {
        return;
    }
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    if (!chunk.links.active)
    {
        return;
    }
    unlink_cached_chunk(state, chunk_index);
    if (const std::size_t cap = std::max(state.config.thread_cache_cap * state.config.chunk_bytes,
                                         state.config.chunk_bytes);
        state.counters.bytes_cached <= cap && chunk.links.origin == segment_origin_t::root_chunk)
    {
        chunk.links.prev_cached = kNoIndex;
        chunk.links.next_cached = kNoIndex;
        link_cached_chunk(state, chunk_index);
        return;
    }
    core_munmap(state, chunk_index);
}

auto slab_alloc(core_state_t& state, std::size_t pool_index, std::size_t& out_offset) noexcept
    -> std::size_t
{
    auto& pool = checked_at(state.arrays.pools, pool_index);
    if (pool.active_head == kNoIndex)
    {
        const std::size_t chunk_index = acquire_chunk(
            state, chunk_acquire_request_t{.pool_index = pool_index,
                                           .minimum_bytes =
                                               align_up(pool.class_bytes, state.root.page_size)});
        if (chunk_index == kNoIndex || !carve_class_chunk(state, chunk_index, pool_index, 0))
        {
            return kNoIndex;
        }
    }
    std::size_t slab_index = pool.active_head;
    auto& slab = checked_at(state.arrays.slabs, slab_index);
    const bool was_empty = slab.free_count == slab.slot_count;
    if (slab.secret)
    {
        bool found = false;
        while (state.arrays.secret_slots.used != 0)
        {
            state.arrays.secret_slots.used -= 1;
            const auto entry =
                checked_at(state.arrays.secret_slots, state.arrays.secret_slots.used);
            if (checked_at(state.arrays.slabs, entry.slab_index).active &&
                entry.slab_index == slab_index)
            {
                out_offset = entry.offset;
                found = true;
                break;
            }
        }
        if (!found)
        {
            return kNoIndex;
        }
    }
    else
    {
        out_offset = slab.free_head;
        std::size_t next_offset = kNoOffset;
        auto slot = std::span<std::byte>(slab.data, slab.bytes).subspan(out_offset, kWordBytes);
        std::memcpy(&next_offset, slot.data(), kWordBytes);
        slab.free_head = next_offset;
    }
    slab.free_count -= 1;
    pool.free_slots -= 1;
    auto& chunk = checked_at(state.arrays.chunks, slab.chunk_index);
    if (was_empty)
    {
        chunk.layout.empty_slabs -= 1;
    }
    chunk.layout.in_use += slab.slot_bytes;
    state.counters.bytes_cached -= slab.slot_bytes;
    state.counters.bytes_in_use += slab.slot_bytes;
    if (slab.free_count == 0)
    {
        unlink_active_slab(state, slab_index);
    }
    return slab_index;
}

auto detach_chunk(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    std::size_t slab_index = chunk.layout.slab_head;
    while (slab_index != kNoIndex)
    {
        auto& slab = checked_at(state.arrays.slabs, slab_index);
        const std::size_t next_slab = slab.chunk_next;
        unlink_active_slab(state, slab_index);
        auto& pool = checked_at(state.arrays.pools, slab.pool_index);
        pool.slabs -= 1;
        pool.free_slots -= slab.free_count;
        state.counters.slab_count -= 1;
        push_index_grow<kInitialSlabs>(state, state.arrays.free_slabs, slab_index);
        slab = slab_t{};
        slab_index = next_slab;
    }
    chunk.layout.slab_head = kNoIndex;
    chunk.layout.slab_count = 0;
    chunk.layout.empty_slabs = 0;
    if (chunk.mapping.secret)
    {
        side_table::unregister_secret_range(*state.root.root_handle, chunk.mapping.data,
                                            byte_end(chunk.mapping.data, chunk.mapping.bytes));
    }
}

auto slab_free(core_state_t& state, std::size_t slab_index, std::byte* ptr, std::size_t charged,
               std::size_t canary, bool wipe) noexcept -> void
{
    auto& slab = checked_at(state.arrays.slabs, slab_index);
    auto& pool = checked_at(state.arrays.pools, slab.pool_index);
    if (wipe)
    {
        secure_zero(state, ptr, charged);
    }
    else
    {
        debug_poison(std::span<std::byte>(ptr, charged), canary);
    }
#ifdef MICRO_MEMORY_DEBUG
    side_table::register_canary(*state.root.root_handle,
                                side_table::canary_registration_t{
                                    .ptr = ptr, .bytes = charged, .canary = wipe ? 0 : canary});
#endif
    const auto offset = static_cast<std::size_t>(ptr_addr(ptr) - ptr_addr(slab.data));
    if (wipe)
    {
        if (state.arrays.secret_slots.used >= state.arrays.secret_slots.capacity &&
            !array_reserve<kInitialSecretSlots>(state, state.arrays.secret_slots,
                                                state.arrays.secret_slots.used + 1))
        {
            std::abort();
        }
        checked_at(state.arrays.secret_slots, state.arrays.secret_slots.used) =
            secret_slot_t{.slab_index = slab_index, .offset = offset};
        state.arrays.secret_slots.used += 1;
    }
    else
    {
        auto slot = std::span<std::byte>(slab.data, slab.bytes).subspan(offset, kWordBytes);
        std::memcpy(slot.data(), &slab.free_head, kWordBytes);
    }
    slab.free_head = offset;
    slab.free_count += 1;
    pool.free_slots += 1;
    auto& chunk = checked_at(state.arrays.chunks, slab.chunk_index);
    chunk.layout.in_use -= charged;
    state.counters.bytes_in_use -= charged;
    state.counters.bytes_cached += charged;
    if (slab.free_count == slab.slot_count)
    {
        chunk.layout.empty_slabs += 1;
        if (chunk.layout.empty_slabs == chunk.layout.slab_count)
        {
            const std::size_t chunk_index = slab.chunk_index;
            detach_chunk(state, chunk_index);
            release_chunk(state, chunk_index);
        }
    }
    else
    {
        link_active_slab(state, slab_index);
    }
}

auto segment_alloc(core_state_t& state, std::size_t want, bool secret,
                   std::size_t& out_seg_index) noexcept -> bool
{
    const std::size_t bucket_index = bucket_for(state, want, secret);
    if (bucket_index == kNoIndex)
    {
        return false;
    }
    if (auto& bucket = checked_at(state.arrays.large_buckets, bucket_index);
        bucket.head != kNoIndex)
    {
        out_seg_index = bucket.head;
        auto& seg = checked_at(state.arrays.segments, out_seg_index);
        bucket.head = seg.next_free;
        bucket.count -= 1;
        seg.in_use = true;
        seg.next_free = kNoIndex;
        auto& chunk = checked_at(state.arrays.chunks, seg.chunk_index);
        chunk.layout.free_segments -= 1;
        chunk.layout.in_use += want;
        state.counters.bytes_cached -= want;
        state.counters.bytes_in_use += want;
        return true;
    }
    const std::size_t resident = total_accounted(state);
    if (state.config.max_rss_bytes <= resident)
    {
        return false;
    }
    const std::size_t chunk_size =
        std::min(std::max(state.config.chunk_bytes, want), state.config.max_rss_bytes - resident);
    const std::size_t generic_pool = state.arrays.pools.used - 1;
    const std::size_t chunk_index = acquire_chunk(
        state, chunk_acquire_request_t{.pool_index = generic_pool, .minimum_bytes = chunk_size});
    if (chunk_index == kNoIndex)
    {
        return false;
    }
    if (!carve_large_chunk(
            state, chunk_index,
            large_carve_request_t{.want = want, .bucket_index = bucket_index, .secret = secret}))
    {
        core_munmap(state, chunk_index);
        return false;
    }
    return segment_alloc(state, want, secret, out_seg_index);
}

struct segment_link_t
{
    std::size_t prev;
    std::size_t cursor;
    std::size_t next;
};

struct bucket_chunk_pair_t
{
    std::size_t bucket_index;
    std::size_t chunk_index;
};

auto unlink_bucket_segment(core_state_t& state, large_bucket_t& bucket,
                           const segment_link_t& link) noexcept -> void
{
    if (link.prev == kNoIndex)
    {
        bucket.head = link.next;
    }
    else
    {
        checked_at(state.arrays.segments, link.prev).next_free = link.next;
    }
    bucket.count -= 1;
    checked_at(state.arrays.segments, link.cursor) = large_seg_t{};
    push_index_grow<kInitialSegments>(state, state.arrays.free_segments, link.cursor);
}

auto detach_bucket_segments(core_state_t& state, const bucket_chunk_pair_t& pair) noexcept -> void
{
    auto& bucket = checked_at(state.arrays.large_buckets, pair.bucket_index);
    std::size_t cursor = bucket.head;
    std::size_t prev = kNoIndex;
    while (cursor != kNoIndex)
    {
        const auto& seg = checked_at(state.arrays.segments, cursor);
        const std::size_t next = seg.next_free;
        if (seg.chunk_index == pair.chunk_index)
        {
            unlink_bucket_segment(state, bucket,
                                  segment_link_t{.prev = prev, .cursor = cursor, .next = next});
        }
        else
        {
            prev = cursor;
        }
        cursor = next;
    }
}

auto detach_large_chunk(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    if (const std::size_t bucket_index =
            find_bucket(state, chunk.layout.want, chunk.mapping.secret);
        bucket_index != kNoIndex)
    {
        detach_bucket_segments(
            state, bucket_chunk_pair_t{.bucket_index = bucket_index, .chunk_index = chunk_index});
    }
    if (chunk.mapping.secret)
    {
        side_table::unregister_secret_range(*state.root.root_handle, chunk.mapping.data,
                                            byte_end(chunk.mapping.data, chunk.mapping.bytes));
    }
}

struct segment_release_t
{
    std::size_t charged;
    std::size_t canary;
    bool wipe;
};

auto segment_free(core_state_t& state, std::size_t seg_index,
                  const segment_release_t& release) noexcept -> void
{
    auto& seg = checked_at(state.arrays.segments, seg_index);
    if (release.wipe)
    {
        secure_zero(state, seg.base, release.charged);
    }
    else
    {
        debug_poison(std::span<std::byte>(seg.base, release.charged), release.canary);
    }
#ifdef MICRO_MEMORY_DEBUG
    side_table::register_canary(
        *state.root.root_handle,
        side_table::canary_registration_t{.ptr = seg.base,
                                          .bytes = release.charged,
                                          .canary = release.wipe ? 0 : release.canary});
#endif
    const std::size_t bucket_index = find_bucket(state, seg.bytes, seg.secret);
    auto& bucket = checked_at(state.arrays.large_buckets, bucket_index);
    seg.in_use = false;
    seg.next_free = bucket.head;
    bucket.head = seg_index;
    bucket.count += 1;
    const std::size_t chunk_index = seg.chunk_index;
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    chunk.layout.in_use -= release.charged;
    state.counters.bytes_in_use -= release.charged;
    state.counters.bytes_cached += release.charged;
    chunk.layout.free_segments += 1;
    if (chunk.layout.free_segments == chunk.layout.segment_count)
    {
        detach_large_chunk(state, chunk_index);
        release_chunk(state, chunk_index);
    }
}

auto acquire_bump_chunk(core_state_t& state, std::size_t need) noexcept -> std::size_t
{
    const std::size_t generic_pool = state.arrays.pools.used - 1;
    if (const auto& pool = checked_at(state.arrays.pools, generic_pool);
        pool.cached_head != kNoIndex)
    {
        const std::size_t chunk_index = pool.cached_head;
        unlink_cached_chunk(state, chunk_index);
        if (checked_at(state.arrays.chunks, chunk_index).mapping.bytes >= need)
        {
            return chunk_index;
        }
        core_munmap(state, chunk_index);
    }
    return acquire_chunk(state, chunk_acquire_request_t{.pool_index = generic_pool,
                                                        .minimum_bytes = need + kBaseAlignment});
}

// Cold-path checkout of a private hot slab with a reserved budget headroom.
// Under the root lock; the owning thread then allocates/deallocates lock-free
// and atomic-free from its private cursor within the reserved headroom.
[[nodiscard]] auto ensure_hot_cache(core_state_t& state, core_handle_t& handle) noexcept -> bool
{
    if (handle.hot.hot_data != nullptr)
    {
        return true;
    }
    if (handle.identity.kind != core_owner_kind_t::thread &&
        handle.identity.kind != core_owner_kind_t::scope)
    {
        return false;
    }
    const std::size_t align = kBaseAlignment;
    const std::size_t want = std::min(state.config.chunk_bytes, kHotCacheBytes);
    if (const std::size_t accounted = total_accounted(state);
        want < kMinClassBytes || accounted >= state.config.max_rss_bytes ||
        want > state.config.max_rss_bytes - accounted)
    {
        return false;
    }
    const std::size_t chunk_index = acquire_bump_chunk(state, want + align);
    if (chunk_index == kNoIndex)
    {
        return false;
    }
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    const std::size_t offset =
        align_up(ptr_addr(chunk.mapping.data), align) - ptr_addr(chunk.mapping.data);
    if (offset > chunk.mapping.bytes || want > chunk.mapping.bytes - offset)
    {
        core_munmap(state, chunk_index);
        return false;
    }
    const std::size_t usable =
        std::min((chunk.mapping.bytes - offset) & ~(align - 1), kHotCacheBytes);
    // Reserve budget along the owner chain under the root lock so other threads
    // cannot consume this handle's hot headroom while it allocates lock-free.
    const std::size_t reserve = std::min(usable, budget_left(handle));
    if (reserve < kMinClassBytes || !check_budgets(handle, reserve).has_value())
    {
        core_munmap(state, chunk_index);
        return false;
    }
    charge_owner_chain(handle, reserve, true, false);
    chunk.layout.in_use += reserve;
    state.counters.bytes_cached -= reserve;
    state.counters.bytes_in_use += reserve;
    chunk.layout.hot_owner = handle.identity.owner_index;
    handle.hot.hot_data = std::span<std::byte>(chunk.mapping.data, chunk.mapping.bytes)
                              .subspan(offset, reserve)
                              .data();
    handle.hot.hot_chunk = chunk_index;
    handle.hot.hot_capacity = reserve;
    handle.hot.hot_reserved = reserve;
    handle.hot.hot_cursor = 0;
    handle.hot.hot_live = 0;
    publish_hot_if_owner(state, handle);
    return true;
}

auto release_hot_cache(core_state_t& state, core_handle_t& handle) noexcept -> void
{
    if (handle.hot.hot_data == nullptr)
    {
        return;
    }
    const std::size_t chunk_index = handle.hot.hot_chunk;
    checked_at(state.arrays.chunks, chunk_index).layout.hot_owner = kNoIndex;
    charge_owner_chain(handle, handle.hot.hot_reserved, false, false);
    checked_at(state.arrays.chunks, chunk_index).layout.in_use -= handle.hot.hot_reserved;
    state.counters.bytes_in_use -= handle.hot.hot_reserved;
    state.counters.bytes_cached += handle.hot.hot_reserved;
    for (auto& entry : handle.hot.hot_slots)
    {
        entry = hot_alloc_t{};
    }
    handle.hot.hot_data = nullptr;
    handle.hot.hot_chunk = kNoIndex;
    handle.hot.hot_capacity = 0;
    handle.hot.hot_reserved = 0;
    handle.hot.hot_cursor = 0;
    handle.hot.hot_live = 0;
    release_chunk(state, chunk_index);
    publish_hot_if_owner(state, handle);
}

auto make_canary(const core_handle_t& handle, std::size_t bytes, std::size_t epoch) noexcept
    -> std::size_t
{
    const std::uint64_t mixed = (static_cast<std::uint64_t>(epoch) * kCanaryMixOne) +
                                (static_cast<std::uint64_t>(bytes) * kCanaryMixTwo) +
                                ptr_addr(handle.identity.id);
    return static_cast<std::size_t>(mixed >> (kWordBits - kCanaryByteBits));
}

struct alloc_result_t
{
    std::byte* ptr = nullptr;
    path_t path = path_t::slab;
    std::size_t charged = 0;
    std::size_t slab_index = kNoIndex;
    std::size_t seg_index = kNoIndex;
    std::size_t chunk_index = kNoIndex;
    std::size_t handler_index = kNoIndex;
    bool secret = false;
};

[[nodiscard]] auto find_handler_segment(const core_state_t& state, const std::byte* ptr) noexcept
    -> std::size_t
{
    for (std::size_t idx = 0; idx < state.arrays.handlers.used; ++idx)
    {
        const auto& entry = checked_at(state.arrays.handlers, idx);
        if (entry.active && entry.ptr == ptr)
        {
            return idx;
        }
    }
    return kNoIndex;
}

[[nodiscard]] auto store_handler_segment(core_state_t& state, core_handle_t& handle,
                                         const segment_t& seg, std::size_t alignment,
                                         bool secret) noexcept -> std::size_t
{
    if (const std::size_t existing = find_handler_segment(state, seg.data); existing != kNoIndex)
    {
        auto& entry = checked_at(state.arrays.handlers, existing);
        entry.live_records += 1;
        if (secret && !entry.secret)
        {
            entry.secret = true;
            side_table::register_secret_range(handle, seg.data,
                                              const_byte_end(seg.data, entry.bytes));
        }
        return existing;
    }
    if (!array_reserve<kInitialRecords / kInitialClasses>(state, state.arrays.handlers,
                                                          state.arrays.handlers.used + 1))
    {
        return kNoIndex;
    }
    const std::size_t index = state.arrays.handlers.used;
    state.arrays.handlers.used += 1;
    checked_at(state.arrays.handlers, index) = handler_rec_t{.ptr = seg.data,
                                                             .bytes = seg.bytes,
                                                             .alignment = alignment,
                                                             .live_records = 1,
                                                             .secret = secret,
                                                             .active = true,
                                                             .release = seg.release};
    side_table::register_handler_segment(
        handle, side_table::handler_segment_registration_t{
                    .ptr = seg.data, .bytes = seg.bytes, .release = seg.release});
    if (secret)
    {
        side_table::register_secret_range(handle, seg.data, const_byte_end(seg.data, seg.bytes));
    }
    return index;
}

[[nodiscard]] auto invoke_handler(core_state_t& state, core_handle_t& handle, std::size_t bytes,
                                  std::size_t alignment, bool secret,
                                  alloc_result_t& result) noexcept
    -> std::expected<void, memory_error_t>
{
    const auto handler = state.config.on_exhausted != nullptr ? state.config.on_exhausted
                                                              : &default_exhaustion_handler;
    const std::size_t remaining = budget_left(handle);
    const auto outcome = handler(bytes, alignment, remaining);
    if (!outcome)
    {
        return std::unexpected(outcome.error());
    }
    segment_t seg = *outcome;
    bool shared = false;
    auto reject = [&](memory_error_t err) -> std::expected<void, memory_error_t>
    {
        if (!shared && seg.release != nullptr && seg.data != nullptr)
        {
            seg.release(seg);
        }
        return std::unexpected(err);
    };
    if (seg.data == nullptr || seg.bytes == 0)
    {
        return reject(memory_error_t::exhausted);
    }
    if ((alignment != 0 && ptr_addr(seg.data) % alignment != 0) ||
        (seg.alignment != 0 && ptr_addr(seg.data) % seg.alignment != 0))
    {
        return reject(memory_error_t::alignment_unsupported);
    }
    shared = find_handler_segment(state, seg.data) != kNoIndex;
    if (const auto budget_check = check_budgets(handle, seg.bytes); !budget_check.has_value())
    {
        return shared ? std::unexpected(budget_check.error()) : reject(budget_check.error());
    }
    if (!shared)
    {
        if (const std::size_t accounted = total_accounted(state);
            seg.bytes > state.config.max_rss_bytes ||
            accounted > state.config.max_rss_bytes - seg.bytes)
        {
            return reject(memory_error_t::exhausted);
        }
        // Charge heap before reserving handler metadata so metadata growth
        // respects the same bytes_mmap + metadata_bytes + heap_bytes ceiling.
        state.counters.heap_bytes += seg.bytes;
    }
    const std::size_t handler_index = store_handler_segment(state, handle, seg, alignment, secret);
    if (handler_index == kNoIndex)
    {
        if (!shared)
        {
            state.counters.heap_bytes -= seg.bytes;
        }
        return reject(memory_error_t::exhausted);
    }
    update_peak(state);
    result.ptr = seg.data;
    result.path = path_t::handler;
    result.charged = seg.bytes;
    result.handler_index = handler_index;
    result.secret = secret;
    return {};
}

[[nodiscard]] auto estimate_charge(const core_state_t& state, std::size_t bytes,
                                   std::size_t alignment) noexcept -> std::size_t
{
    if (alignment > state.root.page_size)
    {
        return align_up(bytes, state.root.page_size) + (alignment - state.root.page_size);
    }
    if (bytes <= state.config.medium_threshold && alignment <= kBaseAlignment)
    {
        const std::size_t class_index = class_index_for(state, bytes);
        if (class_index < state.arrays.classes.used)
        {
            return checked_at(state.arrays.classes, class_index);
        }
    }
    return align_up(bytes, state.root.page_size);
}

[[nodiscard]] auto slab_path_alloc(core_state_t& state, std::size_t bytes, std::size_t alignment,
                                   bool secret, alloc_result_t& result) noexcept -> bool
{
    if (bytes > state.config.medium_threshold || alignment > kBaseAlignment)
    {
        return false;
    }
    const std::size_t class_index = class_index_for(state, bytes);
    if (class_index >= state.arrays.classes.used)
    {
        return false;
    }
    const std::size_t pool_index = pool_index_for(class_index, secret);
    std::size_t offset = 0;
    const std::size_t slab_index = slab_alloc(state, pool_index, offset);
    if (slab_index == kNoIndex)
    {
        return false;
    }
    const auto& slab = checked_at(state.arrays.slabs, slab_index);
    result.ptr =
        std::span<std::byte>(slab.data, slab.bytes).subspan(offset, slab.slot_bytes).data();
    result.path = path_t::slab;
    result.slab_index = slab_index;
    result.charged = slab.slot_bytes;
    result.secret = secret;
    return true;
}

// Attaches a chunk from the scope's intrusive bump chain with room for span
// bytes at align. Pool chunks are page-aligned, so align <= page_size holds.
[[nodiscard]] auto ensure_bump_chunk(core_state_t& state, core_handle_t& handle, std::size_t span,
                                     std::size_t align) noexcept -> bool
{
    if (handle.bump.bump_chunk != kNoIndex)
    {
        auto& chunk = checked_at(state.arrays.chunks, handle.bump.bump_chunk);
        if (chunk.layout.bump_generation != handle.bump.bump_generation)
        {
            chunk.layout.bump_generation = handle.bump.bump_generation;
            chunk.layout.bump_used = 0;
            handle.bump.bump_offset = 0;
        }
        const std::size_t candidate = align_up(handle.bump.bump_offset, align);
        if (candidate <= chunk.mapping.bytes && span <= chunk.mapping.bytes - candidate)
        {
            return true;
        }
    }
    const std::size_t chunk_index = acquire_bump_chunk(state, span + align);
    if (chunk_index == kNoIndex)
    {
        return false;
    }
    auto& fresh = checked_at(state.arrays.chunks, chunk_index);
    fresh.layout.bump_generation = handle.bump.bump_generation;
    fresh.layout.bump_used = 0;
    fresh.links.bump_next = handle.bump.bump_chunk;
    handle.bump.bump_chunk = chunk_index;
    handle.bump.bump_offset = 0;
    return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) - (bytes, alignment) is the public API order
[[nodiscard]] auto bump_path_alloc(core_state_t& state, core_handle_t& handle, std::size_t bytes,
                                   std::size_t alignment, bool secret,
                                   alloc_result_t& result) noexcept -> bool
{
    if (handle.identity.kind != core_owner_kind_t::scope || secret)
    {
        return false;
    }
    const std::size_t span = bytes == 0 ? 1 : bytes;
    const std::size_t align = alignment > kBaseAlignment ? alignment : kBaseAlignment;
    if (span > std::numeric_limits<std::size_t>::max() - align ||
        handle.bump.bump_offset > std::numeric_limits<std::size_t>::max() - (align - 1))
    {
        return false;
    }
    // Pool chunks are page-aligned, so any alignment up to page_size is served
    // from the shared bump chain. Only requests exceeding the page alignment
    // need a dedicated one-shot chunk.
    if (align <= state.root.page_size && span <= state.config.chunk_bytes)
    {
        if (!ensure_bump_chunk(state, handle, span, align))
        {
            return false;
        }
        auto& chunk = checked_at(state.arrays.chunks, handle.bump.bump_chunk);
        const std::size_t offset = align_up(handle.bump.bump_offset, align);
        handle.bump.bump_offset = offset + span;
        chunk.layout.bump_used += span;
        chunk.layout.in_use += span;
        state.counters.bytes_cached -= span;
        state.counters.bytes_in_use += span;
        result.ptr = std::span<std::byte>(chunk.mapping.data, chunk.mapping.bytes)
                         .subspan(offset, span)
                         .data();
        result.path = path_t::bump;
        result.chunk_index = handle.bump.bump_chunk;
        result.charged = span;
        result.secret = false;
        return true;
    }
    // Over-sized or over-aligned non-secret scope request: dedicated one-shot
    // chunk, still owned by this scope's intrusive bump chain for O(1) reset.
    const std::size_t need = span + align;
    const std::size_t length = align_up(need, state.root.page_size);
    if (length < need || length > state.config.max_rss_bytes)
    {
        return false;
    }
    if (const std::size_t accounted = total_accounted(state);
        accounted >= state.config.max_rss_bytes || length > state.config.max_rss_bytes - accounted)
    {
        return false;
    }
    std::size_t chunk_index = kNoIndex;
    if (!alloc_chunk_index(state, chunk_index))
    {
        return false;
    }
    auto* base = map_pool_bytes(state, length);
    if (base == nullptr)
    {
        push_index_grow<kInitialChunks>(state, state.arrays.free_chunks, chunk_index);
        return false;
    }
    state.counters.bytes_cached += length;
    auto* bytes_ptr = base;
    const std::size_t generic_pool = state.arrays.pools.used - 1;
    const std::size_t offset = align_up(ptr_addr(bytes_ptr), align) - ptr_addr(bytes_ptr);
    std::byte* aligned =
        std::span<std::byte>(bytes_ptr, length).subspan(offset, length - offset).data();
    checked_at(state.arrays.chunks, chunk_index) =
        chunk_t{.mapping = {.data = aligned,
                            .map_base = bytes_ptr,
                            .bytes = length - offset,
                            .map_len = length,
                            .alignment = state.root.page_size},
                .layout = {.bump_used = span,
                           .in_use = span,
                           .bump_generation = handle.bump.bump_generation},
                .links = {.pool_index = generic_pool,
                          .bump_next = handle.bump.bump_chunk,
                          .origin = segment_origin_t::root_chunk,
                          .active = true}};
    handle.bump.bump_chunk = chunk_index;
    handle.bump.bump_offset = length - offset;
    state.counters.chunk_count += 1;
    state.counters.bytes_cached -= span;
    state.counters.bytes_in_use += span;
    update_peak(state);
    result.ptr = aligned;
    result.path = path_t::bump;
    result.chunk_index = chunk_index;
    result.charged = span;
    result.secret = false;
    return true;
}

[[nodiscard]] auto large_path_alloc(core_state_t& state, std::size_t bytes, std::size_t alignment,
                                    bool secret, alloc_result_t& result) noexcept -> bool
{
    if (alignment > kBaseAlignment || bytes <= state.config.medium_threshold ||
        bytes > state.config.large_pool_max)
    {
        return false;
    }
    const std::size_t want = align_up(bytes, state.root.page_size);
    std::size_t seg_index = kNoIndex;
    if (!segment_alloc(state, want, secret, seg_index))
    {
        return false;
    }
    result.ptr = checked_at(state.arrays.segments, seg_index).base;
    result.path = path_t::large;
    result.seg_index = seg_index;
    result.charged = want;
    result.secret = secret;
    return true;
}

struct dedicated_request_t
{
    std::size_t bytes;
    std::size_t alignment;
    bool secret;
};

[[nodiscard]] auto dedicated_path_alloc(core_state_t& state, core_handle_t& handle,
                                        const dedicated_request_t& request,
                                        alloc_result_t& result) noexcept
    -> std::expected<void, memory_error_t>
{
    const std::size_t align =
        request.alignment > state.root.page_size ? request.alignment : state.root.page_size;
    if (request.bytes > std::numeric_limits<std::size_t>::max() - align)
    {
        return std::unexpected(memory_error_t::alignment_unsupported);
    }
    const std::size_t resident = total_accounted(state);
    if (state.config.max_rss_bytes <= resident)
    {
        return {};
    }
    const std::size_t length = align_up(request.bytes, state.root.page_size) +
                               (align > state.root.page_size ? align - state.root.page_size : 0);
    if (length > state.config.max_rss_bytes - resident)
    {
        return {};
    }
    std::size_t chunk_index = kNoIndex;
    if (!alloc_chunk_index(state, chunk_index))
    {
        return {};
    }
    auto* base = map_pool_bytes(state, length);
    if (base == nullptr)
    {
        push_index_grow<kInitialChunks>(state, state.arrays.free_chunks, chunk_index);
        return {};
    }
    const auto offset = static_cast<std::size_t>(align_up(ptr_addr(base), align) - ptr_addr(base));
    const std::size_t usable = length - offset;
    auto* map_base = base;
    checked_at(state.arrays.chunks, chunk_index) =
        chunk_t{.mapping = {.data = byte_slice(map_base, length, offset, usable).data(),
                            .map_base = map_base,
                            .bytes = usable,
                            .map_len = length,
                            .alignment = align,
                            .secret = request.secret},
                .layout = {.in_use = usable},
                .links = {.origin = segment_origin_t::dedicated_mmap, .active = true}};
    state.counters.bytes_in_use += usable;
    state.counters.bytes_cached += offset;
    state.counters.chunk_count += 1;
    update_peak(state);
    if (request.secret)
    {
        side_table::register_secret_range(handle, map_base, byte_end(map_base, length));
    }
    result.ptr = byte_slice(map_base, length, offset, usable).data();
    result.path = path_t::huge;
    result.chunk_index = chunk_index;
    result.charged = usable;
    result.secret = request.secret;
    return {};
}

[[nodiscard]] auto raw_allocate(core_state_t& state, core_handle_t& handle, std::size_t bytes,
                                std::size_t alignment, bool secret, alloc_result_t& result) noexcept
    -> std::expected<void, memory_error_t>
{
    // All non-secret scope allocations come from the scope's intrusive bump
    // chain, so reset never has to walk per-allocation records.
    if (handle.identity.kind == core_owner_kind_t::scope && !secret)
    {
        return bump_path_alloc(state, handle, bytes, alignment, false, result)
                   ? std::expected<void, memory_error_t>{}
                   : std::unexpected(memory_error_t::exhausted);
    }
    if (secret && slab_path_alloc(state, bytes, alignment, true, result))
    {
        return {};
    }
    if (!secret && slab_path_alloc(state, bytes, alignment, false, result))
    {
        return {};
    }
    if (large_path_alloc(state, bytes, alignment, secret, result))
    {
        return {};
    }
    return dedicated_path_alloc(
        state, handle,
        dedicated_request_t{.bytes = bytes, .alignment = alignment, .secret = secret}, result);
}

auto release_resource(core_state_t& state, const record_t& rec, std::byte* ptr, bool wipe) noexcept
    -> void
{
    switch (rec.path)
    {
    case path_t::slab:
        slab_free(state, rec.slab_index, ptr, rec.charged, rec.canary, wipe);
        break;
    case path_t::large:
        segment_free(state, rec.seg_index,
                     segment_release_t{.charged = rec.charged, .canary = rec.canary, .wipe = wipe});
        break;
    case path_t::huge:
    {
        if (wipe)
        {
            secure_zero(state, ptr, rec.charged);
        }
        else
        {
            debug_poison(std::span<std::byte>(ptr, rec.charged), rec.canary);
        }
#ifdef MICRO_MEMORY_DEBUG
        side_table::register_canary(
            *state.root.root_handle,
            side_table::canary_registration_t{
                .ptr = ptr, .bytes = rec.charged, .canary = wipe ? 0 : rec.canary});
#endif
        checked_at(state.arrays.chunks, rec.chunk_index).layout.in_use -= rec.charged;
        state.counters.bytes_in_use -= rec.charged;
        state.counters.bytes_cached += rec.charged;
        core_munmap(state, rec.chunk_index);
        break;
    }
    case path_t::bump:
    {
        debug_poison(std::span<std::byte>(ptr, rec.charged), rec.canary);
#ifdef MICRO_MEMORY_DEBUG
        side_table::register_canary(*state.root.root_handle,
                                    side_table::canary_registration_t{
                                        .ptr = ptr, .bytes = rec.charged, .canary = rec.canary});
#endif
        auto& bump_chunk = checked_at(state.arrays.chunks, rec.chunk_index);
        bump_chunk.layout.in_use -= rec.charged;
        bump_chunk.layout.bump_used -= rec.charged;
        state.counters.bytes_in_use -= rec.charged;
        state.counters.bytes_cached += rec.charged;
        break;
    }
    case path_t::handler:
    {
        auto& handler = checked_at(state.arrays.handlers, rec.handler_index);
        if (handler.live_records > 1)
        {
            handler.live_records -= 1;
            break;
        }
        if (wipe)
        {
            secure_zero(state, ptr, handler.bytes);
        }
        segment_t seg{.data = ptr,
                      .bytes = handler.bytes,
                      .alignment = rec.alignment,
                      .origin = segment_origin_t::handler_supplied,
                      .release = handler.release};
        if (handler.secret)
        {
            side_table::unregister_secret_range(*state.root.root_handle, ptr,
                                                const_byte_end(ptr, handler.bytes));
        }
        const std::size_t handler_bytes = handler.bytes;
        handler = handler_rec_t{};
        handler.tombstone = true;
        side_table::unregister_handler_segment(*state.root.root_handle, ptr);
        state.counters.heap_bytes -= handler_bytes;
        if (seg.release != nullptr)
        {
            seg.release(seg);
        }
        else
        {
            side_table::release_handler_segment(*state.root.root_handle, seg);
        }
        break;
    }
    }
}

auto core_allocate_impl(core_handle_t& handle, std::size_t bytes, std::size_t alignment,
                        bool secret) noexcept -> std::expected<std::byte*, memory_error_t>
{
    if (alignment == 0 || !std::has_single_bit(alignment) ||
        bytes > std::numeric_limits<std::size_t>::max() - alignment)
    {
        return std::unexpected(memory_error_t::alignment_unsupported);
    }
    if (handle.root == nullptr)
    {
        return std::unexpected(memory_error_t::shut_down);
    }
#ifdef MICRO_MEMORY_DEBUG
    if ((handle.identity.kind == core_owner_kind_t::thread ||
         handle.identity.kind == core_owner_kind_t::scope) &&
        !side_table::check_thread_token(handle, handle.identity.id))
    {
        std::abort();
    }
#endif
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    if (handle.identity.closed || handle.root->root.root_handle == nullptr ||
        !checked_at(state.arrays.owners, handle.identity.owner_index).active ||
        handle.root->root.root_handle->identity.closed)
    {
        return std::unexpected(memory_error_t::shut_down);
    }
    flush_pending(handle);
    const std::size_t estimate = estimate_charge(state, bytes, alignment);
    if (const auto budget_check = check_budgets(handle, estimate); !budget_check.has_value())
    {
        return std::unexpected(budget_check.error());
    }
    if (!ensure_record_capacity(state))
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    alloc_result_t result{};
    if (const auto raw = raw_allocate(state, handle, bytes, alignment, secret, result);
        !raw.has_value() || result.ptr == nullptr)
    {
        result = alloc_result_t{};
        if (const auto handled = invoke_handler(state, handle, bytes, alignment, secret, result);
            !handled.has_value())
        {
            return std::unexpected(handled.error());
        }
    }
    if (result.ptr == nullptr)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    const std::size_t owner_epoch =
        checked_at(state.arrays.owners, handle.identity.owner_index).epoch;
    record_t rec{.ptr = result.ptr,
                 .owner_index = handle.identity.owner_index,
                 .owner_epoch = owner_epoch,
                 .requested = bytes,
                 .charged = result.charged,
                 .alignment = alignment,
                 .epoch = handle.identity.epoch,
                 .canary = make_canary(handle, bytes, handle.identity.epoch),
                 .slab_index = result.slab_index,
                 .seg_index = result.seg_index,
                 .chunk_index = result.chunk_index,
                 .handler_index = result.handler_index,
                 .path = result.path,
                 .secret = result.secret,
                 .occupied = true};
    const std::size_t inserted = insert_record_entry(state, rec);
    if (inserted == kNoIndex)
    {
        release_resource(state, rec, result.ptr, result.secret);
        return std::unexpected(memory_error_t::exhausted);
    }
    if (result.path != path_t::bump)
    {
        link_owner_record(state, inserted);
    }
    if (handle.identity.kind == core_owner_kind_t::scope && result.secret)
    {
        link_secret_record(state, handle, inserted);
    }
    if (result.path != path_t::handler)
    {
        charge_owner_chain(handle, result.charged, true, true);
    }
    else
    {
        charge_owner_chain(handle, 0, true, true);
        charge_owner_chain(handle, result.charged, true, false);
    }
    side_table::register_allocation(
        handle, handle.identity.id, result.ptr,
        side_table::allocation_registration_t{.bytes = bytes,
                                              .alignment = alignment,
                                              .secret = result.secret,
                                              .epoch = handle.identity.epoch,
                                              .canary = rec.canary});
    update_peak(state);
    debug_reconcile(handle);
    return result.ptr;
}

struct deallocate_args_t
{
    std::size_t requested_bytes;
    std::size_t requested_alignment;
};

// Hot-slab allocations have no core record; classify attempts against another
// resource's root-owned hot chunk (owner recorded at checkout under root lock).
[[nodiscard]] auto classify_hot_pointer(const core_state_t& state, const core_handle_t& handle,
                                        const std::byte* ptr) noexcept -> memory_error_t
{
    using enum memory_error_t;
    const auto addr = ptr_addr(ptr);
    for (std::size_t idx = 0; idx < state.arrays.chunks.capacity; ++idx)
    {
        const auto& chunk = checked_at(state.arrays.chunks, idx);
        if (!chunk.links.active || chunk.layout.hot_owner == kNoIndex ||
            chunk.layout.hot_owner == handle.identity.owner_index)
        {
            continue;
        }
        const auto base = ptr_addr(chunk.mapping.data);
        if (addr >= base && addr - base < chunk.mapping.bytes)
        {
            return handle.identity.kind == core_owner_kind_t::scope ? scope_violation
                                                                    : foreign_pointer;
        }
    }
    return foreign_pointer;
}

auto core_deallocate_impl(core_handle_t& handle, std::byte* ptr,
                          const deallocate_args_t& args) noexcept
    -> std::expected<void, memory_error_t>
{
    (void)args;
    if (ptr == nullptr)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    if (handle.root == nullptr)
    {
        return std::unexpected(memory_error_t::shut_down);
    }
#ifdef MICRO_MEMORY_DEBUG
    if ((handle.identity.kind == core_owner_kind_t::thread ||
         handle.identity.kind == core_owner_kind_t::scope) &&
        !side_table::check_thread_token(handle, handle.identity.id))
    {
        std::abort();
    }
#endif
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    flush_pending(handle);
    std::size_t rec_slot = find_record(state, ptr, handle.identity.owner_index);
    if (rec_slot == kNoIndex)
    {
        if (const std::size_t foreign = find_record(state, ptr); foreign != kNoIndex)
        {
            rec_slot = foreign;
        }
        else
        {
            return std::unexpected(classify_hot_pointer(state, handle, ptr));
        }
    }
    const record_t rec = checked_at(state.arrays.records, rec_slot);
    if (rec.owner_index != handle.identity.owner_index)
    {
        using enum core_owner_kind_t;
        if (const auto owner_kind = checked_at(state.arrays.owners, rec.owner_index).kind;
            handle.identity.kind == scope && (owner_kind == scope || owner_kind == thread))
        {
            return std::unexpected(memory_error_t::scope_violation);
        }
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    if (handle.identity.kind == core_owner_kind_t::scope && rec.epoch != handle.identity.epoch)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    const bool wipe = rec.secret || side_table::is_secret_range(handle, ptr);
    if (handle.identity.kind == core_owner_kind_t::scope && rec.secret)
    {
        unlink_secret_record(state, handle, rec_slot);
    }
    if (rec.path != path_t::bump)
    {
        unlink_owner_record(state, rec_slot);
    }
    side_table::unregister_allocation(handle, handle.identity.id, ptr);
    checked_at(state.arrays.records, rec_slot) = record_t{};
    checked_at(state.arrays.records, rec_slot).occupied = true;
    release_resource(state, rec, ptr, wipe);
    if (rec.path == path_t::handler)
    {
        charge_owner_chain(handle, 0, false, true);
        charge_owner_chain(handle, rec.charged, false, false);
    }
    else
    {
        charge_owner_chain(handle, rec.charged, false, true);
    }
    debug_reconcile(handle);
    return {};
}

auto core_scope_reset_impl(core_handle_t& handle) noexcept -> std::expected<void, memory_error_t>
{
    if (handle.identity.kind != core_owner_kind_t::scope)
    {
        return std::unexpected(memory_error_t::invalid_config);
    }
#ifdef MICRO_MEMORY_DEBUG
    if (!side_table::check_thread_token(handle, handle.identity.id))
    {
        std::abort();
    }
#endif
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    handle.counters.pending_allocs = 0;
    handle.counters.pending_deallocs = 0;
    std::size_t secret_slot = handle.bump.secret_head;
    handle.bump.secret_head = kNoIndex;
    while (secret_slot != kNoIndex)
    {
        const record_t rec = checked_at(state.arrays.records, secret_slot);
        const std::size_t next = rec.next_secret;
        unlink_owner_record(state, secret_slot);
        side_table::unregister_allocation(handle, handle.identity.id, rec.ptr);
        checked_at(state.arrays.records, secret_slot) = record_t{};
        checked_at(state.arrays.records, secret_slot).occupied = true;
        release_resource(state, rec, rec.ptr, true);
        if (rec.path == path_t::handler)
        {
            charge_owner_chain(handle, 0, false, true);
            charge_owner_chain(handle, rec.charged, false, false);
        }
        else
        {
            charge_owner_chain(handle, rec.charged, false, false);
        }
        secret_slot = next;
    }
    // O(1) non-secret reset: hot slab and intrusive bump chain are kept by the
    // scope; a generation bump invalidates stale bump_used values lazily.
    for (auto& entry : handle.hot.hot_slots)
    {
        entry = hot_alloc_t{};
    }
    handle.hot.hot_cursor = 0;
    handle.hot.hot_live = 0;
    const std::size_t retired_generation = handle.bump.bump_generation;
    handle.bump.bump_generation += 1;
    handle.bump.bump_offset = 0;
    if (const std::size_t bump_charge = handle.counters.bytes_in_use - handle.hot.hot_reserved;
        bump_charge != 0)
    {
        std::size_t cursor_chunk = handle.bump.bump_chunk;
        while (cursor_chunk != kNoIndex)
        {
            auto& chunk = checked_at(state.arrays.chunks, cursor_chunk);
            const std::size_t next_chunk = chunk.links.bump_next;
            if (chunk.layout.bump_generation == retired_generation && chunk.layout.bump_used != 0)
            {
                chunk.layout.in_use -= chunk.layout.bump_used;
                chunk.layout.bump_used = 0;
            }
            cursor_chunk = next_chunk;
        }
        state.counters.bytes_in_use -= bump_charge;
        state.counters.bytes_cached += bump_charge;
        charge_owner_chain(handle, bump_charge, false, false);
    }
    handle.hot.hot_live = 0;
    publish_hot_if_owner(state, handle);
    handle.identity.epoch = side_table::next_epoch(handle);
    checked_at(state.arrays.owners, handle.identity.owner_index).epoch = handle.identity.epoch;
    debug_reconcile(handle);
    return {};
}

struct hot_totals_t
{
    std::size_t live = 0;
    std::size_t reserved = 0;
    std::size_t allocs = 0;
    std::size_t deallocs = 0;
};

// Cold-path aggregation from root-owned published state. Reads only immutable
// parent links; never touches another thread's private hot fields.
[[nodiscard]] auto subtree_hot_totals(core_state_t& state, const core_handle_t& handle) noexcept
    -> hot_totals_t
{
    hot_totals_t totals{};
    for (std::size_t idx = 0; idx < state.arrays.owners.capacity; ++idx)
    {
        const auto& owner = checked_at(state.arrays.owners, idx);
        if (!owner.active || owner.handle == nullptr || owner.handle->root != &state ||
            idx >= kHotAtomicSlots)
        {
            continue;
        }
        const auto& pub = hot_atomic(state, idx);
        const std::size_t live = pub.live_bytes.load();
        const std::size_t allocs = pub.pending_allocs.load();
        const std::size_t deallocs = pub.pending_deallocs.load();
        const std::size_t reserved = pub.reserved_bytes;
        if (live == 0 && reserved == 0 && allocs == 0 && deallocs == 0)
        {
            continue;
        }
        bool in_subtree = false;
        for (const core_handle_t* cursor = owner.handle; cursor != nullptr;
             cursor = cursor->identity.parent)
        {
            if (cursor == &handle)
            {
                in_subtree = true;
                break;
            }
        }
        if (in_subtree)
        {
            totals.live += live;
            totals.reserved += reserved;
            totals.allocs += allocs;
            totals.deallocs += deallocs;
        }
    }
    return totals;
}

auto core_stats_impl(const core_handle_t& handle) noexcept -> memory_stats_t
{
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    const hot_totals_t hot = subtree_hot_totals(state, handle);
    memory_stats_t out{};
    const std::size_t resident = total_resident(state);
    out.bytes_in_use =
        (handle.identity.kind == core_owner_kind_t::root ? state.counters.bytes_in_use
                                                         : handle.counters.bytes_in_use) -
        hot.reserved + hot.live;
    out.bytes_cached = state.counters.bytes_cached + hot.reserved - hot.live;
    out.bytes_mmap = state.counters.bytes_mmap;
    out.heap_bytes = state.counters.heap_bytes;
    out.total_resident = resident;
    out.peak_resident =
        state.counters.peak_resident > resident ? state.counters.peak_resident : resident;
    out.chunks = state.counters.chunk_count;
    out.slabs = state.counters.slab_count;
    out.allocations =
        (handle.identity.kind == core_owner_kind_t::root ? state.counters.allocations
                                                         : handle.counters.allocations) +
        hot.allocs;
    out.deallocations =
        (handle.identity.kind == core_owner_kind_t::root ? state.counters.deallocations
                                                         : handle.counters.deallocations) +
        hot.deallocs;
    out.region_name = handle.name;
    out.scope_depth = handle.identity.scope_depth;
    return out;
}

auto core_close_impl(core_handle_t& handle) noexcept -> void
{
    root_lock_t lock(*handle.root);
    handle.identity.closed = true;
    if (handle.identity.kind == core_owner_kind_t::root)
    {
        handle.root->root.root_handle->identity.closed = true;
    }
}

auto shutdown_chunks(core_state_t& state, core_handle_t& handle) noexcept -> void
{
    for (std::size_t idx = 0; idx < state.arrays.chunks.capacity; ++idx)
    {
        auto& chunk = checked_at(state.arrays.chunks, idx);
        if (!chunk.links.active)
        {
            continue;
        }
        if (chunk.mapping.secret)
        {
            secure_zero(state, chunk.mapping.map_base, chunk.mapping.map_len);
            side_table::unregister_secret_range(
                handle, chunk.mapping.map_base,
                byte_end(chunk.mapping.map_base, chunk.mapping.map_len));
        }
        (void)::munmap(chunk.mapping.map_base, chunk.mapping.map_len);
#ifdef MICRO_MEMORY_DEBUG
        state.counters.debug_counters.munmap_calls.fetch_add(1);
#endif
        // Every chunk tracks its in-use share of map_len explicitly; dedicated
        // mmaps and bump chunks cannot underflow bytes_cached on shutdown.
        const std::size_t in_use = chunk.layout.in_use;
        const std::size_t cached = chunk.mapping.map_len - in_use;
        if (in_use > chunk.mapping.map_len || chunk.mapping.map_len > state.counters.bytes_mmap ||
            in_use > state.counters.bytes_in_use || cached > state.counters.bytes_cached)
        {
            std::abort();
        }
        state.counters.bytes_mmap -= chunk.mapping.map_len;
        state.counters.bytes_in_use -= in_use;
        state.counters.bytes_cached -= cached;
        chunk = chunk_t{};
    }
}

auto shutdown_handlers(core_state_t& state, core_handle_t& handle) noexcept -> void
{
    for (std::size_t idx = 0; idx < state.arrays.handlers.capacity; ++idx)
    {
        auto& entry = checked_at(state.arrays.handlers, idx);
        if (!entry.active)
        {
            continue;
        }
        segment_t seg{.data = entry.ptr,
                      .bytes = entry.bytes,
                      .alignment = entry.alignment,
                      .origin = segment_origin_t::handler_supplied,
                      .release = entry.release};
        if (entry.secret)
        {
            secure_zero(state, entry.ptr, entry.bytes);
            side_table::unregister_secret_range(handle, entry.ptr,
                                                const_byte_end(entry.ptr, entry.bytes));
        }
        state.counters.heap_bytes -= entry.bytes;
        entry = handler_rec_t{};
        entry.tombstone = true;
        if (seg.release != nullptr)
        {
            seg.release(seg);
        }
        else
        {
            side_table::release_handler_segment(handle, seg);
        }
    }
}

auto core_shutdown_impl(core_handle_t& handle) noexcept -> void
{
    if (handle.identity.kind != core_owner_kind_t::root || handle.root == nullptr)
    {
        return;
    }
    core_state_t& state = *handle.root;
    {
        root_lock_t lock(state);
#ifdef MICRO_MEMORY_DEBUG
        if (state.root.live_children != 0)
        {
            std::abort();
        }
#endif
        for (std::size_t idx = 0; idx < state.arrays.owners.capacity; ++idx)
        {
            if (idx >= kHotAtomicSlots)
            {
                break;
            }
            const auto& pub = hot_atomic(state, idx);
            state.counters.allocations += pub.pending_allocs.load();
            state.counters.deallocations += pub.pending_deallocs.load();
        }
        shutdown_chunks(state, handle);
        shutdown_handlers(state, handle);
        for (std::size_t idx = 0; idx < state.arrays.owners.capacity; ++idx)
        {
            const auto& owner = checked_at(state.arrays.owners, idx);
            if (owner.active && owner.handle != nullptr && owner.handle != state.root.root_handle &&
                owner.handle->root == &state)
            {
                owner.handle->root = nullptr;
                owner.handle->initialized = false;
            }
        }
        side_table::unregister_resource(handle, handle.identity.id);
        release_root_arrays(state);
    }
#ifdef MICRO_MEMORY_DEBUG
    state.counters.debug_counters.munmap_calls.fetch_add(kTwo);
    handle.final_counters = state.counters.debug_counters.snapshot();
#endif
    (void)::munmap(state.root.sync_storage, state.root.sync_bytes);
    (void)::munmap(static_cast<void*>(&state), state.root.root_mmap_bytes);
    handle.root = nullptr;
    handle.counters.bytes_in_use = 0;
    handle.counters.allocations = 0;
    handle.counters.deallocations = 0;
    handle.identity.closed = true;
    handle.initialized = false;
}

auto core_rebind_impl(core_handle_t& handle, const core_handle_t* new_id) noexcept -> void
{
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    (void)register_owner(state, handle, new_id);
    debug_reconcile(handle);
}

auto core_unregister_impl(core_handle_t& handle) noexcept -> void
{
    if (!handle.initialized || handle.root == nullptr)
    {
        return;
    }
    root_lock_t lock(*handle.root);
    core_state_t& state = *handle.root;
    flush_pending(handle);
    release_hot_cache(state, handle);
    const std::size_t owner_slot = handle.identity.owner_index;
    std::size_t chunk_index = handle.bump.bump_chunk;
    handle.bump.bump_chunk = kNoIndex;
    while (chunk_index != kNoIndex)
    {
        auto& chunk = checked_at(state.arrays.chunks, chunk_index);
        const std::size_t next = chunk.links.bump_next;
        if (chunk.layout.bump_generation == handle.bump.bump_generation &&
            chunk.layout.bump_used != 0)
        {
            chunk.layout.in_use -= chunk.layout.bump_used;
            state.counters.bytes_in_use -= chunk.layout.bump_used;
            state.counters.bytes_cached += chunk.layout.bump_used;
            chunk.layout.bump_used = 0;
        }
        chunk.links.bump_next = kNoIndex;
        release_chunk(state, chunk_index);
        chunk_index = next;
    }
    side_table::unregister_resource(handle, handle.identity.id);
    if (owner_slot < state.arrays.owners.capacity)
    {
        checked_at(state.arrays.owners, owner_slot) = owner_rec_t{};
        push_index_grow<kInitialOwners>(state, state.arrays.free_owners, owner_slot);
    }
    if (handle.identity.kind != core_owner_kind_t::root &&
        handle.identity.kind != core_owner_kind_t::region && state.root.live_children != 0)
    {
        state.root.live_children -= 1;
    }
    handle.initialized = false;
    debug_reconcile(handle);
}

[[nodiscard]] auto validate_config(const memory_config_t& cfg,
                                   std::span<const std::size_t> provided) noexcept -> bool
{
    if (cfg.chunk_bytes == 0 || cfg.chunk_bytes < cfg.large_pool_max || cfg.small_threshold == 0 ||
        cfg.small_threshold >= cfg.medium_threshold || cfg.medium_threshold > cfg.large_pool_max ||
        cfg.slabs_per_class == 0 || cfg.thread_cache_cap == 0 ||
        cfg.max_rss_bytes < cfg.chunk_bytes || provided.empty())
    {
        return false;
    }
    if (const std::size_t first = provided[0];
        first < kBaseAlignment || !std::has_single_bit(first))
    {
        return false;
    }
    for (std::size_t idx = 1; idx < provided.size(); ++idx)
    {
        if (provided[idx] != provided[idx - 1] * kTwo)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] auto init_classes_and_pools(core_state_t& state,
                                          std::span<const std::size_t> provided) noexcept -> bool
{
    if (!array_reserve<kInitialClasses>(state, state.arrays.classes, kInitialClasses))
    {
        return false;
    }
    for (auto value : provided)
    {
        checked_at(state.arrays.classes, state.arrays.classes.used) = value;
        state.arrays.classes.used += 1;
    }
    std::size_t next_class = checked_at(state.arrays.classes, state.arrays.classes.used - 1);
    while (next_class < state.config.medium_threshold)
    {
        if (next_class > std::numeric_limits<std::size_t>::max() / kTwo)
        {
            return false;
        }
        next_class *= kTwo;
        if (!array_reserve<kInitialClasses>(state, state.arrays.classes,
                                            state.arrays.classes.used + 1))
        {
            return false;
        }
        checked_at(state.arrays.classes, state.arrays.classes.used) = next_class;
        state.arrays.classes.used += 1;
    }
    const std::size_t pool_count = (state.arrays.classes.used * kTwo) + 1;
    if (!array_reserve<kInitialClasses>(state, state.arrays.pools, pool_count))
    {
        return false;
    }
    state.arrays.pools.used = pool_count;
    for (std::size_t class_idx = 0; class_idx < state.arrays.classes.used; ++class_idx)
    {
        const std::size_t class_bytes = checked_at(state.arrays.classes, class_idx);
        for (std::size_t secret_flag = 0; secret_flag < kTwo; ++secret_flag)
        {
            const bool secret = secret_flag != 0;
            checked_at(state.arrays.pools, pool_index_for(class_idx, secret)) =
                pool_t{.class_bytes = class_bytes,
                       .base_alignment = kBaseAlignment,
                       .secret = secret,
                       .initialized = true};
        }
    }
    checked_at(state.arrays.pools, pool_count - 1) = pool_t{.class_bytes = state.config.chunk_bytes,
                                                            .base_alignment = kBaseAlignment,
                                                            .initialized = true};
    return true;
}

template <std::size_t Capacity>
[[nodiscard]] auto init_free_stack(core_state_t& state, mmap_array_t<std::size_t>& stack) noexcept
    -> bool
{
    if (!array_reserve<Capacity>(state, stack, Capacity))
    {
        return false;
    }
    for (std::size_t cursor = Capacity; cursor-- > 0;)
    {
        (void)push_index(stack, cursor);
    }
    return true;
}

struct initial_capacities_t
{
    std::size_t chunks;
    std::size_t slabs;
    std::size_t segments;
    std::size_t buckets;
    std::size_t records;
    std::size_t handlers;
    std::size_t ranges;
    std::size_t owners;
    std::size_t id_map;
    std::size_t secret_slots;
    std::size_t allocs;
    std::size_t canaries;
};

inline constexpr initial_capacities_t kSmallCaps{.chunks = kInitialChunks,
                                                 .slabs = kInitialSlabs,
                                                 .segments = kInitialSegments,
                                                 .buckets = kInitialBuckets,
                                                 .records = kInitialRecords,
                                                 .handlers = kInitialRecords / kInitialClasses,
                                                 .ranges = kInitialRanges,
                                                 .owners = kInitialOwners,
                                                 .id_map = kInitialIdMap,
                                                 .secret_slots = kInitialSecretSlots,
                                                 .allocs = kInitialRecords,
                                                 .canaries = kInitialRecords};

template <initial_capacities_t Caps>
[[nodiscard]] auto init_arrays(core_state_t& state) noexcept -> bool
{
    if (!init_free_stack<Caps.chunks>(state, state.arrays.free_chunks) ||
        !init_free_stack<Caps.slabs>(state, state.arrays.free_slabs) ||
        !init_free_stack<Caps.segments>(state, state.arrays.free_segments) ||
        !init_free_stack<Caps.owners>(state, state.arrays.free_owners))
    {
        return false;
    }
    return array_reserve<Caps.chunks>(state, state.arrays.chunks, Caps.chunks) &&
           array_reserve<Caps.slabs>(state, state.arrays.slabs, Caps.slabs) &&
           array_reserve<Caps.segments>(state, state.arrays.segments, Caps.segments) &&
           array_reserve<Caps.owners>(state, state.arrays.owners, Caps.owners) &&
           array_reserve<Caps.buckets>(state, state.arrays.large_buckets, Caps.buckets) &&
           array_reserve<Caps.records>(state, state.arrays.records, Caps.records) &&
           array_reserve<Caps.handlers>(state, state.arrays.handlers, Caps.handlers) &&
           array_reserve<Caps.handlers>(state, state.arrays.side_handlers, Caps.handlers) &&
           array_reserve<Caps.ranges>(state, state.arrays.ranges, Caps.ranges) &&
           array_reserve<Caps.id_map>(state, state.arrays.id_map, Caps.id_map) &&
           array_reserve<Caps.secret_slots>(state, state.arrays.secret_slots, Caps.secret_slots) &&
           array_reserve<Caps.allocs>(state, state.arrays.debug_allocs, Caps.allocs) &&
           array_reserve<Caps.canaries>(state, state.arrays.debug_canaries, Caps.canaries);
}

template <class T>
inline auto release_one_array(core_state_t& state, mmap_array_t<T>& array) noexcept -> void
{
    if (array.data != nullptr)
    {
        unmap_bytes(state, array.data, array.bytes);
        array = mmap_array_t<T>{};
    }
}

auto release_root_arrays(core_state_t& state) noexcept -> void
{
    release_one_array(state, state.arrays.classes);
    release_one_array(state, state.arrays.pools);
    release_one_array(state, state.arrays.chunks);
    release_one_array(state, state.arrays.slabs);
    release_one_array(state, state.arrays.segments);
    release_one_array(state, state.arrays.large_buckets);
    release_one_array(state, state.arrays.records);
    release_one_array(state, state.arrays.handlers);
    release_one_array(state, state.arrays.side_handlers);
    release_one_array(state, state.arrays.ranges);
    release_one_array(state, state.arrays.owners);
    release_one_array(state, state.arrays.id_map);
    release_one_array(state, state.arrays.debug_allocs);
    release_one_array(state, state.arrays.debug_canaries);
    release_one_array(state, state.arrays.secret_slots);
    release_one_array(state, state.arrays.free_chunks);
    release_one_array(state, state.arrays.free_slabs);
    release_one_array(state, state.arrays.free_segments);
    release_one_array(state, state.arrays.free_owners);
    state.counters.bytes_mmap = 0;
    state.counters.bytes_in_use = 0;
    state.counters.bytes_cached = 0;
}

template <memory_policy Policy>
[[nodiscard]] auto init_root(core_handle_t& handle, const memory_config_t& cfg,
                             const core_handle_t* owner_id, std::string_view name) noexcept
    -> std::expected<void, memory_error_t>
{
    const auto& provided = cfg.size_classes.empty() ? default_size_classes() : cfg.size_classes;
    const auto handler =
        cfg.on_exhausted != nullptr ? cfg.on_exhausted : &default_exhaustion_handler;
    auto reject_config = [&]() -> std::expected<void, memory_error_t>
    {
        (void)handler(0, 0, cfg.max_rss_bytes);
        return std::unexpected(memory_error_t::invalid_config);
    };
    if (!validate_config(cfg, provided))
    {
        return reject_config();
    }
    const std::size_t page = native_page_size();
    const std::size_t root_bytes = align_up(sizeof(core_state_t), page);
    const std::size_t sync_bytes = align_up(sizeof(sync_members<Policy>), page);
    if (root_bytes + sync_bytes > cfg.max_rss_bytes)
    {
        return reject_config();
    }
    auto* base =
        ::mmap(nullptr, root_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    auto* sync_raw =
        ::mmap(nullptr, sync_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sync_raw == MAP_FAILED)
    {
        (void)::munmap(base, root_bytes);
        return std::unexpected(memory_error_t::exhausted);
    }
    auto& state = *::new (base) core_state_t{};
#ifdef MICRO_MEMORY_DEBUG
    // Account for the two root mappings created before state existed; their
    // munmaps are counted at shutdown.
    state.counters.debug_counters.mmap_calls.store(kTwo);
#endif
    ::new (sync_raw) sync_members<Policy>{};
    auto* sync = static_cast<sync_members<Policy>*>(sync_raw);
    if constexpr (std::same_as<Policy, lock_free_t>)
    {
        state.root.lock_free_sync = sync;
    }
    else if constexpr (std::same_as<Policy, thread_safe_t>)
    {
        state.root.thread_safe_sync = sync;
    }
    state.config = cfg;
    state.root.page_size = page;
    state.root.root_mmap_bytes = root_bytes;
    state.root.sync_storage = static_cast<std::byte*>(sync_raw);
    state.root.sync_bytes = sync_bytes;
    state.root.sync_kind = sync_kind_of<Policy>();
    state.counters.metadata_bytes = root_bytes + sync_bytes;
    state.root.next_chunk_bytes = cfg.chunk_bytes;
    handle = core_handle_t{};
    handle.root = &state;
    handle.identity.sync_kind = state.root.sync_kind;
    handle.identity.kind = core_owner_kind_t::root;
    state.root.root_handle = &handle;
    copy_name(handle.name, name);
    if (const bool arrays_ready = init_arrays<kSmallCaps>(state);
        !init_classes_and_pools(state, provided) || !arrays_ready)
    {
        release_root_arrays(state);
        (void)::munmap(state.root.sync_storage, state.root.sync_bytes);
        (void)::munmap(static_cast<void*>(&state), state.root.root_mmap_bytes);
        handle.root = nullptr;
        return std::unexpected(memory_error_t::exhausted);
    }
    handle.initialized = true;
    handle.identity.epoch = side_table::next_epoch(handle);
    if (!alloc_owner_index(state, handle.identity.owner_index) ||
        !register_owner(state, handle, owner_id))
    {
        side_table::unregister_resource(handle, handle.identity.id);
        release_root_arrays(state);
        (void)::munmap(state.root.sync_storage, state.root.sync_bytes);
        (void)::munmap(static_cast<void*>(&state), state.root.root_mmap_bytes);
        handle.root = nullptr;
        handle.initialized = false;
        return std::unexpected(memory_error_t::exhausted);
    }
    debug_reconcile(handle);
    return {};
}

template <memory_policy Policy>
[[nodiscard]] auto init_child(core_handle_t& handle, const core_handle_t* owner_id,
                              std::string_view name, std::size_t budget, core_owner_kind_t kind,
                              core_handle_t* parent) noexcept -> bool
{
    if (parent == nullptr || !parent->initialized || parent->root == nullptr)
    {
        return false;
    }
    root_lock_t lock(*parent->root);
    core_state_t& state = *parent->root;
    handle = core_handle_t{};
    handle.root = &state;
    handle.identity.parent = parent;
    handle.identity.sync_kind = sync_kind_of<Policy>();
    handle.identity.kind = kind;
    handle.budget = budget;
    handle.identity.scope_depth =
        parent->identity.scope_depth + (kind == core_owner_kind_t::scope ? 1 : 0);
    handle.identity.parent_epoch = parent->identity.epoch;
    handle.identity.closed = parent->identity.closed;
    if (kind == core_owner_kind_t::region)
    {
        copy_name(handle.name, name);
    }
    else
    {
        handle.name = parent->name;
    }
    handle.initialized = true;
    if (!alloc_owner_index(state, handle.identity.owner_index))
    {
        return false;
    }
    handle.identity.epoch = side_table::next_epoch(handle);
    if (!register_owner(state, handle, owner_id))
    {
        return false;
    }
    if (kind != core_owner_kind_t::region)
    {
        state.root.live_children += 1;
    }
    debug_reconcile(handle);
    return true;
}

template <memory_policy Policy>
auto core_init_impl(core_handle_t& handle, const memory_config_t& cfg,
                    const core_handle_t* owner_id, std::string_view name, std::size_t budget,
                    core_owner_kind_t kind, core_handle_t* parent) noexcept
    -> std::expected<void, memory_error_t>
{
    if (kind == core_owner_kind_t::root)
    {
        return init_root<Policy>(handle, cfg, owner_id, name);
    }
    if (parent == nullptr || parent->root == nullptr)
    {
        return std::unexpected(memory_error_t::invalid_config);
    }
    if (!init_child<Policy>(handle, owner_id, name, budget, kind, parent))
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    return {};
}

} // namespace

auto core_thread_token() noexcept -> std::size_t
{
    const auto hashed = std::hash<std::thread::id>{}(std::this_thread::get_id());
    return hash_word(static_cast<std::uintptr_t>(hashed));
}

template <memory_policy Policy>
auto core_init_checked(core_handle_t& handle, const memory_config_t& cfg,
                       const core_handle_t* owner_id, std::string_view name, std::size_t budget,
                       core_owner_kind_t kind, core_handle_t* parent) noexcept
    -> std::expected<void, memory_error_t>
{
    return core_init_impl<Policy>(handle, cfg, owner_id, name, budget, kind, parent);
}

template auto core_init_checked<single_thread_t>(core_handle_t&, const memory_config_t&,
                                                 const core_handle_t*, std::string_view,
                                                 std::size_t, core_owner_kind_t,
                                                 core_handle_t*) noexcept
    -> std::expected<void, memory_error_t>;
template auto core_init_checked<lock_free_t>(core_handle_t&, const memory_config_t&,
                                             const core_handle_t*, std::string_view, std::size_t,
                                             core_owner_kind_t, core_handle_t*) noexcept
    -> std::expected<void, memory_error_t>;
template auto core_init_checked<thread_safe_t>(core_handle_t&, const memory_config_t&,
                                               const core_handle_t*, std::string_view, std::size_t,
                                               core_owner_kind_t, core_handle_t*) noexcept
    -> std::expected<void, memory_error_t>;

template <memory_policy Policy>
auto core_init(core_handle_t& handle, const memory_config_t& cfg, const core_handle_t* owner_id,
               std::string_view name, std::size_t budget, core_owner_kind_t kind,
               core_handle_t* parent) noexcept -> bool
{
    return core_init_checked<Policy>(handle, cfg, owner_id, name, budget, kind, parent).has_value();
}

template auto core_init<single_thread_t>(core_handle_t&, const memory_config_t&,
                                         const core_handle_t*, std::string_view, std::size_t,
                                         core_owner_kind_t, core_handle_t*) noexcept -> bool;
template auto core_init<lock_free_t>(core_handle_t&, const memory_config_t&, const core_handle_t*,
                                     std::string_view, std::size_t, core_owner_kind_t,
                                     core_handle_t*) noexcept -> bool;
template auto core_init<thread_safe_t>(core_handle_t&, const memory_config_t&, const core_handle_t*,
                                       std::string_view, std::size_t, core_owner_kind_t,
                                       core_handle_t*) noexcept -> bool;

auto core_rebind(core_handle_t& handle, const core_handle_t* new_id) noexcept -> void
{
    core_rebind_impl(handle, new_id);
}

auto core_unregister(core_handle_t& handle) noexcept -> void
{
    core_unregister_impl(handle);
}

auto cleanup_thread_handle(core_handle_t& handle) noexcept -> void
{
    core_unregister(handle);
}

auto cleanup_scope_handle(core_handle_t& handle) noexcept -> void
{
    if (!handle.initialized)
    {
        return;
    }
#ifdef MICRO_MEMORY_DEBUG
    if (!core_check_parent_epoch(handle))
    {
        std::abort();
    }
#endif
    if (!core_scope_reset(handle).has_value())
    {
        std::abort();
    }
    core_unregister(handle);
}

[[nodiscard]] auto try_hot_allocate(core_handle_t& handle, std::size_t bytes,
                                    std::size_t alignment) noexcept -> std::byte*
{
    if (std::byte* hot = hot_allocate(*handle.root, handle, bytes, alignment); hot != nullptr)
    {
        return hot;
    }
    if (handle.hot.hot_data == nullptr && bytes <= kHotCacheBytes)
    {
        root_lock_t lock(*handle.root);
        core_state_t& state = *handle.root;
        flush_pending(handle);
        if (ensure_hot_cache(state, handle))
        {
            if (std::byte* hot = hot_allocate(state, handle, bytes, alignment); hot != nullptr)
            {
                flush_pending(handle);
                return hot;
            }
            // Checkout succeeded but the request did not fit: return the
            // unused cache so it does not retain a mapping needlessly.
            release_hot_cache(state, handle);
        }
    }
    return nullptr;
}

auto core_allocate(core_handle_t& handle, std::size_t bytes, std::size_t alignment,
                   bool secret) noexcept -> std::expected<std::byte*, memory_error_t>
{
    if (alignment == 0 || !std::has_single_bit(alignment) ||
        bytes > std::numeric_limits<std::size_t>::max() - alignment)
    {
        return std::unexpected(memory_error_t::alignment_unsupported);
    }
    if (!secret &&
        (handle.identity.kind == core_owner_kind_t::thread ||
         handle.identity.kind == core_owner_kind_t::scope) &&
        handle.initialized && !handle.identity.closed && handle.root != nullptr &&
        handle.root->root.root_handle != nullptr && !handle.root->root.root_handle->identity.closed)
    {
        if (std::byte* hot = try_hot_allocate(handle, bytes, alignment); hot != nullptr)
        {
            return hot;
        }
    }
    return core_allocate_impl(handle, bytes, alignment, secret);
}

auto core_deallocate(core_handle_t& handle, std::byte* ptr, std::size_t bytes,
                     std::size_t alignment) noexcept -> std::expected<void, memory_error_t>
{
    if (ptr == nullptr)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    if (handle.initialized && handle.root != nullptr && hot_deallocate(*handle.root, handle, ptr))
    {
        return {};
    }
    return core_deallocate_impl(
        handle, ptr, deallocate_args_t{.requested_bytes = bytes, .requested_alignment = alignment});
}

auto core_scope_reset(core_handle_t& handle) noexcept -> std::expected<void, memory_error_t>
{
    return core_scope_reset_impl(handle);
}

auto core_stats(const core_handle_t& handle) noexcept -> memory_stats_t
{
    if (handle.root == nullptr)
    {
        memory_stats_t out{};
        out.region_name = handle.name;
        out.scope_depth = handle.identity.scope_depth;
        return out;
    }
    return core_stats_impl(handle);
}

auto core_close(core_handle_t& handle) noexcept -> void
{
    if (handle.root == nullptr)
    {
        return;
    }
    core_close_impl(handle);
}

auto core_shutdown(core_handle_t& handle) noexcept -> void
{
    core_shutdown_impl(handle);
}

auto core_check_reconciliation(const core_handle_t& handle) noexcept -> bool
{
    if (handle.root == nullptr)
    {
        return true;
    }
    root_lock_t lock(*handle.root);
    return is_reconciled(*handle.root);
}

#ifdef MICRO_MEMORY_DEBUG
auto core_debug_counters(const core_handle_t& handle) noexcept -> core_debug_counters_t
{
    return handle.root != nullptr ? handle.root->counters.debug_counters.snapshot()
                                  : handle.final_counters;
}
#endif

auto core_check_parent_epoch(const core_handle_t& handle) noexcept -> bool
{
    if (handle.identity.parent == nullptr || !handle.identity.parent->initialized)
    {
        return false;
    }
    return handle.identity.parent_epoch == handle.identity.parent->identity.epoch;
}

auto core_munmap(core_state_t& state, std::size_t chunk_index) noexcept -> void
{
    if (chunk_index >= state.arrays.chunks.capacity)
    {
        return;
    }
    auto& chunk = checked_at(state.arrays.chunks, chunk_index);
    if (!chunk.links.active)
    {
        return;
    }
    unlink_cached_chunk(state, chunk_index);
    if (chunk.mapping.secret)
    {
        side_table::unregister_secret_range(
            *state.root.root_handle, chunk.mapping.map_base,
            byte_end(chunk.mapping.map_base, chunk.mapping.map_len));
    }
    (void)::munmap(chunk.mapping.map_base, chunk.mapping.map_len);
#ifdef MICRO_MEMORY_DEBUG
    ++state.counters.debug_counters.munmap_calls;
#endif
    if (chunk.mapping.map_len > state.counters.bytes_mmap ||
        chunk.mapping.map_len > state.counters.bytes_cached)
    {
        std::abort();
    }
    state.counters.bytes_mmap -= chunk.mapping.map_len;
    state.counters.bytes_cached -= chunk.mapping.map_len;
    state.counters.chunk_count -= 1;
    chunk = chunk_t{};
    push_index_grow<kInitialChunks>(state, state.arrays.free_chunks, chunk_index);
}

auto core_register_secret_range(core_handle_t& handle, const std::byte* begin,
                                const std::byte* end) noexcept -> void
{
    side_table::register_secret_range(handle, begin, end);
}

auto core_unregister_secret_range(core_handle_t& handle, const std::byte* begin,
                                  const std::byte* end) noexcept -> void
{
    side_table::unregister_secret_range(handle, begin, end);
}

auto core_is_secret_address(const core_handle_t& handle, const std::byte* ptr) noexcept -> bool
{
    return side_table::is_secret_range(handle, ptr);
}

} // namespace micro::memory::detail
