// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <atomic>
#include <cstdlib>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <new>

namespace micro::memory
{

namespace
{

inline constexpr std::size_t kMaxRegions = 64;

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

template <class Policy> struct region_table_t
{
    struct slot_t
    {
        alignas(region_t<Policy>) std::byte storage[sizeof(region_t<Policy>)]{};
        const detail::core_state_t* owner = nullptr;
        region_t<Policy>* ptr = nullptr;
    };

    slot_t slots[kMaxRegions]{};
    spin_lock_t lock{};
};

template <class Policy> region_table_t<Policy> g_region_tables{};

template <class Policy>
auto core_state_of(detail::process_memory_storage<Policy>& storage) noexcept
    -> detail::core_state_t&
{
    return *std::launder(reinterpret_cast<detail::core_state_t*>(storage.state));
}

template <class Policy> auto destroy_regions(const detail::core_state_t& root) noexcept -> void
{
    auto& table = g_region_tables<Policy>;
    guard_t guard(table.lock);
    for (auto& slot : table.slots)
    {
        if (slot.ptr != nullptr && slot.owner == &root)
        {
            slot.ptr->~region_t<Policy>();
            slot.ptr = nullptr;
            slot.owner = nullptr;
        }
    }
}

} // namespace

template <class Policy> process_memory_t<Policy>::process_memory_t(memory_config_t cfg) noexcept
{
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t{};
    auto& state = core_state_of(storage_);
    if (!detail::core_init(state, cfg, &state, std::string_view{}, 0,
                           detail::core_owner_kind_t::root, nullptr))
    {
        std::abort();
    }
}

template <class Policy> process_memory_t<Policy>::~process_memory_t()
{
    destroy_regions<Policy>(core_state_of(storage_));
    shutdown();
}

template <class Policy>
auto process_memory_t<Policy>::region(std::string_view name, budget_t budget) -> region_t<Policy>&
{
    auto& root = core_state_of(storage_);
    auto& table = g_region_tables<Policy>;
    region_t<Policy>* created = nullptr;
    {
        guard_t guard(table.lock);
        for (auto& slot : table.slots)
        {
            if (slot.ptr != nullptr)
            {
                continue;
            }
            auto* r =
                ::new (static_cast<void*>(slot.storage)) region_t<Policy>(*this, name, budget);
            auto& rstate =
                *std::launder(reinterpret_cast<detail::core_state_t*>(r->storage_.state));
            if (!detail::core_init(rstate, root.config, &rstate, name, budget.bytes,
                                   detail::core_owner_kind_t::region, &root))
            {
                r->~region_t<Policy>();
                std::abort();
            }
            slot.owner = &root;
            slot.ptr = r;
            created = r;
            break;
        }
    }
    if (created == nullptr)
    {
        std::abort();
    }
    return *created;
}

template <class Policy> auto process_memory_t<Policy>::close() noexcept -> void
{
    detail::core_close(core_state_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::shutdown() noexcept -> void
{
    detail::core_shutdown(core_state_of(storage_));
}

template <class Policy> auto process_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(
        *std::launder(reinterpret_cast<const detail::core_state_t*>(storage_.state)));
}

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto process_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                        secret_t) noexcept -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto process_memory_t<Policy>::deallocate(void* p, std::size_t bytes,
                                          std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_state_of(storage_), p, bytes, alignment);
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
auto process_memory_t<Policy>::do_deallocate(void* p, std::size_t bytes,
                                             std::size_t alignment) -> void
{
    (void)deallocate(p, bytes, alignment);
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
