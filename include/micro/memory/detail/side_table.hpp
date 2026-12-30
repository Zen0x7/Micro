// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP
#define MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP

#include <cstddef>
#include <micro/memory/types.hpp>
#include <optional>

namespace micro::memory::detail
{

struct core_handle_t;

namespace side_table
{

struct allocation_info_t
{
    std::size_t epoch;
    std::size_t canary;
    bool secret;
};

struct allocation_registration_t
{
    std::size_t bytes;
    std::size_t alignment;
    bool secret;
    std::size_t epoch;
    std::size_t canary;
};

struct canary_registration_t
{
    std::byte* ptr;
    std::size_t bytes;
    std::size_t canary;
};

struct handler_segment_registration_t
{
    std::byte* ptr;
    std::size_t bytes;
    void (*release)(segment_t&) noexcept;
};

auto register_resource(core_handle_t& handle, const core_handle_t* owner_id,
                       std::size_t thread_token) noexcept -> void;
auto unregister_resource(core_handle_t& handle, const core_handle_t* owner_id) noexcept -> void;
auto next_epoch(core_handle_t& handle) noexcept -> std::size_t;

auto register_allocation(core_handle_t& handle, const core_handle_t* owner_id, std::byte* ptr,
                         const allocation_registration_t& registration) noexcept -> void;
auto unregister_allocation(core_handle_t& handle, const core_handle_t* owner_id,
                           const std::byte* ptr) noexcept -> void;
auto query_allocation(const core_handle_t& handle, const core_handle_t* owner_id,
                      const std::byte* ptr) noexcept -> std::optional<allocation_info_t>;

auto register_canary(core_handle_t& handle, const canary_registration_t& registration) noexcept
    -> void;
auto check_canary(const core_handle_t& handle, const std::byte* ptr, std::size_t canary) noexcept
    -> bool;

auto check_thread_token(const core_handle_t& handle, const core_handle_t* owner_id) noexcept
    -> bool;

auto register_secret_range(core_handle_t& handle, const std::byte* begin,
                           const std::byte* end) noexcept -> void;
auto unregister_secret_range(core_handle_t& handle, const std::byte* begin,
                             const std::byte* end) noexcept -> void;
auto is_secret_range(const core_handle_t& handle, const std::byte* ptr) noexcept -> bool;

auto register_handler_segment(core_handle_t& handle,
                              const handler_segment_registration_t& registration) noexcept -> void;
auto unregister_handler_segment(core_handle_t& handle, const std::byte* ptr) noexcept -> void;
auto release_handler_segment(core_handle_t& handle, segment_t& seg) noexcept -> void;

} // namespace side_table
} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_SIDE_TABLE_HPP
