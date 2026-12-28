// SPDX-License-Identifier: AGPL-3.0-only

#include "detail/core.hpp"

#include <atomic>
#include <cstdlib>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <new>
#include <string_view>

namespace micro::memory
{

namespace
{

template <class Policy>
auto core_state_of(detail::scoped_memory_storage<Policy>& storage) noexcept -> detail::core_state_t&
{
    return *std::launder(reinterpret_cast<detail::core_state_t*>(storage.state));
}

template <class Policy>
auto core_state_of(const detail::scoped_memory_storage<Policy>& storage) noexcept
    -> const detail::core_state_t&
{
    return *std::launder(reinterpret_cast<const detail::core_state_t*>(storage.state));
}

template <class Policy>
auto thread_core_state(thread_memory_t<Policy>& parent) noexcept -> detail::core_state_t&
{
    static_assert(sizeof(thread_memory_t<Policy>) >=
                  detail::storage_bytes + alignof(detail::core_state_t));
    // thread_memory_t has thread_memory_storage<Policy> as its only data member, ending with
    // state[].
    auto* bytes = reinterpret_cast<std::byte*>(&parent) + sizeof(thread_memory_t<Policy>) -
                  detail::storage_bytes;
    return *std::launder(reinterpret_cast<detail::core_state_t*>(bytes));
}

constexpr std::size_t kMaxRoots = 8;
constexpr std::size_t kMaxDepth = 64;

class spin_lock_t
{
  public:
    auto lock() noexcept -> void
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
            while (flag_.test(std::memory_order_relaxed))
            {
            }
        }
    }

    auto unlock() noexcept -> void
    {
        flag_.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
};

struct guard_t
{
    explicit guard_t(spin_lock_t& lock) noexcept : lock_(&lock)
    {
        lock_->lock();
    }

    guard_t(const guard_t&) = delete;
    auto operator=(const guard_t&) -> guard_t& = delete;

    ~guard_t()
    {
        lock_->unlock();
    }

    spin_lock_t* lock_;
};

spin_lock_t g_depth_lock;
std::size_t g_depth_counts[kMaxRoots][kMaxDepth]{};
std::size_t g_depth_generation[kMaxRoots]{};

auto update_root_depth(detail::core_state_t& state, int delta) noexcept -> void
{
    guard_t guard(g_depth_lock);
    if (state.root_index < kMaxRoots &&
        g_depth_generation[state.root_index] != state.root_generation)
    {
        g_depth_generation[state.root_index] = state.root_generation;
        for (std::size_t d = 0; d < kMaxDepth; ++d)
        {
            g_depth_counts[state.root_index][d] = 0;
        }
    }
    if (state.root_index < kMaxRoots && state.scope_depth < kMaxDepth)
    {
        auto& count = g_depth_counts[state.root_index][state.scope_depth];
        if (delta > 0)
        {
            ++count;
        }
        else if (count != 0)
        {
            --count;
        }
    }
    std::size_t max_depth = 0;
    if (state.root_index < kMaxRoots)
    {
        for (std::size_t d = 0; d < kMaxDepth; ++d)
        {
            if (g_depth_counts[state.root_index][d] != 0)
            {
                max_depth = d;
            }
        }
    }
    state.root->scope_depth = max_depth;
}

} // namespace

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(thread_memory_t<Policy>& parent) noexcept
    : scoped_memory_t(parent, budget_t{0})
{
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t<Policy>& parent) noexcept
    : scoped_memory_t(parent, budget_t{0})
{
}

template <class Policy> scoped_memory_t<Policy>::~scoped_memory_t()
{
    auto& state = core_state_of(storage_);
    if (state.initialized)
    {
        (void)reset();
        update_root_depth(state, -1);
        detail::core_unregister(state);
    }
}

template <class Policy> scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t&& other) noexcept
{
    auto& src = core_state_of(other.storage_);
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t(src);
    auto& dst = core_state_of(storage_);
    src = detail::core_state_t{};
    detail::core_rebind(dst, &dst);
}

template <class Policy>
auto scoped_memory_t<Policy>::reset() noexcept -> std::expected<void, memory_error_t>
{
    auto& state = core_state_of(storage_);
    if (!state.initialized)
    {
        return std::unexpected(memory_error_t::invalid_config);
    }
#if defined(MICRO_MEMORY_DEBUG)
    if (!detail::core_check_parent_epoch(state))
    {
        std::abort();
    }
#endif
    return detail::core_scope_reset(state);
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(thread_memory_t<Policy>& parent, budget_t budget) noexcept
{
    auto& parent_state = thread_core_state(parent);
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t{};
    auto& state = core_state_of(storage_);
    if (!detail::core_init(state, parent_state.config, &state, std::string_view(parent_state.name),
                           budget.bytes, detail::core_owner_kind_t::scope, &parent_state))
    {
        std::abort();
    }
    update_root_depth(state, +1);
}

template <class Policy>
scoped_memory_t<Policy>::scoped_memory_t(scoped_memory_t<Policy>& parent, budget_t budget) noexcept
{
    auto& parent_state = core_state_of(parent.storage_);
    ::new (static_cast<void*>(storage_.state)) detail::core_state_t{};
    auto& state = core_state_of(storage_);
    if (!detail::core_init(state, parent_state.config, &state, std::string_view(parent_state.name),
                           budget.bytes, detail::core_owner_kind_t::scope, &parent_state))
    {
        std::abort();
    }
    update_root_depth(state, +1);
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, false);
}

template <class Policy>
auto scoped_memory_t<Policy>::allocate(std::size_t bytes, std::size_t alignment,
                                       secret_t) noexcept -> std::expected<void*, memory_error_t>
{
    return detail::core_allocate(core_state_of(storage_), bytes, alignment, true);
}

template <class Policy>
auto scoped_memory_t<Policy>::deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<void, memory_error_t>
{
    return detail::core_deallocate(core_state_of(storage_), p, bytes, alignment);
}

template <class Policy>
auto scoped_memory_t<Policy>::do_allocate(std::size_t bytes, std::size_t alignment) -> void*
{
    const auto result = allocate(bytes, alignment);
    if (!result)
    {
        std::abort();
    }
    return *result;
}

template <class Policy>
auto scoped_memory_t<Policy>::do_deallocate(void* p, std::size_t bytes,
                                            std::size_t alignment) -> void
{
    if (!deallocate(p, bytes, alignment))
    {
        std::abort();
    }
}

template <class Policy>
auto scoped_memory_t<Policy>::do_is_equal(const std::pmr::memory_resource& other) const noexcept
    -> bool
{
    const auto* rhs = dynamic_cast<const scoped_memory_t*>(&other);
    return rhs != nullptr &&
           detail::core_is_equal(core_state_of(storage_), core_state_of(rhs->storage_));
}

template class scoped_memory_t<single_thread_t>;
template class scoped_memory_t<lock_free_t>;
template class scoped_memory_t<thread_safe_t>;

} // namespace micro::memory
