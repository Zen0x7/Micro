// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP
#define MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP

#include <cstddef>
#include <micro/memory/types.hpp>
#include <optional>

namespace micro::memory::detail::side_table
{

struct allocation_info_t
{
    std::size_t epoch;
    std::size_t canary;
    bool secret;
};

auto register_resource(const void* id, std::size_t thread_token) noexcept -> void;
auto unregister_resource(const void* id) noexcept -> void;
auto next_epoch() noexcept -> std::size_t;

auto register_allocation(const void* id, void* ptr, std::size_t bytes, std::size_t alignment,
                         bool secret, std::size_t epoch, std::size_t canary) noexcept -> void;
auto unregister_allocation(const void* id, void* ptr) noexcept -> void;
auto query_allocation(const void* id, const void* ptr) noexcept -> std::optional<allocation_info_t>;

auto register_canary(void* ptr, std::size_t bytes, std::size_t canary) noexcept -> void;
auto check_canary(const void* ptr, std::size_t canary) noexcept -> bool;

auto check_thread_token(const void* id) noexcept -> bool;

auto register_secret_range(const void* begin, const void* end) noexcept -> void;
auto unregister_secret_range(const void* begin, const void* end) noexcept -> void;
auto is_secret_range(const void* ptr) noexcept -> bool;

auto register_handler_segment(void* ptr, std::size_t bytes,
                              void (*release)(segment_t&) noexcept) noexcept -> void;
auto unregister_handler_segment(void* ptr) noexcept -> void;
auto release_handler_segment(segment_t& seg) noexcept -> void;

} // namespace micro::memory::detail::side_table

#endif // MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP
