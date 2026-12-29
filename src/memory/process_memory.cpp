// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <atomic>
#include <cstdlib>
#include <memory>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <new>
#include <span>
#include <string_view>
#include <sys/mman.h>

namespace micro::memory
{

namespace
{

inline constexpr std::size_t kRegionBlockSlots = 16;

template <class Storage>
auto core_handle_ptr(Storage& storage) noexcept -> detail::core_handle_t*
{
    static_assert(sizeof(detail::core_handle_t) + alignof(detail::core_handle_t) - 1 <=
                  detail::storage_bytes);
    const auto raw = static_cast<std::size_t>(detail::ptr_addr(storage.state.data()));
    const auto aligned = detail::align_up(raw, alignof(detail::core_handle_t));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return reinterpret_cast<detail::core_handle_t*>(detail::addr_ptr(aligned));
}

template <class Storage>
auto core_handle_ptr(const Storage& storage) noexcept -> const detail::core_handle_t*
{
    static_assert(sizeof(detail::core_handle_t) + alignof(detail::core_handle_t) - 1 <=
                  detail::storage_bytes);
    const auto raw = static_cast<std::size_t>(detail::ptr_addr(storage.state.data()));
    const auto aligned = detail::align_up(raw, alignof(detail::core_handle_t));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return reinterpret_cast<const detail::core_handle_t*>(detail::addr_ptr(aligned));
}

template <class Storage>
auto init_core_handle(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::construct_at(core_handle_ptr(storage));
}

template <class Storage>
auto core_handle_of(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::launder(core_handle_ptr(storage));
}

template <class Storage>
auto core_handle_of(const Storage& storage) noexcept -> const detail::core_handle_t&
{
    return *std::launder(core_handle_ptr(storage));
}

inline constexpr std::size_t kRegionSpinBudget = 64;

template <class Policy> class region_guard_t;

template <> class region_guard_t<single_thread_t>
{
  public:
    explicit region_guard_t(detail::sync_members<single_thread_t>& sync) noexcept
    {
        (void)sync;
    }

    region_guard_t(const region_guard_t&) = delete;
    auto operator=(const region_guard_t&) -> region_guard_t& = delete;
    region_guard_t(region_guard_t&&) = delete;
    auto operator=(region_guard_t&&) -> region_guard_t& = delete;
    ~region_guard_t() = default;
};

template <> class region_guard_t<lock_free_t>
{
  public:
    explicit region_guard_t(detail::sync_members<lock_free_t>& sync) noexcept : flag_(&sync.spin)
    {
        for (std::size_t attempt = 0; attempt < kRegionSpinBudget; ++attempt)
        {
            if (!flag_->test_and_set(std::memory_order_acquire))
            {
                held_ = true;
                return;
            }
        }
        std::abort();
    }

    region_guard_t(const region_guard_t&) = delete;
    auto operator=(const region_guard_t&) -> region_guard_t& = delete;
    region_guard_t(region_guard_t&&) = delete;
    auto operator=(region_guard_t&&) -> region_guard_t& = delete;

    ~region_guard_t()
    {
        if (held_)
        {
            flag_->clear(std::memory_order_release);
        }
    }

  private:
    std::atomic_flag* flag_;
    bool held_ = false;
};

template <> class region_guard_t<thread_safe_t>
{
  public:
    explicit region_guard_t(detail::sync_members<thread_safe_t>& sync) noexcept : mutex_(&sync.mutex)
    {
        mutex_->lock();
    }

    region_guard_t(const region_guard_t&) = delete;
    auto operator=(const region_guard_t&) -> region_guard_t& = delete;
    region_guard_t(region_guard_t&&) = delete;
    auto operator=(region_guard_t&&) -> region_guard_t& = delete;

    ~region_guard_t()
    {
        mutex_->unlock();
    }

  private:
    std::recursive_mutex* mutex_;
};

} // namespace

template <class Policy> process_memory_t<Policy>::process_memory_t(memory_config_t cfg) noexcept
{
    auto& handle = init_core_handle(storage_);
    if (!detail::core_init<Policy>(handle, cfg, &handle, std::string_view{}, 0,
                                   detail::core_owner_kind_t::root, nullptr))
    {
        std::abort();
    }
}

template <class Policy> process_memory_t<Policy>::~process_memory_t()
{
    destroy_regions();
    shutdown();
}

template <class Policy>
auto process_memory_t<Policy>::make_region_block() noexcept -> region_block_t*
{
    constexpr std::size_t kSlotAlign = alignof(std::max_align_t);
    static_assert(alignof(region_t<Policy>) <= kSlotAlign);
    constexpr std::size_t kSlotsOffset = detail::align_up(sizeof(region_block_t), kSlotAlign);
    constexpr std::size_t kStride = detail::align_up(sizeof(region_t<Policy>), kSlotAlign);
    constexpr std::size_t kMapBytes = kSlotsOffset + (kRegionBlockSlots * kStride);

    void* base = ::mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                        0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
    auto* bytes = static_cast<std::byte*>(base);
    auto* block = std::construct_at(static_cast<region_block_t*>(base));
    block->slots = std::span<std::byte>(bytes, kMapBytes).subspan(kSlotsOffset).data();
    block->capacity = kRegionBlockSlots;
    block->map_bytes = kMapBytes;
    return block;
}

template <class Policy>
auto process_memory_t<Policy>::region_at(region_block_t& block, std::size_t index) noexcept
    -> region_t<Policy>&
{
    constexpr std::size_t kSlotAlign = alignof(std::max_align_t);
    const std::size_t stride = detail::align_up(sizeof(region_t<Policy>), kSlotAlign);
    std::byte* slot = std::span<std::byte>(block.slots, (block.capacity * stride))
                          .subspan(index * stride, sizeof(region_t<Policy>))
                          .data();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return *std::launder(reinterpret_cast<region_t<Policy>*>(slot));
}

template <class Policy> auto process_memory_t<Policy>::destroy_regions() noexcept -> void
{
    region_block_t* block = region_blocks_;
    while (block != nullptr)
    {
        region_block_t* next = block->next;
        for (std::size_t index = block->used; index > 0; --index)
        {
            std::destroy_at(std::addressof(region_at(*block, index - 1)));
        }
        const std::size_t map_bytes = block->map_bytes;
        (void)::munmap(static_cast<void*>(block), map_bytes);
        block = next;
    }
    region_blocks_ = nullptr;
}

template <class Policy>
auto process_memory_t<Policy>::region(std::string_view name, budget_t budget) -> region_t<Policy>&
{
    region_guard_t<Policy> guard(storage_);
    region_block_t* block = region_blocks_;
    while (block != nullptr && block->used == block->capacity)
    {
        block = block->next;
    }
    if (block == nullptr)
    {
        block = make_region_block();
        if (block == nullptr)
        {
            std::abort();
        }
        block->next = region_blocks_;
        region_blocks_ = block;
    }
    constexpr std::size_t kSlotAlign = alignof(std::max_align_t);
    const std::size_t stride = detail::align_up(sizeof(region_t<Policy>), kSlotAlign);
    std::byte* slot = std::span<std::byte>(block->slots, (block->capacity * stride))
                          .subspan(block->used * stride, sizeof(region_t<Policy>))
                          .data();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    auto* created = ::new (slot) region_t<Policy>(*this, name, budget);
    block->used += 1;
    return *created;
}

template <class Policy> auto process_memory_t<Policy>::close() noexcept -> void
{
    detail::core_close(core_handle_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::shutdown() noexcept -> void
{
    detail::core_shutdown(core_handle_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(core_handle_of(storage_));
}

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                        secret_t secret) noexcept
    -> std::expected<void*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto process_memory_t<Policy>::deallocate(void* ptr, std::size_t bytes,
                                          std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_handle_of(storage_), ptr, bytes, alignment);
}

template <class Policy>
auto process_memory_t<Policy>::do_allocate(std::size_t bytes, std::size_t alignment) -> void*
{
    const auto result = allocate(bytes, alignment);
    if (!result)
    {
        std::abort();
    }
    return *result;
}

template <class Policy>
auto process_memory_t<Policy>::do_deallocate(void* ptr, std::size_t bytes,
                                             std::size_t alignment) -> void
{
    const auto result = deallocate(ptr, bytes, alignment);
    if (!result)
    {
        std::abort();
    }
}

template <class Policy>
auto process_memory_t<Policy>::do_is_equal(const std::pmr::memory_resource& other) const noexcept
    -> bool
{
    return this == &other;
}

template class process_memory_t<single_thread_t>;
template class process_memory_t<lock_free_t>;
template class process_memory_t<thread_safe_t>;

} // namespace micro::memory
