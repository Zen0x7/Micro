// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <cstdlib>
#include <micro/memory/helpers.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>
#include <string_view>

namespace micro::memory
{

namespace
{

template <class Storage>
auto init_core_handle(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::construct_at(detail::aligned_slot<detail::core_handle_t>(storage));
}

template <class Storage>
auto core_handle_of(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *detail::aligned_slot<detail::core_handle_t>(storage);
}

template <class Storage>
auto core_handle_of(const Storage& storage) noexcept -> const detail::core_handle_t&
{
    return *detail::aligned_slot<detail::core_handle_t>(storage);
}

} // namespace

template <class Policy>
template <class RegionPolicy>
thread_memory_t<Policy>::thread_memory_t(region_t<RegionPolicy>& region) noexcept
{
    auto& handle = init_core_handle(storage_);
    auto& parent_handle = core_handle_of(region.storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   0, detail::core_owner_kind_t::thread, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy> thread_memory_t<Policy>::~thread_memory_t()
{
    auto& handle = core_handle_of(storage_);
    if (handle.initialized)
    {
        detail::core_unregister(handle);
    }
}

template <class Policy> thread_memory_t<Policy>::thread_memory_t(thread_memory_t&& other) noexcept
{
    auto& src = core_handle_of(other.storage_);
    auto& dst = init_core_handle(storage_);
    dst = src;
    src = detail::core_handle_t{};
    detail::core_rebind(dst, &dst);
}

template <class Policy>
auto thread_memory_t<Policy>::scope(budget_t budget) noexcept -> scoped_memory_t<Policy>
{
    return scoped_memory_t<Policy>(*this, budget);
}

template <class Policy> auto thread_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(core_handle_of(storage_));
}

template <class Policy>
auto thread_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto thread_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                       secret_t secret) noexcept
    -> std::expected<void*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto thread_memory_t<Policy>::deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_handle_of(storage_), ptr, bytes, alignment);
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
auto thread_memory_t<Policy>::do_deallocate(void* ptr, std::size_t bytes,
                                            std::size_t alignment) -> void
{
    if (!deallocate(ptr, bytes, alignment))
    {
        std::abort();
    }
}

template <class Policy>
auto thread_memory_t<Policy>::do_is_equal(const std::pmr::memory_resource& other) const noexcept
    -> bool
{
    return this == &other;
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
