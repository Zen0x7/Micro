// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_TYPES_HPP
#define MICRO_MEMORY_TYPES_HPP

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <type_traits>

namespace micro::memory
{

inline constexpr std::size_t kChunkBytesExponent = 21;
inline constexpr std::size_t kSmallThresholdExponent = 12;
inline constexpr std::size_t kMediumThresholdExponent = 16;
inline constexpr std::size_t kLargePoolMaxExponent = 21;
inline constexpr std::size_t kMaxRssExponent = 30;
inline constexpr std::size_t kDefaultSlabsPerClass = 4;
inline constexpr std::size_t kDefaultThreadCacheCap = 8;
inline constexpr std::size_t kDefaultGrowthFactor = 2;
inline constexpr std::size_t kRegionNameBytes = 32;

struct single_thread_t
{
};

struct lock_free_t
{
};

struct thread_safe_t
{
};

template <class Policy>
concept memory_policy = std::same_as<Policy, single_thread_t> ||
                        std::same_as<Policy, lock_free_t> || std::same_as<Policy, thread_safe_t>;

struct secret_t
{
};

struct budget_t
{
    std::size_t bytes; // 0 = inherit parent remaining budget
};

enum class segment_origin_t : std::uint8_t
{
    root_chunk,
    large_pool,
    dedicated_mmap,
    handler_supplied
};

enum class memory_error_t : std::uint8_t
{
    exhausted,
    out_of_scope_budget,
    out_of_region_budget,
    alignment_unsupported,
    foreign_pointer,
    scope_violation,
    cross_thread_use,
    invalid_config,
    shut_down
};

struct segment_t
{
    std::byte* data;
    std::size_t bytes;
    std::size_t alignment;
    segment_origin_t origin;
    void (*release)(segment_t&) noexcept;
};

using failure_handler_t = std::expected<segment_t, memory_error_t> (*)(
    std::size_t want, std::size_t alignment, std::size_t budget_left) noexcept;

auto default_exhaustion_handler(std::size_t want, std::size_t alignment,
                                std::size_t budget_left) noexcept
    -> std::expected<segment_t, memory_error_t>;

auto default_size_classes() noexcept -> std::span<const std::size_t>;

struct memory_config_t
{
    std::size_t chunk_bytes = std::size_t{1} << kChunkBytesExponent;
    std::size_t small_threshold = std::size_t{1} << kSmallThresholdExponent;
    std::size_t medium_threshold = std::size_t{1} << kMediumThresholdExponent;
    std::size_t large_pool_max = std::size_t{1} << kLargePoolMaxExponent;
    std::span<const std::size_t> size_classes = default_size_classes();
    std::size_t slabs_per_class = kDefaultSlabsPerClass;
    std::size_t thread_cache_cap = kDefaultThreadCacheCap;
    std::size_t max_rss_bytes = std::size_t{1} << kMaxRssExponent;
    std::size_t growth_factor = kDefaultGrowthFactor;
    failure_handler_t on_exhausted = &default_exhaustion_handler;
};

struct memory_stats_t
{
    std::size_t bytes_in_use;
    std::size_t bytes_cached;
    std::size_t bytes_mmap;
    std::size_t heap_bytes;
    std::size_t total_resident;
    std::size_t peak_resident;
    std::size_t chunks;
    std::size_t slabs;
    std::size_t allocations;
    std::size_t deallocations;
    std::array<char, kRegionNameBytes> region_name;
    std::size_t scope_depth;
};

class memory_bound_t
{
  public:
    explicit memory_bound_t(std::pmr::memory_resource& res) noexcept;
    ~memory_bound_t() = default;
    memory_bound_t(const memory_bound_t&) = delete;
    auto operator=(const memory_bound_t&) -> memory_bound_t& = delete;
    memory_bound_t(memory_bound_t&&) noexcept = default;
    auto operator=(memory_bound_t&&) -> memory_bound_t& = delete;

  protected:
    auto alloc() noexcept -> std::pmr::memory_resource&;

  private:
    std::pmr::memory_resource* res_;
};

template <class T>
concept memory_bound = std::derived_from<T, memory_bound_t> && !std::is_copy_constructible_v<T>;

template <class T>
concept memory_rebind_copyable = requires(const T& src, std::pmr::memory_resource& dst) {
    { src.rebind_copy(dst) } -> std::same_as<std::expected<T, memory_error_t>>;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_TYPES_HPP
