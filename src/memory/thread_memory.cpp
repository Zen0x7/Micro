// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <cstdlib>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>
#include <string_view>

namespace micro::memory
{

namespace
{

template <class Policy>
auto core_state_of(detail::thread_memory_storage<Policy>& storage) noexcept -> detail::core_state_t&
{
    return *std::launder(reinterpret_cast<detail::core_state_t*>(storage.state));
}

template <class Policy>
auto core_state_of(const detail::thread_memory_storage<Policy>& storage) noexcept
    -> const detail::core_state_t&
{
    return *std::launder(reinterpret_cast<const detail::core_state_t*>(storage.state));
}

template <class RegionPolicy>
auto region_core_state(region_t<RegionPolicy>& region) noexcept -> detail::core_state_t&
{
    static_assert(sizeof(region_t<RegionPolicy>) >=
                  detail::storage_bytes + alignof(detail::core_state_t));
    // region_t has region_storage<RegionPolicy> as its only data member, ending with state[].
    auto* bytes = reinterpret_cast<std::byte*>(&region) + sizeof(region_t<RegionPolicy>) -
                  detail::storage_bytes;
    return *std::launder(reinterpret_cast<detail::core_state_t*>(bytes));
}

} // namespace

template <class Policy>
template <class RegionPolicy>
thread_memory_t<Policy>::thread_memory_t(region_t<RegionPolicy>& region) noexcept
{
    auto& parent = region_core_state(region);
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t{};
    auto& state = core_state_of(storage_);
    if (!detail::core_init(state, parent.config, &state, std::string_view(parent.name), 0,
                           detail::core_owner_kind_t::thread, &parent))
    {
        std::abort();
    }
}

template <class Policy> thread_memory_t<Policy>::~thread_memory_t()
{
    auto& state = core_state_of(storage_);
    if (state.initialized)
    {
        detail::core_unregister(state);
    }
}

template <class Policy> thread_memory_t<Policy>::thread_memory_t(thread_memory_t&& other) noexcept
{
    auto& src = core_state_of(other.storage_);
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t(src);
    auto& dst = core_state_of(storage_);
    src = detail::core_state_t{};
    detail::core_rebind(dst, &dst);
}

template <class Policy>
auto thread_memory_t<Policy>::scope(budget_t budget) noexcept -> scoped_memory_t<Policy>
{
    return scoped_memory_t<Policy>(*this, budget);
}

template <class Policy> auto thread_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(core_state_of(storage_));
}

template <class Policy>
auto thread_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto thread_memory_t<Policy>::deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_state_of(storage_), p, bytes, alignment);
}

template <class Policy>
auto thread_memory_t<Policy>::do_allocate(std::size_t bytes, std::size_t alignment) -> void*
{
    const auto result = allocate(bytes, alignment);
    if (!result)
    {
        std::abort();
    }
    return *result;
}

template <class Policy>
auto thread_memory_t<Policy>::do_deallocate(void* p, std::size_t bytes,
                                            std::size_t alignment) -> void
{
    if (!deallocate(p, bytes, alignment))
    {
        std::abort();
    }
}

template <class Policy>
auto thread_memory_t<Policy>::do_is_equal(const std::pmr::memory_resource& other) const noexcept
    -> bool
{
    const auto* rhs = dynamic_cast<const thread_memory_t*>(&other);
    return rhs != nullptr &&
           detail::core_is_equal(core_state_of(storage_), core_state_of(rhs->storage_));
}

template class thread_memory_t<single_thread_t>;
template class thread_memory_t<lock_free_t>;
template class thread_memory_t<thread_safe_t>;

template thread_memory_t<single_thread_t>::thread_memory_t(region_t<single_thread_t>&) noexcept;
template thread_memory_t<single_thread_t>::thread_memory_t(region_t<lock_free_t>&) noexcept;
template thread_memory_t<single_thread_t>::thread_memory_t(region_t<thread_safe_t>&) noexcept;
template thread_memory_t<lock_free_t>::thread_memory_t(region_t<single_thread_t>&) noexcept;
template thread_memory_t<lock_free_t>::thread_memory_t(region_t<lock_free_t>&) noexcept;
template thread_memory_t<lock_free_t>::thread_memory_t(region_t<thread_safe_t>&) noexcept;
template thread_memory_t<thread_safe_t>::thread_memory_t(region_t<single_thread_t>&) noexcept;
template thread_memory_t<thread_safe_t>::thread_memory_t(region_t<lock_free_t>&) noexcept;
template thread_memory_t<thread_safe_t>::thread_memory_t(region_t<thread_safe_t>&) noexcept;

} // namespace micro::memory
