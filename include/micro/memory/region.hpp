// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_REGION_HPP
#define MICRO_MEMORY_REGION_HPP

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <string_view>

namespace micro::memory
{

template <class Policy> class process_memory_t;

template <class Policy> class thread_memory_t;

template <class Policy = thread_safe_t> class region_t : public std::pmr::memory_resource
{
    static_assert(memory_policy<Policy>);

  public:
    ~region_t() override;
    region_t(const region_t&) = delete;
    auto operator=(const region_t&) -> region_t& = delete;
    region_t(region_t&&) = delete;
    auto operator=(region_t&&) -> region_t& = delete;

    [[nodiscard]] auto name() const noexcept -> const char*;
    [[nodiscard]] auto budget() const noexcept -> budget_t;

    template <class ThreadPolicy = single_thread_t>
    auto thread() noexcept -> thread_memory_t<ThreadPolicy>;

    [[nodiscard]] auto stats() const noexcept -> memory_stats_t;

    auto allocate(std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<void*, memory_error_t>;
    auto allocate(std::size_t bytes, std::size_t alignment, secret_t secret) noexcept
        -> std::expected<void*, memory_error_t>;
    auto deallocate(void* ptr, std::size_t bytes, std::size_t alignment) noexcept
        -> std::expected<void, memory_error_t>;

  protected:
    auto do_allocate(std::size_t bytes, std::size_t alignment) -> void* override;
    auto do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) -> void override;
    [[nodiscard]] auto do_is_equal(const std::pmr::memory_resource& other) const noexcept
        -> bool override;

  private:
    template <class> friend class process_memory_t;
    template <class> friend class thread_memory_t;

    explicit region_t(process_memory_t<Policy>& parent, std::string_view name,
                      budget_t budget) noexcept;

    alignas(std::max_align_t) detail::region_storage<Policy> storage_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_REGION_HPP
