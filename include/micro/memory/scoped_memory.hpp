// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_SCOPED_MEMORY_HPP
#define MICRO_MEMORY_SCOPED_MEMORY_HPP

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>

namespace micro::memory
{

template <class Policy> class thread_memory_t;

template <class Policy = single_thread_t> class scoped_memory_t : public std::pmr::memory_resource
{
    static_assert(memory_policy<Policy>);

  public:
    explicit scoped_memory_t(thread_memory_t<Policy>& parent) noexcept;
    explicit scoped_memory_t(scoped_memory_t<Policy>& parent) noexcept;
    ~scoped_memory_t() override;
    scoped_memory_t(const scoped_memory_t&) = delete;
    auto operator=(const scoped_memory_t&) -> scoped_memory_t& = delete;
    scoped_memory_t(scoped_memory_t&& other) noexcept;
    auto operator=(scoped_memory_t&&) -> scoped_memory_t& = delete;

    [[nodiscard]] auto stats() const noexcept -> memory_stats_t;
    auto reset() noexcept -> std::expected<void, memory_error_t>;

    using std::pmr::memory_resource::allocate;
    auto allocate(std::size_t bytes,
                  std::size_t alignment) noexcept -> std::expected<void*, memory_error_t>;
    auto allocate(std::size_t bytes, std::size_t alignment, secret_t secret) noexcept
        -> std::expected<void*, memory_error_t>;
    auto deallocate(void* ptr, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>;

  protected:
    auto do_allocate(std::size_t bytes, std::size_t alignment) -> void* override;
    auto do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) -> void override;
    [[nodiscard]] auto do_is_equal(const std::pmr::memory_resource& other) const noexcept
        -> bool override;

  private:
    template <class> friend class thread_memory_t;

    scoped_memory_t(thread_memory_t<Policy>& parent, budget_t budget) noexcept;
    scoped_memory_t(scoped_memory_t<Policy>& parent, budget_t budget) noexcept;

    alignas(std::max_align_t) detail::scoped_memory_storage<Policy> storage_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_SCOPED_MEMORY_HPP
