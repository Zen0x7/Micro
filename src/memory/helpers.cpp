// SPDX-License-Identifier: AGPL-3.0-only

#include <atomic>
#include <cstdlib>
#include <micro/memory/helpers.hpp>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>

namespace micro::memory::detail
{

namespace
{

template <class T>
auto try_allocate_typed(T& res, std::size_t bytes, std::size_t alignment,
                        bool secret) noexcept -> std::expected<void*, memory_error_t>
{
    return secret ? res.allocate(bytes, alignment, secret_t{}) : res.allocate(bytes, alignment);
}

template <class R, template <class> class Resource, class Fn>
auto dispatch_policies(std::pmr::memory_resource& res, Fn&& fn,
                       std::expected<R, memory_error_t>& out) noexcept -> bool
{
    if (auto* p = dynamic_cast<Resource<single_thread_t>*>(&res))
    {
        out = fn(*p);
        return true;
    }
    if (auto* p = dynamic_cast<Resource<lock_free_t>*>(&res))
    {
        out = fn(*p);
        return true;
    }
    if (auto* p = dynamic_cast<Resource<thread_safe_t>*>(&res))
    {
        out = fn(*p);
        return true;
    }
    return false;
}

struct spsc_ring_t
{
    static constexpr std::size_t kCapacity = 16;
    static constexpr std::size_t kMask = kCapacity - 1;

    std::pmr::memory_resource* parent = nullptr;
    segment_t slots[kCapacity]{};
};

static_assert(sizeof(spsc_ring_t) <= storage_bytes);

} // namespace

auto try_allocate(std::pmr::memory_resource& res, std::size_t bytes, std::size_t alignment,
                  bool secret) noexcept -> std::expected<void*, memory_error_t>
{
    std::expected<void*, memory_error_t> out{};
    auto typed = [=](auto& r) { return try_allocate_typed(r, bytes, alignment, secret); };
    if (dispatch_policies<void*, process_memory_t>(res, typed, out) ||
        dispatch_policies<void*, region_t>(res, typed, out) ||
        dispatch_policies<void*, scoped_memory_t>(res, typed, out))
    {
        return out;
    }
    auto plain = [=](auto& r) { return r.allocate(bytes, alignment); };
    if (dispatch_policies<void*, thread_memory_t>(res, plain, out))
    {
        return out;
    }
    return res.allocate(bytes, alignment);
}

auto try_deallocate(std::pmr::memory_resource& res, void* p, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>
{
    if (p == nullptr)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    std::expected<void, memory_error_t> out{};
    auto typed = [=](auto& r) { return r.deallocate(p, bytes, alignment); };
    if (dispatch_policies<void, process_memory_t>(res, typed, out) ||
        dispatch_policies<void, region_t>(res, typed, out) ||
        dispatch_policies<void, thread_memory_t>(res, typed, out) ||
        dispatch_policies<void, scoped_memory_t>(res, typed, out))
    {
        return out;
    }
    res.deallocate(p, bytes, alignment);
    return {};
}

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

resource_deleter::resource_deleter(std::pmr::memory_resource& res, std::size_t bytes,
                                   std::size_t alignment) noexcept
    : res_(&res), bytes_(bytes), alignment_(alignment)
{
}

auto resource_deleter::operator()(void* p) const noexcept -> void
{
    if (p == nullptr || res_ == nullptr)
    {
        return;
    }
    const auto result = detail::try_deallocate(*res_, p, bytes_, alignment_);
    if (!result)
    {
        std::abort();
    }
}

spsc_chunk_queue_t<lock_free_t>::spsc_chunk_queue_t(std::pmr::memory_resource& parent) noexcept
{
    ::new (static_cast<void*>(storage_.state)) detail::spsc_ring_t{&parent};
}

spsc_chunk_queue_t<lock_free_t>::~spsc_chunk_queue_t()
{
    auto* ring = std::launder(reinterpret_cast<detail::spsc_ring_t*>(storage_.state));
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
    auto* ring = std::launder(reinterpret_cast<detail::spsc_ring_t*>(storage_.state));
    const std::size_t p = storage_.producer_seq.load(std::memory_order_relaxed);
    const std::size_t c = storage_.consumer_seq.load(std::memory_order_acquire);
    if (p - c >= detail::spsc_ring_t::kCapacity)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    ring->slots[p & detail::spsc_ring_t::kMask] = chunk;
    storage_.producer_seq.store(p + 1, std::memory_order_release);
    return {};
}

auto spsc_chunk_queue_t<lock_free_t>::pop() noexcept -> std::expected<segment_t, memory_error_t>
{
    auto* ring = std::launder(reinterpret_cast<detail::spsc_ring_t*>(storage_.state));
    const std::size_t c = storage_.consumer_seq.load(std::memory_order_relaxed);
    const std::size_t p = storage_.producer_seq.load(std::memory_order_acquire);
    if (p == c)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    auto& slot = ring->slots[c & detail::spsc_ring_t::kMask];
    const segment_t out = slot;
    slot = segment_t{};
    storage_.consumer_seq.store(c + 1, std::memory_order_release);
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
