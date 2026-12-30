// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_REGION_HPP
#define MICRO_MEMORY_REGION_HPP

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <micro/memory/detail/pmr_base.hpp>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <string_view>

namespace micro::memory
{

template <class Policy> class process_memory_t;

template <class Policy> class thread_memory_t;

template <class Policy = thread_safe_t> class region_t : public detail::pmr_resource_base
{
    static_assert(memory_policy<Policy>);

  public:
    ~region_t() override = default;
    auto cleanup_resources() noexcept -> void;
    region_t(const region_t&) = delete;
    auto operator=(const region_t&) -> region_t& = delete;
    region_t(region_t&&) = delete;
    auto operator=(region_t&&) -> region_t& = delete;

    [[nodiscard]] auto name() const noexcept -> const char*;
    [[nodiscard]] auto budget() const noexcept -> budget_t;

    template <class ThreadPolicy = single_thread_t>
    auto thread() noexcept -> thread_memory_t<ThreadPolicy>;

    [[nodiscard]] auto stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
    [[nodiscard]] auto debug_counters() const noexcept -> detail::core_debug_counters_t;
#endif

    using std::pmr::memory_resource::allocate;
    using std::pmr::memory_resource::deallocate;
    auto try_allocate(std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<std::byte*, memory_error_t>;
    auto try_allocate(std::size_t bytes, std::size_t alignment, secret_t secret) noexcept
        -> std::expected<std::byte*, memory_error_t>;
    auto try_deallocate(std::byte* ptr, std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<void, memory_error_t>;

  private:
    template <class> friend class process_memory_t;
    template <class> friend class thread_memory_t;

    explicit region_t(process_memory_t<Policy>& parent, std::string_view name,
                      budget_t budget) noexcept;

    alignas(std::max_align_t) detail::region_storage<Policy> storage_;
    detail::scoped_lifecycle_guard_t<region_t> lifecycle_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_REGION_HPP
