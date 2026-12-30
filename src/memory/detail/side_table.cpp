// SPDX-License-Identifier: AGPL-3.0-only

#include "core.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <micro/memory/detail/side_table.hpp>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace micro::memory::detail::side_table
{

namespace
{

inline constexpr std::size_t kInitialHashCapacity = 32;
inline constexpr std::size_t kInitialCanaryCapacity = 64;
inline constexpr std::size_t kInitialAllocCapacity = 128;
inline constexpr std::size_t kInitialRangeCapacity = 16;
inline constexpr std::size_t kTwo = 2;

struct canary_byte_predicate_t
{
    std::byte expected;

    [[nodiscard]] auto operator()(std::byte value) const noexcept -> bool
    {
        return value == expected;
    }
};

// Side-table registrations must never silently drop on mmap failure. Diagnostics
// use write(2) with static literals: zero heap, zero stdio buffering.
[[noreturn]] auto side_table_fatal(std::string_view reason) noexcept -> void
{
    constexpr std::string_view kPrefix = "micro::memory: side-table mmap failure: ";
    constexpr std::string_view kNewline = "\n";
    (void)::write(STDERR_FILENO, kPrefix.data(), kPrefix.size());
    (void)::write(STDERR_FILENO, reason.data(), reason.size());
    (void)::write(STDERR_FILENO, kNewline.data(), kNewline.size());
    std::abort();
}

class side_guard_t
{
  public:
    explicit side_guard_t(const core_handle_t& handle) noexcept
        : spin_(make_spin(*handle.root)), lock_(make_lock(*handle.root))
    {
    }

    side_guard_t(const side_guard_t&) = delete;
    auto operator=(const side_guard_t&) -> side_guard_t& = delete;
    side_guard_t(side_guard_t&&) = delete;
    auto operator=(side_guard_t&&) -> side_guard_t& = delete;
    ~side_guard_t() = default;

  private:
    [[nodiscard]] static auto make_spin(core_state_t& state) noexcept -> std::optional<spin_guard_t>
    {
        if (state.root.sync_kind == sync_kind_t::lock_free)
        {
            return std::optional<spin_guard_t>(std::in_place, state,
                                               state.root.lock_free_sync->side_spin);
        }
        return std::nullopt;
    }

    [[nodiscard]] static auto make_lock(core_state_t& state) noexcept
        -> std::optional<std::unique_lock<std::mutex>>
    {
        if (state.root.sync_kind != sync_kind_t::thread_safe)
        {
            return std::nullopt;
        }
#ifdef MICRO_MEMORY_DEBUG
        state.counters.debug_counters.lock_acquisitions.fetch_add(1);
#endif
        return std::optional<std::unique_lock<std::mutex>>(std::in_place,
                                                           state.root.thread_safe_sync->side_mutex);
    }

    std::optional<spin_guard_t> spin_;
    std::optional<std::unique_lock<std::mutex>> lock_;
};

[[nodiscard]] auto needs_growth(std::size_t used, std::size_t capacity) noexcept -> bool
{
    return capacity == 0 || (used + 1) * kPercent > capacity * kLoadPercent;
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

// Open addressing with tombstone reuse: used counts active entries, and
// unregistration decrements it when marking a tombstone, so tables never grow
// with churn and never saturate with tombstones.
template <class T>
[[nodiscard]] auto probe_insert(mmap_array_t<T>& table, std::size_t start, const T& entry) noexcept
    -> bool
{
    if (table.capacity == 0)
    {
        return false;
    }
    const std::size_t capacity = table.capacity;
    const std::size_t mask = capacity - 1;
    std::size_t tombstone = kNoIndex;
    for (std::size_t step = 0; step < capacity; ++step)
    {
        const std::size_t cursor = (start + step) & mask;
        auto& candidate = checked_at(table, cursor);
        if (candidate.active)
        {
            continue;
        }
        if (!candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return true;
        }
        if (tombstone == kNoIndex)
        {
            tombstone = cursor;
        }
    }
    if (tombstone != kNoIndex)
    {
        checked_at(table, tombstone) = entry;
        return true;
    }
    return false;
}

[[nodiscard]] auto insert_id_entry(mmap_array_t<id_entry_t>& table,
                                   const id_entry_t& entry) noexcept -> bool
{
    return probe_insert(table, hash_word(ptr_addr(entry.id)), entry);
}

auto rehash_ids(core_state_t& state) noexcept -> bool
{
    const std::size_t grown =
        state.arrays.id_map.capacity == 0 ? kInitialHashCapacity : state.arrays.id_map.capacity * 2;
    return grow_hash(state, state.arrays.id_map, grown, insert_id_entry);
}

[[nodiscard]] auto find_alloc_slot(const mmap_array_t<alloc_entry_t>& table,
                                   const std::byte* ptr) noexcept -> std::size_t
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        const auto& entry = checked_at(table, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.ptr == ptr)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

[[nodiscard]] auto insert_alloc_entry(mmap_array_t<alloc_entry_t>& table,
                                      const alloc_entry_t& entry) noexcept -> bool
{
    return probe_insert(table, hash_word(ptr_addr(entry.ptr)), entry);
}

auto rehash_allocs(core_state_t& state) noexcept -> bool
{
    const std::size_t grown = state.arrays.debug_allocs.capacity == 0
                                  ? kInitialAllocCapacity
                                  : state.arrays.debug_allocs.capacity * 2;
    return grow_hash(state, state.arrays.debug_allocs, grown, insert_alloc_entry);
}

[[nodiscard]] auto find_canary_slot(const mmap_array_t<canary_entry_t>& table,
                                    const std::byte* ptr) noexcept -> std::size_t
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        const auto& entry = checked_at(table, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.ptr == ptr)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

[[nodiscard]] auto insert_canary_entry(mmap_array_t<canary_entry_t>& table,
                                       const canary_entry_t& entry) noexcept -> bool
{
    return probe_insert(table, hash_word(ptr_addr(entry.ptr)), entry);
}

auto rehash_canaries(core_state_t& state) noexcept -> bool
{
    const std::size_t grown = state.arrays.debug_canaries.capacity == 0
                                  ? kInitialCanaryCapacity
                                  : state.arrays.debug_canaries.capacity * 2;
    return grow_hash(state, state.arrays.debug_canaries, grown, insert_canary_entry);
}

// Secret ranges form a sorted compact array per root: one entry per registered
// chunk or handler segment, not one per page. Lookup is O(log n) with binary
// search, registration/unregistration O(log n + n) in the number of ranges.
[[nodiscard]] auto lower_bound_range(const core_state_t& state, std::uintptr_t addr) noexcept
    -> std::size_t
{
    std::size_t low = 0;
    std::size_t high = state.arrays.ranges.used;
    while (low < high)
    {
        const std::size_t mid = low + ((high - low) / kTwo);
        if (checked_at(state.arrays.ranges, mid).begin < addr)
        {
            low = mid + 1;
        }
        else
        {
            high = mid;
        }
    }
    return low;
}

auto insert_range_at(core_state_t& state, std::size_t pos, const secret_range_t& entry) noexcept
    -> void
{
    if (!array_reserve<kInitialRangeCapacity>(state, state.arrays.ranges,
                                              state.arrays.ranges.used + 1))
    {
        side_table_fatal("secret range registration");
    }
    for (std::size_t idx = state.arrays.ranges.used; idx > pos; --idx)
    {
        checked_at(state.arrays.ranges, idx) = checked_at(state.arrays.ranges, idx - 1);
    }
    checked_at(state.arrays.ranges, pos) = entry;
    ++state.arrays.ranges.used;
}

[[nodiscard]] auto find_handler_slot(const mmap_array_t<handler_rec_t>& table,
                                     const std::byte* ptr) noexcept -> std::size_t
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        const auto& entry = checked_at(table, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.ptr == ptr)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

[[nodiscard]] auto insert_handler_entry(mmap_array_t<handler_rec_t>& table,
                                        const handler_rec_t& entry) noexcept -> bool
{
    return probe_insert(table, hash_word(ptr_addr(entry.ptr)), entry);
}

auto rehash_handlers(core_state_t& state) noexcept -> bool
{
    const std::size_t grown = state.arrays.side_handlers.capacity == 0
                                  ? kInitialHashCapacity
                                  : state.arrays.side_handlers.capacity * 2;
    return grow_hash(state, state.arrays.side_handlers, grown, insert_handler_entry);
}

} // namespace

auto register_resource(core_handle_t& handle, const core_handle_t* owner_id,
                       std::size_t thread_token) noexcept -> void
{
    if (owner_id == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.arrays.id_map.used, state.arrays.id_map.capacity) && !rehash_ids(state))
    {
        side_table_fatal("resource registration");
    }
    if (const std::size_t existing = find_id_slot(state.arrays.id_map, owner_id);
        existing == kNoIndex)
    {
        const id_entry_t entry{
            .id = owner_id, .owner_index = handle.identity.owner_index, .active = true};
        if (!insert_id_entry(state.arrays.id_map, entry) &&
            (!rehash_ids(state) || !insert_id_entry(state.arrays.id_map, entry)))
        {
            side_table_fatal("resource registration");
        }
    }
    else
    {
        checked_at(state.arrays.id_map, existing) =
            id_entry_t{.id = owner_id, .owner_index = handle.identity.owner_index, .active = true};
    }
    (void)thread_token;
    if (handle.identity.owner_index < state.arrays.owners.capacity)
    {
        auto& owner = checked_at(state.arrays.owners, handle.identity.owner_index);
        if (owner.active)
        {
            owner.owner_tid = std::this_thread::get_id();
        }
    }
}

auto unregister_resource(core_handle_t& handle, const core_handle_t* owner_id) noexcept -> void
{
    if (owner_id == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_id_slot(state.arrays.id_map, owner_id);
    if (slot < state.arrays.id_map.capacity)
    {
        auto& entry = checked_at(state.arrays.id_map, slot);
        entry = id_entry_t{};
        entry.tombstone = true;
        if (state.arrays.id_map.used != 0)
        {
            --state.arrays.id_map.used;
        }
    }
}

auto next_epoch(core_handle_t& handle) noexcept -> std::size_t
{
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    state.root.epoch_counter += 1;
    return state.root.epoch_counter;
}

auto register_allocation(core_handle_t& handle, const core_handle_t* owner_id, std::byte* ptr,
                         const allocation_registration_t& registration) noexcept -> void
{
#ifdef MICRO_MEMORY_DEBUG
    if (owner_id == nullptr || ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.arrays.debug_allocs.used, state.arrays.debug_allocs.capacity) &&
        !rehash_allocs(state))
    {
        side_table_fatal("allocation registration");
    }
    const alloc_entry_t entry{.id = owner_id,
                              .ptr = ptr,
                              .bytes = registration.bytes,
                              .alignment = registration.alignment,
                              .epoch = registration.epoch,
                              .canary = registration.canary,
                              .secret = registration.secret,
                              .active = true};
    const std::size_t slot = find_alloc_slot(state.arrays.debug_allocs, ptr);
    if (slot == kNoIndex)
    {
        if (insert_alloc_entry(state.arrays.debug_allocs, entry))
        {
            return;
        }
        if (!rehash_allocs(state) || !insert_alloc_entry(state.arrays.debug_allocs, entry))
        {
            side_table_fatal("allocation registration");
        }
        return;
    }
    checked_at(state.arrays.debug_allocs, slot) = entry;
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
    (void)registration;
#endif
}

auto unregister_allocation(core_handle_t& handle, const core_handle_t* owner_id,
                           const std::byte* ptr) noexcept -> void
{
#ifdef MICRO_MEMORY_DEBUG
    if (owner_id == nullptr || ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_alloc_slot(state.arrays.debug_allocs, ptr);
    if (slot < state.arrays.debug_allocs.capacity &&
        checked_at(state.arrays.debug_allocs, slot).id == owner_id)
    {
        checked_at(state.arrays.debug_allocs, slot) = alloc_entry_t{};
        checked_at(state.arrays.debug_allocs, slot).tombstone = true;
        if (state.arrays.debug_allocs.used != 0)
        {
            --state.arrays.debug_allocs.used;
        }
    }
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
#endif
}

auto query_allocation(const core_handle_t& handle, const core_handle_t* owner_id,
                      const std::byte* ptr) noexcept -> std::optional<allocation_info_t>
{
#ifdef MICRO_MEMORY_DEBUG
    if (owner_id == nullptr || ptr == nullptr)
    {
        return std::nullopt;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    if (const std::size_t slot = find_alloc_slot(state.arrays.debug_allocs, ptr);
        slot < state.arrays.debug_allocs.capacity &&
        checked_at(state.arrays.debug_allocs, slot).id == owner_id)
    {
        const auto& entry = checked_at(state.arrays.debug_allocs, slot);
        return allocation_info_t{
            .epoch = entry.epoch, .canary = entry.canary, .secret = entry.secret};
    }
    return std::nullopt;
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
    return std::nullopt;
#endif
}

auto register_canary(core_handle_t& handle, const canary_registration_t& registration) noexcept
    -> void
{
#ifdef MICRO_MEMORY_DEBUG
    if (registration.ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.arrays.debug_canaries.used, state.arrays.debug_canaries.capacity) &&
        !rehash_canaries(state))
    {
        side_table_fatal("canary registration");
    }
    const canary_entry_t entry{.ptr = registration.ptr,
                               .bytes = registration.bytes,
                               .canary = registration.canary,
                               .active = true};
    const std::size_t slot = find_canary_slot(state.arrays.debug_canaries, registration.ptr);
    if (slot == kNoIndex)
    {
        if (insert_canary_entry(state.arrays.debug_canaries, entry))
        {
            return;
        }
        if (!rehash_canaries(state) || !insert_canary_entry(state.arrays.debug_canaries, entry))
        {
            side_table_fatal("canary registration");
        }
        return;
    }
    checked_at(state.arrays.debug_canaries, slot) = entry;
#else
    (void)handle;
    (void)registration;
#endif
}

auto check_canary(const core_handle_t& handle, const std::byte* ptr, std::size_t canary) noexcept
    -> bool
{
#ifdef MICRO_MEMORY_DEBUG
    if (ptr == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t slot = find_canary_slot(state.arrays.debug_canaries, ptr);
    if (slot >= state.arrays.debug_canaries.capacity)
    {
        return false;
    }
    const canary_entry_t entry = checked_at(state.arrays.debug_canaries, slot);
    if (entry.canary != canary)
    {
        return false;
    }
    constexpr std::size_t kWord = sizeof(std::size_t);
    const std::size_t width = entry.bytes < kWord ? entry.bytes : kWord;
    if (width == 0)
    {
        return true;
    }
    const auto expected = static_cast<std::byte>(entry.canary & kCanaryMaskByte);
    const auto bytes = std::span<const std::byte>(ptr, entry.bytes);
    return std::ranges::all_of(bytes.subspan(entry.bytes - width),
                               canary_byte_predicate_t{.expected = expected});
#else
    (void)handle;
    (void)ptr;
    (void)canary;
    return true;
#endif
}

auto check_thread_token(const core_handle_t& handle, const core_handle_t* owner_id) noexcept -> bool
{
#ifdef MICRO_MEMORY_DEBUG
    if (owner_id == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t slot = find_id_slot(state.arrays.id_map, owner_id);
    if (slot >= state.arrays.id_map.capacity)
    {
        return true;
    }
    const auto& entry = checked_at(state.arrays.id_map, slot);
    if (entry.owner_index >= state.arrays.owners.capacity)
    {
        return true;
    }
    return checked_at(state.arrays.owners, entry.owner_index).owner_tid ==
           std::this_thread::get_id();
#else
    (void)handle;
    (void)owner_id;
    return true;
#endif
}

auto register_secret_range(core_handle_t& handle, const std::byte* begin,
                           const std::byte* end) noexcept -> void
{
    if (begin == nullptr || end == nullptr || ptr_addr(begin) >= ptr_addr(end))
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const auto first = ptr_addr(begin);
    const auto last = ptr_addr(end);
    const std::size_t pos = lower_bound_range(state, first);
    if (pos < state.arrays.ranges.used && checked_at(state.arrays.ranges, pos).begin == first)
    {
        checked_at(state.arrays.ranges, pos).end = last;
        return;
    }
#ifdef MICRO_MEMORY_DEBUG
    if (pos > 0 && checked_at(state.arrays.ranges, pos - 1).end > first)
    {
        side_table_fatal("overlapping secret range registration");
    }
#endif
    insert_range_at(state, pos, secret_range_t{.begin = first, .end = last});
}

auto unregister_secret_range(core_handle_t& handle, const std::byte* begin,
                             const std::byte* end) noexcept -> void
{
    (void)end;
    if (begin == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t pos = lower_bound_range(state, ptr_addr(begin));
    if (pos >= state.arrays.ranges.used ||
        checked_at(state.arrays.ranges, pos).begin != ptr_addr(begin))
    {
        return;
    }
    for (std::size_t idx = pos + 1; idx < state.arrays.ranges.used; ++idx)
    {
        checked_at(state.arrays.ranges, idx - 1) = checked_at(state.arrays.ranges, idx);
    }
    --state.arrays.ranges.used;
}

auto is_secret_range(const core_handle_t& handle, const std::byte* ptr) noexcept -> bool
{
    if (ptr == nullptr || handle.root == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t pos = lower_bound_range(state, ptr_addr(ptr));
    return pos > 0 && ptr_addr(ptr) < checked_at(state.arrays.ranges, pos - 1).end;
}

auto register_handler_segment(core_handle_t& handle,
                              const handler_segment_registration_t& registration) noexcept -> void
{
    const std::byte* ptr = registration.ptr;
    if (ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.arrays.side_handlers.used, state.arrays.side_handlers.capacity) &&
        !rehash_handlers(state))
    {
        side_table_fatal("handler segment registration");
    }
    const handler_rec_t entry{.ptr = registration.ptr,
                              .bytes = registration.bytes,
                              .active = true,
                              .release = registration.release};
    if (const std::size_t slot = find_handler_slot(state.arrays.side_handlers, ptr);
        slot < state.arrays.side_handlers.capacity)
    {
        checked_at(state.arrays.side_handlers, slot) = entry;
        return;
    }
    if (insert_handler_entry(state.arrays.side_handlers, entry))
    {
        return;
    }
    if (!rehash_handlers(state) || !insert_handler_entry(state.arrays.side_handlers, entry))
    {
        side_table_fatal("handler segment registration");
    }
}

auto unregister_handler_segment(core_handle_t& handle, const std::byte* ptr) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_handler_slot(state.arrays.side_handlers, ptr);
    if (slot < state.arrays.side_handlers.capacity)
    {
        checked_at(state.arrays.side_handlers, slot) = handler_rec_t{};
        checked_at(state.arrays.side_handlers, slot).tombstone = true;
        if (state.arrays.side_handlers.used != 0)
        {
            --state.arrays.side_handlers.used;
        }
    }
}

auto release_handler_segment(core_handle_t& handle, segment_t& seg) noexcept -> void
{
    if (seg.data == nullptr)
    {
        return;
    }
    void (*release)(segment_t&) noexcept = nullptr;
    {
        side_guard_t guard(handle);
        core_state_t& state = *handle.root;
        const std::size_t slot = find_handler_slot(state.arrays.side_handlers, seg.data);
        if (slot < state.arrays.side_handlers.capacity)
        {
            release = checked_at(state.arrays.side_handlers, slot).release;
            checked_at(state.arrays.side_handlers, slot) = handler_rec_t{};
            checked_at(state.arrays.side_handlers, slot).tombstone = true;
            if (state.arrays.side_handlers.used != 0)
            {
                --state.arrays.side_handlers.used;
            }
        }
    }
    if (release != nullptr)
    {
        release(seg);
    }
}

} // namespace micro::memory::detail::side_table
