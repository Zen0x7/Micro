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

namespace
{

template <class Storage> auto core_handle_ptr(Storage& storage) noexcept -> detail::core_handle_t*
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

template <class Storage> auto init_core_handle(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::construct_at(core_handle_ptr(storage));
}

template <class Storage> auto core_handle_of(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::launder(core_handle_ptr(storage));
}

template <class Storage>
auto core_handle_of(const Storage& storage) noexcept -> const detail::core_handle_t&
{
    return *std::launder(core_handle_ptr(storage));
}

} // namespace

template <class Policy>
region_t<Policy>::region_t(process_memory_t<Policy>& parent, std::string_view name,
                           budget_t budget) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<region_t>()),
      lifecycle_{detail::make_cleanup<region_t>(this), this}
{
    auto& handle = init_core_handle(storage_);
    auto& parent_handle = core_handle_of(parent.storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, name, budget.bytes,
                                   detail::core_owner_kind_t::region, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy> auto region_t<Policy>::cleanup_resources() noexcept -> void
{
    detail::core_unregister(core_handle_of(storage_));
}

template <class Policy> auto region_t<Policy>::name() const noexcept -> const char*
{
    return core_handle_of(storage_).name.data();
}

template <class Policy> auto region_t<Policy>::budget() const noexcept -> budget_t
{
    return budget_t{core_handle_of(storage_).budget};
}

template <class Policy>
template <class ThreadPolicy>
auto region_t<Policy>::thread() noexcept -> thread_memory_t<ThreadPolicy>
{
    return thread_memory_t<ThreadPolicy>(*this);
}

template <class Policy> auto region_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(core_handle_of(storage_));
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto region_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(core_handle_of(storage_));
}
#endif

template <class Policy>
auto region_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto region_t<Policy>::allocate(std::size_t bytes, std::size_t alignment, secret_t secret) noexcept
    -> std::expected<void*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto region_t<Policy>::deallocate(void* ptr, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_handle_of(storage_), ptr, bytes, alignment);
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
