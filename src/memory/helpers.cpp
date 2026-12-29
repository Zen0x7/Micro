// SPDX-License-Identifier: AGPL-3.0-only

#include <array>
#include <atomic>
#include <cstdlib>
#include <micro/memory/helpers.hpp>
#include <new>
#include <span>

namespace micro::memory::detail
{

struct spsc_ring_t
{
    static constexpr std::size_t kCapacity = 16;
    static constexpr std::size_t kMask = kCapacity - 1;

    std::pmr::memory_resource* parent = nullptr;
    std::array<segment_t, kCapacity> slots{};
};

static_assert(sizeof(spsc_ring_t) <= storage_bytes);

auto try_allocate(std::pmr::memory_resource& res, std::size_t bytes, std::size_t alignment,
                  bool secret) noexcept -> std::expected<void*, memory_error_t>
{
    (void)secret;
    return res.allocate(bytes, alignment);
}

auto try_deallocate(std::pmr::memory_resource& res, void* ptr, std::size_t bytes,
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
allocation_guard::allocation_guard(std::pmr::memory_resource* res_ptr, void* ptr_val,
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
        if (!result)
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

auto resource_deleter::operator()(void* ptr) const noexcept -> void
{
    if (ptr == nullptr || res_ == nullptr)
    {
        return;
    }
    const auto result = detail::try_deallocate(*res_, ptr, bytes_, alignment_);
    if (!result)
    {
        std::abort();
    }
}

spsc_chunk_queue_t<lock_free_t>::spsc_chunk_queue_t(std::pmr::memory_resource& parent) noexcept
{
    auto* ring = std::construct_at(detail::aligned_slot<detail::spsc_ring_t>(storage_));
    ring->parent = &parent;
}

spsc_chunk_queue_t<lock_free_t>::~spsc_chunk_queue_t()
{
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    for (auto& slot : ring->slots)
    {
        if (slot.data != nullptr && slot.release != nullptr)
        {
            slot.release(slot);
        }
    }
    ring->~spsc_ring_t();
}

auto spsc_chunk_queue_t<lock_free_t>::push(segment_t chunk) noexcept
    -> std::expected<void, memory_error_t>
{
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    const std::size_t producer = storage_.producer_seq.load(std::memory_order_relaxed);
    const std::size_t consumer = storage_.consumer_seq.load(std::memory_order_acquire);
    if (producer - consumer >= detail::spsc_ring_t::kCapacity)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    std::span<segment_t>(ring->slots)[producer & detail::spsc_ring_t::kMask] = chunk;
    storage_.producer_seq.store(producer + 1, std::memory_order_release);
    return {};
}

auto spsc_chunk_queue_t<lock_free_t>::pop() noexcept -> std::expected<segment_t, memory_error_t>
{
    auto* ring = detail::aligned_slot<detail::spsc_ring_t>(storage_);
    const std::size_t consumer = storage_.consumer_seq.load(std::memory_order_relaxed);
    const std::size_t producer = storage_.producer_seq.load(std::memory_order_acquire);
    if (producer == consumer)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    auto& slot = std::span<segment_t>(ring->slots)[consumer & detail::spsc_ring_t::kMask];
    const segment_t out = slot;
    slot = segment_t{};
    storage_.consumer_seq.store(consumer + 1, std::memory_order_release);
    return out;
}

auto spsc_chunk_queue_t<lock_free_t>::empty() const noexcept -> bool
{
    return storage_.producer_seq.load(std::memory_order_acquire) ==
           storage_.consumer_seq.load(std::memory_order_acquire);
}

template auto allocate_unique<std::byte>(std::pmr::memory_resource&) noexcept
    -> std::expected<std::unique_ptr<std::byte, resource_deleter>, memory_error_t>;
template auto allocate_unique<std::byte>(std::pmr::memory_resource&, secret_t) noexcept
    -> std::expected<std::unique_ptr<std::byte, resource_deleter>, memory_error_t>;

} // namespace micro::memory
