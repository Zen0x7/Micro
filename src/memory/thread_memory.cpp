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

template <class Policy>
template <class RegionPolicy>
thread_memory_t<Policy>::thread_memory_t(region_t<RegionPolicy>& region) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<thread_memory_t>()), lifecycle_{this}
{
    auto& handle = detail::init_core_handle(storage_);
    auto& parent_handle = detail::core_handle_of(region.storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   0, detail::core_owner_kind_t::thread, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy> auto thread_memory_t<Policy>::cleanup_resources() noexcept -> void
{
    auto& handle = detail::core_handle_of(storage_);
    if (handle.initialized)
    {
        detail::core_unregister(handle);
    }
}

template <class Policy>
thread_memory_t<Policy>::thread_memory_t(thread_memory_t&& other) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<thread_memory_t>()), lifecycle_{this}
{
    auto& src = detail::core_handle_of(other.storage_);
    auto& dst = detail::init_core_handle(storage_);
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
    return detail::core_stats(detail::core_handle_of(storage_));
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto thread_memory_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(detail::core_handle_of(storage_));
}
#endif

template <class Policy>
auto thread_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto thread_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                       secret_t secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(detail::core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto thread_memory_t<Policy>::deallocate(std::byte* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(detail::core_handle_of(storage_), ptr, bytes, alignment);
}

template thread_memory_t<single_thread_t>::thread_memory_t(thread_memory_t&&) noexcept;
template auto thread_memory_t<single_thread_t>::cleanup_resources() noexcept -> void;
template auto thread_memory_t<single_thread_t>::scope(budget_t) noexcept
    -> scoped_memory_t<single_thread_t>;
template auto thread_memory_t<single_thread_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto thread_memory_t<single_thread_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto thread_memory_t<single_thread_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<single_thread_t>::allocate(std::size_t, std::size_t,
                                                         secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<single_thread_t>::deallocate(std::byte*, std::size_t,
                                                           std::size_t) noexcept
    -> std::expected<void, memory_error_t>;

template thread_memory_t<lock_free_t>::thread_memory_t(thread_memory_t&&) noexcept;
template auto thread_memory_t<lock_free_t>::cleanup_resources() noexcept -> void;
template auto thread_memory_t<lock_free_t>::scope(budget_t) noexcept
    -> scoped_memory_t<lock_free_t>;
template auto thread_memory_t<lock_free_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto thread_memory_t<lock_free_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto thread_memory_t<lock_free_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<lock_free_t>::allocate(std::size_t, std::size_t, secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<lock_free_t>::deallocate(std::byte*, std::size_t,
                                                       std::size_t) noexcept
    -> std::expected<void, memory_error_t>;

template thread_memory_t<thread_safe_t>::thread_memory_t(thread_memory_t&&) noexcept;
template auto thread_memory_t<thread_safe_t>::cleanup_resources() noexcept -> void;
template auto thread_memory_t<thread_safe_t>::scope(budget_t) noexcept
    -> scoped_memory_t<thread_safe_t>;
template auto thread_memory_t<thread_safe_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto thread_memory_t<thread_safe_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto thread_memory_t<thread_safe_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<thread_safe_t>::allocate(std::size_t, std::size_t, secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto thread_memory_t<thread_safe_t>::deallocate(std::byte*, std::size_t,
                                                         std::size_t) noexcept
    -> std::expected<void, memory_error_t>;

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
