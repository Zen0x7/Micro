// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_PROCESS_MEMORY_HPP
#define MICRO_MEMORY_PROCESS_MEMORY_HPP

#include <cstddef>
#include <expected>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <string_view>

namespace micro::memory
{

template <class Policy> class region_t;

template <class Policy = thread_safe_t> class process_memory_t : public std::pmr::memory_resource
{
    static_assert(memory_policy<Policy>);

  public:
    explicit process_memory_t(memory_config_t cfg = {}) noexcept;
    ~process_memory_t() override;
    process_memory_t(const process_memory_t&) = delete;
    auto operator=(const process_memory_t&) -> process_memory_t& = delete;
    process_memory_t(process_memory_t&&) = delete;
    auto operator=(process_memory_t&&) -> process_memory_t& = delete;

    [[nodiscard]] auto region(std::string_view name, budget_t budget) -> region_t<Policy>&;

    auto close() noexcept -> void;
    auto shutdown() noexcept -> void;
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
    template <class> friend class region_t;

    struct region_block_t
    {
        region_block_t* next = nullptr;
        std::size_t used = 0;
        std::size_t capacity = 0;
        std::size_t map_bytes = 0;
        std::byte* slots = nullptr;
    };

    [[nodiscard]] static auto make_region_block() noexcept -> region_block_t*;
    [[nodiscard]] static auto region_at(region_block_t& block, std::size_t index) noexcept
        -> region_t<Policy>&;
    auto destroy_regions() noexcept -> void;

    alignas(std::max_align_t) detail::process_memory_storage<Policy> storage_;
    region_block_t* region_blocks_ = nullptr;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_PROCESS_MEMORY_HPP
