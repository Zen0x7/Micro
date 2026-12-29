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
    {
        core_state_t& state = *handle.root;
        if (state.sync_kind == sync_kind_t::lock_free)
        {
            spin_.emplace(state);
        }
        else if (state.sync_kind == sync_kind_t::thread_safe)
        {
            mutex_ = &std::launder(static_cast<sync_members<thread_safe_t>*>(state.sync_storage))
                          ->mutex;
#if defined(MICRO_MEMORY_DEBUG)
            state.debug_counters.lock_acquisitions.fetch_add(1, std::memory_order_relaxed);
#endif
            mutex_->lock();
        }
    }

    side_guard_t(const side_guard_t&) = delete;
    auto operator=(const side_guard_t&) -> side_guard_t& = delete;
    side_guard_t(side_guard_t&&) = delete;
    auto operator=(side_guard_t&&) -> side_guard_t& = delete;

    ~side_guard_t()
    {
        if (mutex_ != nullptr)
        {
            mutex_->unlock();
        }
    }

  private:
    std::optional<spin_guard_t> spin_;
    std::recursive_mutex* mutex_ = nullptr;
};

[[nodiscard]] auto needs_growth(std::size_t used, std::size_t capacity) noexcept -> bool
{
    return capacity == 0 || (used + 1) * kPercent > capacity * kLoadPercent;
}

[[nodiscard]] auto find_id_slot(const mmap_array_t<id_entry_t>& table,
                                const void* owner_id) noexcept -> std::size_t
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
[[nodiscard]] auto probe_insert(mmap_array_t<T>& table, std::size_t start,
                                const T& entry) noexcept -> bool
{
    if (table.capacity == 0)
    {
        return false;
    }
    const std::size_t mask = table.capacity - 1;
    std::size_t cursor = start & mask;
    std::size_t tombstone = kNoIndex;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, cursor);
        if (!candidate.active)
        {
            if (candidate.tombstone)
            {
                if (tombstone == kNoIndex)
                {
                    tombstone = cursor;
                }
            }
            else
            {
                candidate = entry;
                ++table.used;
                return true;
            }
        }
        cursor = (cursor + 1) & mask;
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
    const std::size_t grown = state.id_map.capacity == 0 ? kInitialHashCapacity
                                                         : state.id_map.capacity * 2;
    return grow_hash(state, state.id_map, grown, insert_id_entry);
}

[[nodiscard]] auto find_alloc_slot(const mmap_array_t<alloc_entry_t>& table,
                                   const void* ptr) noexcept -> std::size_t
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
    const std::size_t grown = state.debug_allocs.capacity == 0 ? kInitialAllocCapacity
                                                               : state.debug_allocs.capacity * 2;
    return grow_hash(state, state.debug_allocs, grown, insert_alloc_entry);
}

[[nodiscard]] auto find_canary_slot(const mmap_array_t<canary_entry_t>& table,
                                    const void* ptr) noexcept -> std::size_t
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
    const std::size_t grown = state.debug_canaries.capacity == 0
                                  ? kInitialCanaryCapacity
                                  : state.debug_canaries.capacity * 2;
    return grow_hash(state, state.debug_canaries, grown, insert_canary_entry);
}

// Secret ranges form a sorted compact array per root: one entry per registered
// chunk or handler segment, not one per page. Lookup is O(log n) with binary
// search, registration/unregistration O(log n + n) in the number of ranges.
[[nodiscard]] auto lower_bound_range(const core_state_t& state,
                                     std::uintptr_t addr) noexcept -> std::size_t
{
    std::size_t low = 0;
    std::size_t high = state.ranges.used;
    while (low < high)
    {
        const std::size_t mid = low + ((high - low) / kTwo);
        if (checked_at(state.ranges, mid).begin < addr)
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

auto insert_range_at(core_state_t& state, std::size_t pos,
                     const secret_range_t& entry) noexcept -> void
{
    if (!array_reserve<kInitialRangeCapacity>(state, state.ranges, state.ranges.used + 1))
    {
        side_table_fatal("secret range registration");
    }
    for (std::size_t idx = state.ranges.used; idx > pos; --idx)
    {
        checked_at(state.ranges, idx) = checked_at(state.ranges, idx - 1);
    }
    checked_at(state.ranges, pos) = entry;
    ++state.ranges.used;
}

[[nodiscard]] auto find_handler_slot(const mmap_array_t<handler_rec_t>& table,
                                     const void* ptr) noexcept -> std::size_t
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
    const std::size_t grown = state.side_handlers.capacity == 0 ? kInitialHashCapacity
                                                           : state.side_handlers.capacity * 2;
    return grow_hash(state, state.side_handlers, grown, insert_handler_entry);
}

} // namespace

auto register_resource(core_handle_t& handle, const void* owner_id, std::size_t thread_token) noexcept
    -> void
{
    if (owner_id == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.id_map.used, state.id_map.capacity) && !rehash_ids(state))
    {
        side_table_fatal("resource registration");
    }
    const std::size_t existing = find_id_slot(state.id_map, owner_id);
    if (existing == kNoIndex)
    {
        const id_entry_t entry{.id = owner_id, .owner_index = handle.owner_index, .active = true};
        if (!insert_id_entry(state.id_map, entry))
        {
            if (!rehash_ids(state) || !insert_id_entry(state.id_map, entry))
            {
                side_table_fatal("resource registration");
            }
        }
    }
    else
    {
        checked_at(state.id_map, existing) =
            id_entry_t{.id = owner_id, .owner_index = handle.owner_index, .active = true};
    }
    (void)thread_token;
    if (handle.owner_index < state.owners.capacity)
    {
        auto& owner = checked_at(state.owners, handle.owner_index);
        if (owner.active)
        {
            owner.owner_tid = std::this_thread::get_id();
        }
    }
}

auto unregister_resource(core_handle_t& handle, const void* owner_id) noexcept -> void
{
    if (owner_id == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_id_slot(state.id_map, owner_id);
    if (slot < state.id_map.capacity)
    {
        auto& entry = checked_at(state.id_map, slot);
        entry = id_entry_t{};
        entry.tombstone = true;
        if (state.id_map.used != 0)
        {
            --state.id_map.used;
        }
    }
}

auto next_epoch(core_handle_t& handle) noexcept -> std::size_t
{
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    state.epoch_counter += 1;
    return state.epoch_counter;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters) - fixed side-table signature
auto register_allocation(core_handle_t& handle, const void* owner_id, void* ptr, std::size_t bytes,
                         std::size_t alignment, bool secret, std::size_t epoch,
                         std::size_t canary) noexcept -> void
{
#if defined(MICRO_MEMORY_DEBUG)
    if (owner_id == nullptr || ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.debug_allocs.used, state.debug_allocs.capacity) &&
        !rehash_allocs(state))
    {
        side_table_fatal("allocation registration");
    }
    const alloc_entry_t entry{.id = owner_id,
                              .ptr = ptr,
                              .bytes = bytes,
                              .alignment = alignment,
                              .epoch = epoch,
                              .canary = canary,
                              .secret = secret,
                              .active = true};
    const std::size_t slot = find_alloc_slot(state.debug_allocs, ptr);
    if (slot == kNoIndex)
    {
        if (insert_alloc_entry(state.debug_allocs, entry))
        {
            return;
        }
        if (!rehash_allocs(state) || !insert_alloc_entry(state.debug_allocs, entry))
        {
            side_table_fatal("allocation registration");
        }
        return;
    }
    checked_at(state.debug_allocs, slot) = entry;
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
    (void)bytes;
    (void)alignment;
    (void)secret;
    (void)epoch;
    (void)canary;
#endif
}

auto unregister_allocation(core_handle_t& handle, const void* owner_id, void* ptr) noexcept -> void
{
#if defined(MICRO_MEMORY_DEBUG)
    if (owner_id == nullptr || ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_alloc_slot(state.debug_allocs, ptr);
    if (slot < state.debug_allocs.capacity && checked_at(state.debug_allocs, slot).id == owner_id)
    {
        checked_at(state.debug_allocs, slot) = alloc_entry_t{};
        checked_at(state.debug_allocs, slot).tombstone = true;
        if (state.debug_allocs.used != 0)
        {
            --state.debug_allocs.used;
        }
    }
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
#endif
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) - fixed side-table signature
auto query_allocation(const core_handle_t& handle, const void* owner_id,
                      const void* ptr) noexcept -> std::optional<allocation_info_t>
{
#if defined(MICRO_MEMORY_DEBUG)
    if (owner_id == nullptr || ptr == nullptr)
    {
        return std::nullopt;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t slot = find_alloc_slot(state.debug_allocs, ptr);
    if (slot < state.debug_allocs.capacity && checked_at(state.debug_allocs, slot).id == owner_id)
    {
        const auto& entry = checked_at(state.debug_allocs, slot);
        return allocation_info_t{.epoch = entry.epoch,
                                 .canary = entry.canary,
                                 .secret = entry.secret};
    }
    return std::nullopt;
#else
    (void)handle;
    (void)owner_id;
    (void)ptr;
    return std::nullopt;
#endif
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) - fixed side-table signature
auto register_canary(core_handle_t& handle, void* ptr, std::size_t bytes,
                     std::size_t canary) noexcept -> void
{
#if defined(MICRO_MEMORY_DEBUG)
    if (ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.debug_canaries.used, state.debug_canaries.capacity) &&
        !rehash_canaries(state))
    {
        side_table_fatal("canary registration");
    }
    const canary_entry_t entry{.ptr = ptr, .bytes = bytes, .canary = canary, .active = true};
    const std::size_t slot = find_canary_slot(state.debug_canaries, ptr);
    if (slot == kNoIndex)
    {
        if (insert_canary_entry(state.debug_canaries, entry))
        {
            return;
        }
        if (!rehash_canaries(state) || !insert_canary_entry(state.debug_canaries, entry))
        {
            side_table_fatal("canary registration");
        }
        return;
    }
    checked_at(state.debug_canaries, slot) = entry;
#else
    (void)handle;
    (void)ptr;
    (void)bytes;
    (void)canary;
#endif
}

auto check_canary(const core_handle_t& handle, const void* ptr, std::size_t canary) noexcept
    -> bool
{
#if defined(MICRO_MEMORY_DEBUG)
    if (ptr == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t slot = find_canary_slot(state.debug_canaries, ptr);
    if (slot >= state.debug_canaries.capacity)
    {
        return false;
    }
    const canary_entry_t entry = checked_at(state.debug_canaries, slot);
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
    const auto expected = static_cast<unsigned char>(entry.canary & kCanaryMaskByte);
    const auto bytes = std::span<const unsigned char>(
        static_cast<const unsigned char*>(ptr), entry.bytes);
    return std::ranges::all_of(bytes.subspan(entry.bytes - width),
                               [expected](auto value) { return value == expected; });
#else
    (void)handle;
    (void)ptr;
    (void)canary;
    return true;
#endif
}
// NOLINTEND(bugprone-easily-swappable-parameters)

auto check_thread_token(const core_handle_t& handle, const void* owner_id) noexcept -> bool
{
#if defined(MICRO_MEMORY_DEBUG)
    if (owner_id == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t slot = find_id_slot(state.id_map, owner_id);
    if (slot >= state.id_map.capacity)
    {
        return true;
    }
    const auto& entry = checked_at(state.id_map, slot);
    if (entry.owner_index >= state.owners.capacity)
    {
        return true;
    }
    return checked_at(state.owners, entry.owner_index).owner_tid == std::this_thread::get_id();
#else
    (void)handle;
    (void)owner_id;
    return true;
#endif
}

auto register_secret_range(core_handle_t& handle, const void* begin,
                           const void* end) noexcept -> void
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
    if (pos < state.ranges.used && checked_at(state.ranges, pos).begin == first)
    {
        checked_at(state.ranges, pos).end = last;
        return;
    }
#if defined(MICRO_MEMORY_DEBUG)
    if (pos > 0 && checked_at(state.ranges, pos - 1).end > first)
    {
        side_table_fatal("overlapping secret range registration");
    }
#endif
    insert_range_at(state, pos, secret_range_t{.begin = first, .end = last});
}

auto unregister_secret_range(core_handle_t& handle, const void* begin,
                             const void* end) noexcept -> void
{
    (void)end;
    if (begin == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t pos = lower_bound_range(state, ptr_addr(begin));
    if (pos >= state.ranges.used || checked_at(state.ranges, pos).begin != ptr_addr(begin))
    {
        return;
    }
    for (std::size_t idx = pos + 1; idx < state.ranges.used; ++idx)
    {
        checked_at(state.ranges, idx - 1) = checked_at(state.ranges, idx);
    }
    --state.ranges.used;
}

auto is_secret_range(const core_handle_t& handle, const void* ptr) noexcept -> bool
{
    if (ptr == nullptr || handle.root == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t pos = lower_bound_range(state, ptr_addr(ptr));
    return pos > 0 && ptr_addr(ptr) < checked_at(state.ranges, pos - 1).end;
}

auto register_handler_segment(core_handle_t& handle, void* ptr, std::size_t bytes,
                              void (*release)(segment_t&) noexcept) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    if (needs_growth(state.side_handlers.used, state.side_handlers.capacity) &&
        !rehash_handlers(state))
    {
        side_table_fatal("handler segment registration");
    }
    const handler_rec_t entry{.ptr = ptr, .bytes = bytes, .active = true, .release = release};
    const std::size_t slot = find_handler_slot(state.side_handlers, ptr);
    if (slot < state.side_handlers.capacity)
    {
        checked_at(state.side_handlers, slot) = entry;
        return;
    }
    if (insert_handler_entry(state.side_handlers, entry))
    {
        return;
    }
    if (!rehash_handlers(state) || !insert_handler_entry(state.side_handlers, entry))
    {
        side_table_fatal("handler segment registration");
    }
}

auto unregister_handler_segment(core_handle_t& handle, void* ptr) noexcept -> void
{
    if (ptr == nullptr)
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t slot = find_handler_slot(state.side_handlers, ptr);
    if (slot < state.side_handlers.capacity)
    {
        checked_at(state.side_handlers, slot) = handler_rec_t{};
        checked_at(state.side_handlers, slot).tombstone = true;
        if (state.side_handlers.used != 0)
        {
            --state.side_handlers.used;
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
        const std::size_t slot = find_handler_slot(state.side_handlers, seg.data);
        if (slot < state.side_handlers.capacity)
        {
            release = checked_at(state.side_handlers, slot).release;
            checked_at(state.side_handlers, slot) = handler_rec_t{};
            checked_at(state.side_handlers, slot).tombstone = true;
            if (state.side_handlers.used != 0)
            {
                --state.side_handlers.used;
            }
        }
    }
    if (release != nullptr)
    {
        release(seg);
    }
}

} // namespace micro::memory::detail::side_table
