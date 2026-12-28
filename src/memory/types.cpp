// SPDX-License-Identifier: AGPL-3.0-only

#include <array>
#include <cstddef>
#include <micro/memory/types.hpp>

namespace micro::memory
{

namespace
{

inline constexpr std::array<std::size_t, 9> kDefaultSizeClasses{16,  32,   64,   128, 256,
                                                                512, 1024, 2048, 4096};

} // namespace

auto default_exhaustion_handler(std::size_t, std::size_t,
                                std::size_t) noexcept -> std::expected<segment_t, memory_error_t>
{
    return std::unexpected(memory_error_t::exhausted);
}

auto default_size_classes() noexcept -> std::span<const std::size_t>
{
    return std::span<const std::size_t>(kDefaultSizeClasses.data(), kDefaultSizeClasses.size());
}

memory_bound_t::memory_bound_t(std::pmr::memory_resource& res) noexcept : res_(&res)
{
}

auto memory_bound_t::alloc() noexcept -> std::pmr::memory_resource&
{
    return *res_;
}

} // namespace micro::memory
