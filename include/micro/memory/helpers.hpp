// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_HELPERS_HPP
#define MICRO_MEMORY_HELPERS_HPP

#include <concepts>
#include <cstddef>
#include <expected>
#include <memory>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <utility>

namespace micro::memory
{

namespace detail
{

template <class T>
concept pmr_container = !memory_rebind_copyable<T> && requires {
    typename T::allocator_type;
    typename T::value_type;
    requires std::same_as<typename T::allocator_type,
                          std::pmr::polymorphic_allocator<typename T::value_type>>;
    requires std::constructible_from<T, const T&, const typename T::allocator_type&>;
};

struct allocation_guard
{
    std::pmr::memory_resource* res;
    void* ptr;
    std::size_t bytes, alignment;
    bool armed = true;

    ~allocation_guard() noexcept;
    auto release() noexcept -> void;
};

auto try_allocate(std::pmr::memory_resource& res, std::size_t bytes, std::size_t alignment,
                  bool secret) noexcept -> std::expected<void*, memory_error_t>;

auto try_deallocate(std::pmr::memory_resource& res, void* p, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>;

} // namespace detail

class resource_deleter
{
  public:
    resource_deleter(std::pmr::memory_resource& res, std::size_t bytes,
                     std::size_t alignment) noexcept;
    auto operator()(void* p) const noexcept -> void;

  private:
    std::pmr::memory_resource* res_;
    std::size_t bytes_, alignment_;
};

template <memory_rebind_copyable T>
auto copy_into(std::pmr::memory_resource& dst,
               const T& src) noexcept -> std::expected<T, memory_error_t>
{
    return src.rebind_copy(dst);
}

template <detail::pmr_container T>
auto copy_into(std::pmr::memory_resource& dst, const T& src) -> std::expected<T, memory_error_t>
{
    return T(src, typename T::allocator_type(&dst));
}

template <class T, class... Args>
auto allocate_unique(std::pmr::memory_resource& res,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    auto r = detail::try_allocate(res, sizeof(T), alignof(T), false);
    if (!r)
    {
        return std::unexpected(r.error());
    }
    detail::allocation_guard guard{&res, *r, sizeof(T), alignof(T)};
    T* obj = std::construct_at(static_cast<T*>(*r), std::forward<Args>(args)...);
    guard.release();
    return std::unique_ptr<T, resource_deleter>(obj, resource_deleter(res, sizeof(T), alignof(T)));
}

template <class T, class... Args>
auto allocate_unique(std::pmr::memory_resource& res, secret_t,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    auto r = detail::try_allocate(res, sizeof(T), alignof(T), true);
    if (!r)
    {
        return std::unexpected(r.error());
    }
    detail::allocation_guard guard{&res, *r, sizeof(T), alignof(T)};
    T* obj = std::construct_at(static_cast<T*>(*r), std::forward<Args>(args)...);
    guard.release();
    return std::unique_ptr<T, resource_deleter>(obj, resource_deleter(res, sizeof(T), alignof(T)));
}

template <class Policy> class spsc_chunk_queue_t;

template <> class spsc_chunk_queue_t<lock_free_t>
{
    static_assert(memory_policy<lock_free_t>);

  public:
    explicit spsc_chunk_queue_t(std::pmr::memory_resource& parent) noexcept;
    ~spsc_chunk_queue_t();
    spsc_chunk_queue_t(const spsc_chunk_queue_t&) = delete;
    auto operator=(const spsc_chunk_queue_t&) -> spsc_chunk_queue_t& = delete;
    spsc_chunk_queue_t(spsc_chunk_queue_t&&) = delete;

    auto push(segment_t chunk) noexcept -> std::expected<void, memory_error_t>;
    auto pop() noexcept -> std::expected<segment_t, memory_error_t>;
    auto empty() const noexcept -> bool;

  private:
    detail::spsc_chunk_queue_storage<lock_free_t> storage_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_HELPERS_HPP
