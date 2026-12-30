// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <cstdlib>
#include <micro/memory/helpers.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>
#include <string_view>

namespace micro::memory
{

namespace detail
{

auto cleanup_scope_handle(core_handle_t& handle) noexcept -> void
{
    if (!handle.initialized)
    {
        return;
    }
#ifdef MICRO_MEMORY_DEBUG
    if (!core_check_parent_epoch(handle))
    {
        std::abort();
    }
#endif
    if (!core_scope_reset(handle))
    {
        std::abort();
    }
    core_unregister(handle);
}

} // namespace detail

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(thread_memory_t<Policy>& parent) noexcept
    : scoped_memory_t(parent, budget_t{0})
{
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t<Policy>& parent) noexcept
    : scoped_memory_t(parent, budget_t{0})
{
}

template <class Policy> auto scoped_memory_t<Policy>::cleanup_resources() noexcept -> void
{
    detail::cleanup_scope_handle(guard_.handle());
}

template <class Policy> auto scoped_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(guard_.handle());
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto scoped_memory_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(guard_.handle());
}
#endif

template <class Policy>
auto scoped_memory_t<Policy>::reset() noexcept -> std::expected<void, memory_error_t>
{
    auto& handle = guard_.handle();
    if (!handle.initialized)
    {
        return std::unexpected(memory_error_t::invalid_config);
    }
#ifdef MICRO_MEMORY_DEBUG
    if (!detail::core_check_parent_epoch(handle))
    {
        std::abort();
    }
#endif
    return detail::core_scope_reset(handle);
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(thread_memory_t<Policy>& parent, budget_t budget) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<scoped_memory_t>()),
      guard_(&detail::cleanup_scope_handle)
{
    auto& parent_handle = parent.guard_.handle();
    auto& handle = guard_.init_handle();
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   budget.bytes, detail::core_owner_kind_t::scope, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t<Policy>& parent, budget_t budget) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<scoped_memory_t>()),
      guard_(&detail::cleanup_scope_handle)
{
    auto& parent_handle = parent.guard_.handle();
    auto& handle = guard_.init_handle();
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   budget.bytes, detail::core_owner_kind_t::scope, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return detail::core_allocate(guard_.handle(), bytes, alignment, false);
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                       secret_t secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(guard_.handle(), bytes, alignment, true);
}

template <class Policy>
auto scoped_memory_t<Policy>::deallocate(std::byte* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(guard_.handle(), ptr, bytes, alignment);
}

template scoped_memory_t<single_thread_t>::scoped_memory_t(
    thread_memory_t<single_thread_t>&) noexcept;
template scoped_memory_t<single_thread_t>::scoped_memory_t(
    scoped_memory_t<single_thread_t>&) noexcept;
template auto scoped_memory_t<single_thread_t>::cleanup_resources() noexcept -> void;
template auto scoped_memory_t<single_thread_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto scoped_memory_t<single_thread_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto scoped_memory_t<single_thread_t>::reset() noexcept
    -> std::expected<void, memory_error_t>;
template auto scoped_memory_t<single_thread_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<single_thread_t>::allocate(std::size_t, std::size_t,
                                                         secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<single_thread_t>::deallocate(std::byte*, std::size_t,
                                                           std::size_t) noexcept
    -> std::expected<void, memory_error_t>;
template scoped_memory_t<single_thread_t>::scoped_memory_t(thread_memory_t<single_thread_t>&,
                                                           budget_t) noexcept;
template scoped_memory_t<single_thread_t>::scoped_memory_t(scoped_memory_t<single_thread_t>&,
                                                           budget_t) noexcept;

template scoped_memory_t<lock_free_t>::scoped_memory_t(thread_memory_t<lock_free_t>&) noexcept;
template scoped_memory_t<lock_free_t>::scoped_memory_t(scoped_memory_t<lock_free_t>&) noexcept;
template auto scoped_memory_t<lock_free_t>::cleanup_resources() noexcept -> void;
template auto scoped_memory_t<lock_free_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto scoped_memory_t<lock_free_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto scoped_memory_t<lock_free_t>::reset() noexcept -> std::expected<void, memory_error_t>;
template auto scoped_memory_t<lock_free_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<lock_free_t>::allocate(std::size_t, std::size_t, secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<lock_free_t>::deallocate(std::byte*, std::size_t,
                                                       std::size_t) noexcept
    -> std::expected<void, memory_error_t>;
template scoped_memory_t<lock_free_t>::scoped_memory_t(thread_memory_t<lock_free_t>&,
                                                       budget_t) noexcept;
template scoped_memory_t<lock_free_t>::scoped_memory_t(scoped_memory_t<lock_free_t>&,
                                                       budget_t) noexcept;

template scoped_memory_t<thread_safe_t>::scoped_memory_t(thread_memory_t<thread_safe_t>&) noexcept;
template scoped_memory_t<thread_safe_t>::scoped_memory_t(scoped_memory_t<thread_safe_t>&) noexcept;
template auto scoped_memory_t<thread_safe_t>::cleanup_resources() noexcept -> void;
template auto scoped_memory_t<thread_safe_t>::stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
template auto scoped_memory_t<thread_safe_t>::debug_counters() const noexcept
    -> detail::core_debug_counters_t;
#endif
template auto scoped_memory_t<thread_safe_t>::reset() noexcept
    -> std::expected<void, memory_error_t>;
template auto scoped_memory_t<thread_safe_t>::allocate(std::size_t, std::size_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<thread_safe_t>::allocate(std::size_t, std::size_t, secret_t) noexcept
    -> std::expected<std::byte*, memory_error_t>;
template auto scoped_memory_t<thread_safe_t>::deallocate(std::byte*, std::size_t,
                                                         std::size_t) noexcept
    -> std::expected<void, memory_error_t>;
template scoped_memory_t<thread_safe_t>::scoped_memory_t(thread_memory_t<thread_safe_t>&,
                                                         budget_t) noexcept;
template scoped_memory_t<thread_safe_t>::scoped_memory_t(scoped_memory_t<thread_safe_t>&,
                                                         budget_t) noexcept;

} // namespace micro::memory
