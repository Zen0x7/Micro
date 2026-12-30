// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <atomic>
#include <bit>
#include <cstdlib>
#include <memory>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <sys/mman.h>

namespace micro::memory
{

namespace
{

inline constexpr std::size_t kRegionBlockSlots = 16;
inline constexpr std::size_t kRegionSpinBudget = 64;

template <class Policy> class region_guard_t;

template <> class region_guard_t<single_thread_t>
{
  public:
    explicit region_guard_t(const detail::sync_members<single_thread_t>& sync) noexcept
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
    explicit region_guard_t(detail::sync_members<thread_safe_t>& sync) noexcept
        : lock_(sync.shared_mutex)
    {
    }

    region_guard_t(const region_guard_t&) = delete;
    auto operator=(const region_guard_t&) -> region_guard_t& = delete;
    region_guard_t(region_guard_t&&) = delete;
    auto operator=(region_guard_t&&) -> region_guard_t& = delete;
    ~region_guard_t() = default;

  private:
    std::lock_guard<std::shared_mutex> lock_;
};

} // namespace

template <class Policy>
process_memory_t<Policy>::process_memory_t(memory_config_t cfg) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<process_memory_t>()), lifecycle_{this}
{
    auto& handle = detail::init_core_handle(storage_);
    if (!detail::core_init<Policy>(handle, cfg, &handle, std::string_view{}, 0,
                                   detail::core_owner_kind_t::root, nullptr))
    {
        std::abort();
    }
}

template <class Policy> auto process_memory_t<Policy>::cleanup_resources() noexcept -> void
{
    destroy_regions();
    shutdown();
}

template <class Policy>
auto process_memory_t<Policy>::make_region_block() noexcept -> region_block_t*
{
    constexpr std::size_t kSlotAlign = alignof(std::max_align_t);
    static_assert(alignof(region_t<Policy>) <= kSlotAlign);
    static_assert(alignof(region_block_t) <= kSlotAlign);
    constexpr std::size_t kStride = detail::align_up(sizeof(region_t<Policy>), kSlotAlign);
    constexpr std::size_t kHeaderOffset = kRegionBlockSlots * kStride;
    constexpr std::size_t kMapBytes =
        kHeaderOffset + detail::align_up(sizeof(region_block_t), kSlotAlign);

    auto* base =
        ::mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
    auto* bytes = static_cast<std::byte*>(base);
    auto* slot = std::span<std::byte>(bytes, kMapBytes).subspan(kHeaderOffset).data();
    auto* block = std::construct_at(std::bit_cast<region_block_t*>(slot));
    block->map_base = bytes;
    block->slots = static_cast<region_t<Policy>*>(base);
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
    auto* slot =
        std::span<std::byte>(std::bit_cast<std::byte*>(block.slots), block.capacity * stride)
            .subspan(index * stride, sizeof(region_t<Policy>))
            .data();
    return *std::launder(std::bit_cast<region_t<Policy>*>(slot));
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
        (void)::munmap(block->map_base, map_bytes);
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
    auto* slot =
        std::span<std::byte>(std::bit_cast<std::byte*>(block->slots), block->capacity * stride)
            .subspan(block->used * stride, sizeof(region_t<Policy>))
            .data();
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    auto* created = ::new (slot) region_t<Policy>(*this, name, budget);
    block->used += 1;
    return *created;
}

template <class Policy> auto process_memory_t<Policy>::close() noexcept -> void
{
    detail::core_close(detail::core_handle_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::shutdown() noexcept -> void
{
    detail::core_shutdown(detail::core_handle_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(detail::core_handle_of(storage_));
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto process_memory_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(detail::core_handle_of(storage_));
}
#endif

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                        secret_t secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto process_memory_t<Policy>::deallocate(std::byte* ptr, std::size_t bytes,
                                          std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(detail::core_handle_of(storage_), ptr, bytes, alignment);
}

template class process_memory_t<single_thread_t>;
template class process_memory_t<lock_free_t>;
template class process_memory_t<thread_safe_t>;

} // namespace micro::memory
