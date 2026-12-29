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

namespace
{

template <class Storage> auto init_core_handle(Storage& storage) noexcept -> detail::core_handle_t&
{
    return *std::construct_at(detail::aligned_slot<detail::core_handle_t>(storage));
}

template <class Storage> auto core_handle_of(Storage& storage) noexcept -> detail::core_handle_t&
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
    auto& handle = core_handle_of(storage_);
    if (handle.initialized)
    {
#ifdef MICRO_MEMORY_DEBUG
        if (!detail::core_check_parent_epoch(handle))
        {
            std::abort();
        }
#endif
        if (!reset())
        {
            std::abort();
        }
        detail::core_unregister(handle);
    }
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t&& other) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<scoped_memory_t>()),
      lifecycle_{detail::make_cleanup<scoped_memory_t>(this), this}
{
    auto& src = core_handle_of(other.storage_);
    auto& dst = init_core_handle(storage_);
    dst = src;
    src = detail::core_handle_t{};
    detail::core_rebind(dst, &dst);
}

template <class Policy> auto scoped_memory_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(core_handle_of(storage_));
}

#ifdef MICRO_MEMORY_DEBUG
template <class Policy>
auto scoped_memory_t<Policy>::debug_counters() const noexcept -> detail::core_debug_counters_t
{
    return detail::core_debug_counters(core_handle_of(storage_));
}
#endif

template <class Policy>
auto scoped_memory_t<Policy>::reset() noexcept -> std::expected<void, memory_error_t>
{
    auto& handle = core_handle_of(storage_);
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
      lifecycle_{detail::make_cleanup<scoped_memory_t>(this), this}
{
    auto& parent_handle = core_handle_of(parent.storage_);
    auto& handle = init_core_handle(storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   budget.bytes, detail::core_owner_kind_t::scope, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t<Policy>& parent, budget_t budget) noexcept
    : detail::pmr_resource_base(detail::make_pmr_dispatch<scoped_memory_t>()),
      lifecycle_{detail::make_cleanup<scoped_memory_t>(this), this}
{
    auto& parent_handle = core_handle_of(parent.storage_);
    auto& handle = init_core_handle(storage_);
    if (!detail::core_init<Policy>(handle, parent_handle.root->config, &handle, std::string_view{},
                                   budget.bytes, detail::core_owner_kind_t::scope, &parent_handle))
    {
        std::abort();
    }
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                       secret_t secret) noexcept
    -> std::expected<void*, memory_error_t>
{
    (void)secret;
    return detail::core_allocate(core_handle_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto scoped_memory_t<Policy>::deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_handle_of(storage_), ptr, bytes, alignment);
}

template class scoped_memory_t<single_thread_t>;
template class scoped_memory_t<lock_free_t>;
template class scoped_memory_t<thread_safe_t>;

} // namespace micro::memory
