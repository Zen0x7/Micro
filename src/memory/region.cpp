// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <cstdlib>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>

namespace micro::memory
{

namespace
{

template <class Policy>
auto core_state_of(detail::region_storage<Policy>& storage) noexcept -> detail::core_state_t&
{
    return *std::launder(reinterpret_cast<detail::core_state_t*>(storage.state));
}

} // namespace

template <class Policy>
region_t<Policy>::region_t(process_memory_t<Policy>& parent, std::string_view name,
                           budget_t budget) noexcept
{
    (void)parent;
    (void)name;
    (void)budget;
    // process_memory_t::region() is a friend and calls core_init() with the root state;
    // region_t has no access to process_memory_t::storage_.
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t{};
}

template <class Policy> region_t<Policy>::~region_t()
{
    detail::core_unregister(core_state_of(storage_));
}

template <class Policy> auto region_t<Policy>::name() const noexcept -> const char*
{
    return std::launder(reinterpret_cast<const detail::core_state_t*>(storage_.state))->name;
}

template <class Policy> auto region_t<Policy>::budget() const noexcept -> budget_t
{
    return budget_t{
        std::launder(reinterpret_cast<const detail::core_state_t*>(storage_.state))->budget};
}

template <class Policy>
template <class ThreadPolicy>
auto region_t<Policy>::thread() noexcept -> thread_memory_t<ThreadPolicy>
{
    return thread_memory_t<ThreadPolicy>(*this);
}

template <class Policy> auto region_t<Policy>::stats() const noexcept -> memory_stats_t
{
    return detail::core_stats(
        *std::launder(reinterpret_cast<const detail::core_state_t*>(storage_.state)));
}

template <class Policy>
auto region_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto region_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                secret_t) noexcept -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto region_t<Policy>::deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_state_of(storage_), p, bytes, alignment);
}

template <class Policy>
auto region_t<Policy>::do_allocate(std::size_t bytes, std::size_t alignment) -> void*
{
    const auto result = allocate(bytes, alignment);
    if (!result)
    {
        std::abort();
    }
    return *result;
}

template <class Policy>
auto region_t<Policy>::do_deallocate(void* p, std::size_t bytes, std::size_t alignment) -> void
{
    (void)deallocate(p, bytes, alignment);
}

template <class Policy>
auto region_t<Policy>::do_is_equal(const std::pmr::memory_resource& other) const noexcept -> bool
{
    return this == &other;
}

template class region_t<single_thread_t>;
template class region_t<lock_free_t>;
template class region_t<thread_safe_t>;

template auto
region_t<single_thread_t>::thread<single_thread_t>() noexcept -> thread_memory_t<single_thread_t>;
template auto
region_t<single_thread_t>::thread<lock_free_t>() noexcept -> thread_memory_t<lock_free_t>;
template auto
region_t<single_thread_t>::thread<thread_safe_t>() noexcept -> thread_memory_t<thread_safe_t>;
template auto
region_t<lock_free_t>::thread<single_thread_t>() noexcept -> thread_memory_t<single_thread_t>;
template auto region_t<lock_free_t>::thread<lock_free_t>() noexcept -> thread_memory_t<lock_free_t>;
template auto
region_t<lock_free_t>::thread<thread_safe_t>() noexcept -> thread_memory_t<thread_safe_t>;
template auto
region_t<thread_safe_t>::thread<single_thread_t>() noexcept -> thread_memory_t<single_thread_t>;
template auto
region_t<thread_safe_t>::thread<lock_free_t>() noexcept -> thread_memory_t<lock_free_t>;
template auto
region_t<thread_safe_t>::thread<thread_safe_t>() noexcept -> thread_memory_t<thread_safe_t>;

} // namespace micro::memory
