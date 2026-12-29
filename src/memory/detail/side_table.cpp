// SPDX-License-Identifier: AGPL-3.0-only

#include "core.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <micro/memory/detail/side_table.hpp>
#include <mutex>
#include <optional>
#include <thread>

namespace micro::memory::detail::side_table
{

namespace
{

inline constexpr std::size_t kInitialHashCapacity = 32;
inline constexpr std::size_t kInitialCanaryCapacity = 64;
inline constexpr std::size_t kInitialAllocCapacity = 128;
inline constexpr std::size_t kInitialRangeCapacity = 16;
inline constexpr std::size_t kTwo = 2;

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

auto insert_id_entry(mmap_array_t<id_entry_t>& table, const id_entry_t& entry) noexcept -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.id)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, slot);
        if (!candidate.active && !candidate.tombstone)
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

auto insert_alloc_entry(mmap_array_t<alloc_entry_t>& table, const alloc_entry_t& entry) noexcept
    -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, slot);
        if (!candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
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

auto insert_canary_entry(mmap_array_t<canary_entry_t>& table,
                         const canary_entry_t& entry) noexcept -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, slot);
        if (!candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

auto rehash_canaries(core_state_t& state) noexcept -> bool
{
    const std::size_t grown = state.debug_canaries.capacity == 0
                                  ? kInitialCanaryCapacity
                                  : state.debug_canaries.capacity * 2;
    return grow_hash(state, state.debug_canaries, grown, insert_canary_entry);
}

[[nodiscard]] auto range_key(const core_state_t& state, std::uintptr_t addr) noexcept -> std::size_t
{
    return static_cast<std::size_t>(addr / state.page_size);
}

[[nodiscard]] auto find_range_slot(const core_state_t& state,
                                   std::size_t page_key) noexcept -> std::size_t
{
    const std::size_t mask = state.ranges.capacity - 1;
    std::size_t slot = hash_word(static_cast<std::uintptr_t>(page_key)) & mask;
    for (std::size_t step = 0; step < state.ranges.capacity; ++step)
    {
        const auto& entry = checked_at(state.ranges, slot);
        if (!entry.active && !entry.tombstone)
        {
            return kNoIndex;
        }
        if (entry.active && entry.page_key == page_key)
        {
            return slot;
        }
        slot = (slot + 1) & mask;
    }
    return kNoIndex;
}

auto insert_range_entry(mmap_array_t<secret_range_t>& table,
                        const secret_range_t& entry) noexcept -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(static_cast<std::uintptr_t>(entry.page_key)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, slot);
        if (!candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

auto rehash_ranges(core_state_t& state) noexcept -> bool
{
    const std::size_t grown = state.ranges.capacity == 0 ? kInitialRangeCapacity
                                                         : state.ranges.capacity * kTwo;
    return grow_hash(state, state.ranges, grown, insert_range_entry);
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

auto insert_handler_entry(mmap_array_t<handler_rec_t>& table,
                          const handler_rec_t& entry) noexcept -> void
{
    const std::size_t mask = table.capacity - 1;
    std::size_t slot = hash_word(ptr_addr(entry.ptr)) & mask;
    for (std::size_t step = 0; step < table.capacity; ++step)
    {
        auto& candidate = checked_at(table, slot);
        if (!candidate.active && !candidate.tombstone)
        {
            candidate = entry;
            ++table.used;
            return;
        }
        slot = (slot + 1) & mask;
    }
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
    if (needs_growth(state.id_map.used, state.id_map.capacity))
    {
        (void)rehash_ids(state);
    }
    const std::size_t existing = find_id_slot(state.id_map, owner_id);
    std::size_t slot = existing;
    if (slot == kNoIndex)
    {
        const std::size_t mask = state.id_map.capacity - 1;
        slot = hash_word(ptr_addr(owner_id)) & mask;
        for (std::size_t step = 0; step < state.id_map.capacity; ++step)
        {
            auto& candidate = checked_at(state.id_map, slot);
            if (!candidate.active && !candidate.tombstone)
            {
                ++state.id_map.used;
                break;
            }
            slot = (slot + 1) & mask;
        }
        if (slot >= state.id_map.capacity)
        {
            return;
        }
    }
    auto& entry = checked_at(state.id_map, slot);
    entry = id_entry_t{.id = owner_id, .owner_index = handle.owner_index, .active = true};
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
    if (needs_growth(state.debug_allocs.used, state.debug_allocs.capacity))
    {
        (void)rehash_allocs(state);
    }
    const std::size_t slot = find_alloc_slot(state.debug_allocs, ptr);
    if (slot == kNoIndex)
    {
        const std::size_t mask = state.debug_allocs.capacity - 1;
        std::size_t cursor = hash_word(ptr_addr(ptr)) & mask;
        for (std::size_t step = 0; step < state.debug_allocs.capacity; ++step)
        {
            auto& candidate = checked_at(state.debug_allocs, cursor);
            if (!candidate.active && !candidate.tombstone)
            {
                checked_at(state.debug_allocs, cursor) =
                    alloc_entry_t{.id = owner_id,
                                  .ptr = ptr,
                                  .bytes = bytes,
                                  .alignment = alignment,
                                  .epoch = epoch,
                                  .canary = canary,
                                  .secret = secret,
                                  .active = true};
                ++state.debug_allocs.used;
                return;
            }
            cursor = (cursor + 1) & mask;
        }
        return;
    }
    checked_at(state.debug_allocs, slot) = alloc_entry_t{.id = owner_id,
                                                         .ptr = ptr,
                                                         .bytes = bytes,
                                                         .alignment = alignment,
                                                         .epoch = epoch,
                                                         .canary = canary,
                                                         .secret = secret,
                                                         .active = true};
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
    if (needs_growth(state.debug_canaries.used, state.debug_canaries.capacity))
    {
        (void)rehash_canaries(state);
    }
    const std::size_t slot = find_canary_slot(state.debug_canaries, ptr);
    if (slot == kNoIndex)
    {
        const std::size_t mask = state.debug_canaries.capacity - 1;
        std::size_t cursor = hash_word(ptr_addr(ptr)) & mask;
        for (std::size_t step = 0; step < state.debug_canaries.capacity; ++step)
        {
            auto& candidate = checked_at(state.debug_canaries, cursor);
            if (!candidate.active && !candidate.tombstone)
            {
                checked_at(state.debug_canaries, cursor) =
                    canary_entry_t{.ptr = ptr, .bytes = bytes, .canary = canary, .active = true};
                ++state.debug_canaries.used;
                return;
            }
            cursor = (cursor + 1) & mask;
        }
        return;
    }
    checked_at(state.debug_canaries, slot) =
        canary_entry_t{.ptr = ptr, .bytes = bytes, .canary = canary, .active = true};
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
    const std::size_t first_key = range_key(state, ptr_addr(begin));
    const std::size_t last_key = range_key(state, ptr_addr(end) - 1);
    const std::size_t page_count = last_key - first_key + 1;
    while (needs_growth(state.ranges.used + page_count, state.ranges.capacity))
    {
        if (!rehash_ranges(state))
        {
            return;
        }
    }
    for (std::size_t page_key = first_key; page_key <= last_key; ++page_key)
    {
        const std::size_t existing = find_range_slot(state, page_key);
        if (existing < state.ranges.capacity)
        {
            auto& entry = checked_at(state.ranges, existing);
            entry.begin = ptr_addr(begin);
            entry.end = ptr_addr(end);
            entry.page_key = page_key;
            entry.active = true;
            entry.tombstone = false;
            continue;
        }
        const std::size_t mask = state.ranges.capacity - 1;
        std::size_t cursor = hash_word(static_cast<std::uintptr_t>(page_key)) & mask;
        for (std::size_t step = 0; step < state.ranges.capacity; ++step)
        {
            auto& candidate = checked_at(state.ranges, cursor);
            if (!candidate.active && !candidate.tombstone)
            {
                candidate = secret_range_t{.begin = ptr_addr(begin),
                                           .end = ptr_addr(end),
                                           .page_key = page_key,
                                           .active = true};
                ++state.ranges.used;
                break;
            }
            cursor = (cursor + 1) & mask;
        }
    }
}

auto unregister_secret_range(core_handle_t& handle, const void* begin,
                             const void* end) noexcept -> void
{
    if (begin == nullptr || end == nullptr || ptr_addr(begin) >= ptr_addr(end))
    {
        return;
    }
    side_guard_t guard(handle);
    core_state_t& state = *handle.root;
    const std::size_t first_key = range_key(state, ptr_addr(begin));
    const std::size_t last_key = range_key(state, ptr_addr(end) - 1);
    for (std::size_t page_key = first_key; page_key <= last_key; ++page_key)
    {
        const std::size_t slot = find_range_slot(state, page_key);
        if (slot < state.ranges.capacity && checked_at(state.ranges, slot).end == ptr_addr(end))
        {
            checked_at(state.ranges, slot) = secret_range_t{};
            checked_at(state.ranges, slot).tombstone = true;
        }
    }
}

auto is_secret_range(const core_handle_t& handle, const void* ptr) noexcept -> bool
{
    if (ptr == nullptr || handle.root == nullptr)
    {
        return false;
    }
    side_guard_t guard(handle);
    const core_state_t& state = *handle.root;
    const std::size_t key = range_key(state, ptr_addr(ptr));
    const std::size_t slot = find_range_slot(state, key);
    if (slot >= state.ranges.capacity)
    {
        return false;
    }
    const auto& entry = checked_at(state.ranges, slot);
    return ptr_addr(ptr) >= entry.begin && ptr_addr(ptr) < entry.end;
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
    if (needs_growth(state.side_handlers.used, state.side_handlers.capacity))
    {
        (void)rehash_handlers(state);
    }
    const std::size_t existing = find_handler_slot(state.side_handlers, ptr);
    const std::size_t slot = existing;
    if (slot < state.side_handlers.capacity)
    {
        auto& entry = checked_at(state.side_handlers, slot);
        entry = handler_rec_t{.ptr = ptr, .bytes = bytes, .active = true, .release = release};
        return;
    }
    const std::size_t mask = state.side_handlers.capacity - 1;
    std::size_t cursor = hash_word(ptr_addr(ptr)) & mask;
    for (std::size_t step = 0; step < state.side_handlers.capacity; ++step)
    {
        auto& candidate = checked_at(state.side_handlers, cursor);
        if (!candidate.active && !candidate.tombstone)
        {
            candidate = handler_rec_t{.ptr = ptr, .bytes = bytes, .active = true, .release = release};
            ++state.side_handlers.used;
            return;
        }
        cursor = (cursor + 1) & mask;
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
        }
    }
    if (release != nullptr)
    {
        release(seg);
    }
}

} // namespace micro::memory::detail::side_table
