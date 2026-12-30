// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <cstdlib>
#include <memory>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>
#include <string_view>

namespace micro::memory
{

template <class Policy>
region_t<Policy>::region_t(process_memory_t<Policy>& parent, std::string_view name,
                           budget_t budget) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<region_t>()), lifecycle_{this}
{
    auto& handle = detail::init_core_handle(storage_);
    auto& parent_handle = detail::core_handle_of(parent.storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, name, budget.bytes,
                                   detail::core_owner_kind_t::region, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy> auto region_t<Policy>::cleanup_resources() noexcept -> void
{
    detail::core_unregister(detail::core_handle_of(storage_));
}

template <class Policy> auto region_t<Policy>::name() const noexcept -> const char*
{
    return detail::core_handle_of(storage_).name.data();
}

template <class Policy> auto region_t<Policy>::budget() const noexcept -> budget_t
{
    return budget_t{detail::core_handle_of(storage_).budget};
}

template <class Policy>
template <class ThreadPolicy>
auto region_t<Policy>::thread() noexcept -> thread_memory_t<ThreadPolicy>
{
    return thread_memory_t<ThreadPolicy>(*this);
}

template <class Policy> auto region_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(detail::core_handle_of(storage_));
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto region_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(detail::core_handle_of(storage_));
}
#endif

template <class Policy>
auto region_t<Policy>::try_allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto region_t<Policy>::try_allocate(std::size_t bytes, std::size_t alignment,
                                    secret_t secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto region_t<Policy>::try_deallocate(std::byte* ptr, std::size_t bytes,
                                      std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(detail::core_handle_of(storage_), ptr, bytes, alignment);
}

template class region_t<single_thread_t>;
template class region_t<lock_free_t>;
template class region_t<thread_safe_t>;

template auto region_t<single_thread_t>::thread<single_thread_t>() noexcept
    -> thread_memory_t<single_thread_t>;
template auto region_t<single_thread_t>::thread<lock_free_t>() noexcept
    -> thread_memory_t<lock_free_t>;
template auto region_t<single_thread_t>::thread<thread_safe_t>() noexcept
    -> thread_memory_t<thread_safe_t>;
template auto region_t<lock_free_t>::thread<single_thread_t>() noexcept
    -> thread_memory_t<single_thread_t>;
template auto region_t<lock_free_t>::thread<lock_free_t>() noexcept -> thread_memory_t<lock_free_t>;
template auto region_t<lock_free_t>::thread<thread_safe_t>() noexcept
    -> thread_memory_t<thread_safe_t>;
template auto region_t<thread_safe_t>::thread<single_thread_t>() noexcept
    -> thread_memory_t<single_thread_t>;
template auto region_t<thread_safe_t>::thread<lock_free_t>() noexcept
    -> thread_memory_t<lock_free_t>;
template auto region_t<thread_safe_t>::thread<thread_safe_t>() noexcept
    -> thread_memory_t<thread_safe_t>;

} // namespace micro::memory
