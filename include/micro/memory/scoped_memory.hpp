// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_SCOPED_MEMORY_HPP
#define MICRO_MEMORY_SCOPED_MEMORY_HPP

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <micro/memory/detail/pmr_base.hpp>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>

namespace micro::memory
{

template <class Policy> class thread_memory_t;

template <class Policy = single_thread_t> class scoped_memory_t : public detail::pmr_resource_base
{
    static_assert(memory_policy<Policy>);

  public:
    explicit scoped_memory_t(thread_memory_t<Policy>& parent) noexcept;
    explicit scoped_memory_t(scoped_memory_t<Policy>& parent) noexcept;
    ~scoped_memory_t() override = default;
    auto cleanup_resources() noexcept -> void;
    scoped_memory_t(const scoped_memory_t&) = delete;
    auto operator=(const scoped_memory_t&) -> scoped_memory_t& = delete;
    scoped_memory_t(scoped_memory_t&& other) noexcept;
    auto operator=(scoped_memory_t&&) -> scoped_memory_t& = delete;

    [[nodiscard]] auto stats() const noexcept -> memory_stats_t;
#ifdef MICRO_MEMORY_DEBUG
    [[nodiscard]] auto debug_counters() const noexcept -> detail::core_debug_counters_t;
#endif
    auto reset() noexcept -> std::expected<void, memory_error_t>;

    using std::pmr::memory_resource::allocate;
    using std::pmr::memory_resource::deallocate;
    auto allocate(std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<std::byte*, memory_error_t>;
    auto allocate(std::size_t bytes, std::size_t alignment, secret_t secret) noexcept
        -> std::expected<std::byte*, memory_error_t>;
    auto deallocate(std::byte* ptr, std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<void, memory_error_t>;

  private:
    template <class> friend class thread_memory_t;

    scoped_memory_t(thread_memory_t<Policy>& parent, budget_t budget) noexcept;
    scoped_memory_t(scoped_memory_t<Policy>& parent, budget_t budget) noexcept;

    alignas(std::max_align_t) detail::scoped_memory_storage<Policy> storage_;
    detail::scoped_lifecycle_guard_t<scoped_memory_t> lifecycle_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_SCOPED_MEMORY_HPP
