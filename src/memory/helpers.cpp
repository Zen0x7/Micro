// SPDX-License-Identifier: AGPL-3.0-only

#include <atomic>
#include <cstdlib>
#include <micro/memory/helpers.hpp>
#include <new>
#include <span>
#include <type_traits>

namespace micro::memory::detail
{

auto try_allocate(std::pmr::memory_resource& res, std::size_t bytes, std::size_t alignment,
                  bool secret) noexcept -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return static_cast<std::byte*>(res.allocate(bytes, alignment));
}

auto try_deallocate(std::pmr::memory_resource& res, std::byte* ptr, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>
{
    if (ptr == nullptr)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    res.deallocate(ptr, bytes, alignment);
    return {};
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
allocation_guard::allocation_guard(std::pmr::memory_resource* res_ptr, std::byte* ptr_val,
                                   std::size_t bytes_val, std::size_t alignment_val) noexcept
    : res(res_ptr), ptr(ptr_val), bytes(bytes_val), alignment(alignment_val)
{
}
// NOLINTEND(bugprone-easily-swappable-parameters)

allocation_guard::~allocation_guard() noexcept
{
    if (armed && ptr != nullptr && res != nullptr)
    {
        const auto result = try_deallocate(*res, ptr, bytes, alignment);
        if (!result.has_value())
        {
            std::abort();
        }
    }
}

auto allocation_guard::release() noexcept -> void
{
    armed = false;
}

} // namespace micro::memory::detail

namespace micro::memory
{

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
resource_deleter::resource_deleter(std::pmr::memory_resource& res, std::size_t bytes,
                                   std::size_t alignment) noexcept
    : res_(&res), bytes_(bytes), alignment_(alignment)
{
}

spsc_chunk_queue_t<lock_free_t>::spsc_chunk_queue_t(std::pmr::memory_resource& parent) noexcept
{
    auto* ring = std::construct_at(detail::aligned_slot<detail::spsc_ring_t>(storage_));
    ring->parent = &parent;
}

spsc_chunk_queue_t<lock_free_t>::~spsc_chunk_queue_t()
{
    static_assert(std::is_trivially_destructible_v<detail::spsc_ring_t>);
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    for (auto& slot : ring->slots)
    {
        if (slot.data != nullptr && slot.release != nullptr)
        {
            slot.release(slot);
        }
    }
}

auto spsc_chunk_queue_t<lock_free_t>::push(const segment_t& chunk) noexcept
    -> std::expected<void, memory_error_t>
{
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    const std::size_t producer = storage_.producer_seq.load();
    if (const std::size_t consumer = storage_.consumer_seq.load();
        producer - consumer >= detail::spsc_ring_t::kCapacity)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    std::span<segment_t>(ring->slots)[producer & detail::spsc_ring_t::kMask] = chunk;
    storage_.producer_seq.store(producer + 1);
    return {};
}

auto spsc_chunk_queue_t<lock_free_t>::pop() noexcept -> std::expected<segment_t, memory_error_t>
{
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    const std::size_t consumer = storage_.consumer_seq.load();
    if (const std::size_t producer = storage_.producer_seq.load(); producer == consumer)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    auto& slot = std::span<segment_t>(ring->slots)[consumer & detail::spsc_ring_t::kMask];
    const segment_t out = slot;
    slot = segment_t{};
    storage_.consumer_seq.store(consumer + 1);
    return out;
}

auto spsc_chunk_queue_t<lock_free_t>::empty() const noexcept -> bool
{
    return storage_.producer_seq.load() == storage_.consumer_seq.load();
}

template auto allocate_unique<std::byte>(std::pmr::memory_resource&) noexcept
    -> std::expected<std::unique_ptr<std::byte, resource_deleter>, memory_error_t>;
template auto allocate_unique<std::byte>(std::pmr::memory_resource&, secret_t) noexcept
    -> std::expected<std::unique_ptr<std::byte, resource_deleter>, memory_error_t>;

} // namespace micro::memory
