// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_CORE_HPP
#define MICRO_MEMORY_DETAIL_CORE_HPP

#include <cstddef>
#include <expected>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <string_view>
#include <type_traits>

namespace micro::memory::detail
{

enum class core_owner_kind_t : unsigned char
{
    root,
    region,
    thread,
    scope
};

struct chunk_t;
struct slab_t;

struct chunk_t
{
    void* data = nullptr;
    std::size_t bytes = 0;
    std::size_t alignment = 0;
    std::size_t used = 0;
    std::size_t slab_count = 0;
    std::size_t empty_count = 0;
    std::size_t root_index = 0;
    std::size_t class_index = 0;
    bool secret = false;
    bool cached = false;
    bool active = false;
    slab_t* slabs = nullptr;
    chunk_t* next = nullptr;
    segment_origin_t origin = segment_origin_t::root_chunk;
};

struct slab_t
{
    void* data = nullptr;
    std::size_t bytes = 0;
    std::size_t slot_bytes = 0;
    std::size_t slot_count = 0;
    std::size_t free_count = 0;
    std::size_t free_head = 0;
    std::size_t class_index = 0;
    chunk_t* chunk = nullptr;
    slab_t* next = nullptr;
    slab_t* chunk_next = nullptr;
    bool secret = false;
    bool active = false;
};

struct pool_t
{
    slab_t* active_slabs = nullptr;
    slab_t* full_slabs = nullptr;
    chunk_t* cached_chunks = nullptr;
    std::size_t class_bytes = 0;
    std::size_t base_alignment = 0;
    std::size_t chunks = 0;
    std::size_t slabs = 0;
    std::size_t free_slots = 0;
    bool secret = false;
    bool initialized = false;
};

struct core_state_t
{
    core_state_t* parent = nullptr;
    core_state_t* root = nullptr;
    const void* id = nullptr;
    std::size_t root_index = 0;
    std::size_t root_generation = 0;
    core_owner_kind_t kind = core_owner_kind_t::root;
    memory_config_t config{};
    std::size_t budget = 0;
    std::size_t epoch = 0;
    std::size_t parent_epoch = 0;
    std::size_t scope_depth = 0;
    std::size_t bytes_in_use = 0;
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
    std::size_t secret_bytes = 0;
    std::size_t secret_head = 0;
    std::byte* bump_cur = nullptr;
    std::byte* bump_end = nullptr;
    chunk_t* bump_chunk = nullptr;
    char name[32]{};
    bool closed = false;
    bool initialized = false;
};

static_assert(sizeof(core_state_t) <= storage_bytes);
static_assert(std::is_trivially_destructible_v<core_state_t>);
static_assert(std::is_trivially_copyable_v<core_state_t>);

auto core_thread_token() noexcept -> std::size_t;
auto core_init(core_state_t& state, const memory_config_t& cfg, const void* id,
               std::string_view name, std::size_t budget, core_owner_kind_t kind,
               core_state_t* parent) noexcept -> bool;
auto core_rebind(core_state_t& state, const void* new_id) noexcept -> void;
auto core_unregister(core_state_t& state) noexcept -> void;
auto core_allocate(core_state_t& state, std::size_t bytes, std::size_t alignment,
                   bool secret) noexcept -> std::expected<void*, memory_error_t>;
auto core_deallocate(core_state_t& state, void* ptr, std::size_t bytes,
                     std::size_t alignment) noexcept -> std::expected<void, memory_error_t>;
auto core_scope_reset(core_state_t& state) noexcept -> std::expected<void, memory_error_t>;
auto core_stats(const core_state_t& state) noexcept -> memory_stats_t;
auto core_close(core_state_t& state) noexcept -> void;
auto core_shutdown(core_state_t& state) noexcept -> void;
auto core_set_budget(core_state_t& state, std::size_t bytes) noexcept -> void;
auto core_check_reconciliation(const core_state_t& state) noexcept -> bool;
auto core_is_equal(const core_state_t& lhs, const core_state_t& rhs) noexcept -> bool;
auto core_check_parent_epoch(const core_state_t& state) noexcept -> bool;

auto core_mmap(std::size_t bytes, std::size_t root_index) noexcept -> chunk_t*;
auto core_munmap(chunk_t& chunk) noexcept -> void;
auto core_large_pool_alloc(core_state_t& state, std::size_t bytes,
                           std::size_t alignment) noexcept -> void*;
auto core_large_pool_free(core_state_t& state, void* ptr) noexcept -> bool;
auto core_register_secret_range(const core_state_t& state, const void* begin,
                                const void* end) noexcept -> void;
auto core_unregister_secret_range(const core_state_t& state, const void* begin,
                                  const void* end) noexcept -> void;
auto core_is_secret_address(const core_state_t& state, const void* ptr) noexcept -> bool;

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_CORE_HPP
