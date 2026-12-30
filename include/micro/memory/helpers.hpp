// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_HELPERS_HPP
#define MICRO_MEMORY_HELPERS_HPP

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <memory>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/types.hpp>
#include <new>
#include <type_traits>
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

template <class Resource>
concept fallible_allocator = requires(Resource& res, std::size_t bytes, std::size_t alignment) {
    {
        res.try_allocate(bytes, alignment)
    } -> std::same_as<std::expected<std::byte*, memory_error_t>>;
};

template <class Resource>
concept secret_allocator =
    fallible_allocator<Resource> &&
    requires(Resource& res, std::size_t bytes, std::size_t alignment, secret_t secret) {
        {
            res.try_allocate(bytes, alignment, secret)
        } -> std::same_as<std::expected<std::byte*, memory_error_t>>;
    };

template <class Resource>
concept fallible_deallocator =
    requires(Resource& res, std::byte* ptr, std::size_t bytes, std::size_t alignment) {
        {
            res.try_deallocate(ptr, bytes, alignment)
        } -> std::same_as<std::expected<void, memory_error_t>>;
    };

template <class T, class Storage>
    requires std::same_as<T, core_handle_t> || std::same_as<T, spsc_ring_t>
auto aligned_slot(Storage& storage) noexcept -> T*
{
    if constexpr (std::same_as<T, core_handle_t>)
    {
        return std::addressof(storage.handle);
    }
    else
    {
        return std::addressof(storage.ring);
    }
}

template <class T, class Storage>
    requires std::same_as<T, core_handle_t> || std::same_as<T, spsc_ring_t>
auto aligned_slot(const Storage& storage) noexcept -> const T*
{
    if constexpr (std::same_as<T, core_handle_t>)
    {
        return std::addressof(storage.handle);
    }
    else
    {
        return std::addressof(storage.ring);
    }
}

struct allocation_guard
{
    std::pmr::memory_resource* res;
    std::byte* ptr;
    std::size_t bytes;
    std::size_t alignment;
    bool armed = true;

    allocation_guard(std::pmr::memory_resource* res_ptr, std::byte* ptr_val, std::size_t bytes_val,
                     std::size_t alignment_val) noexcept;
    allocation_guard(const allocation_guard&) = delete;
    auto operator=(const allocation_guard&) -> allocation_guard& = delete;
    allocation_guard(allocation_guard&&) = delete;
    auto operator=(allocation_guard&&) -> allocation_guard& = delete;
    ~allocation_guard() noexcept;
    auto release() noexcept -> void;
};

template <secret_allocator Resource>
auto try_allocate(Resource& res, std::size_t bytes, std::size_t alignment, bool secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    return secret ? res.try_allocate(bytes, alignment, secret_t{})
                  : res.try_allocate(bytes, alignment);
}

template <fallible_allocator Resource>
    requires(!secret_allocator<Resource>)
auto try_allocate(Resource& res, std::size_t bytes, std::size_t alignment, bool secret) noexcept
    -> std::expected<std::byte*, memory_error_t>
{
    (void)secret;
    return res.try_allocate(bytes, alignment);
}

auto try_allocate(std::pmr::memory_resource& res, std::size_t bytes, std::size_t alignment,
                  bool secret) noexcept -> std::expected<std::byte*, memory_error_t>;

template <fallible_deallocator Resource>
auto try_deallocate(Resource& res, std::byte* ptr, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>
{
    return res.try_deallocate(ptr, bytes, alignment);
}

auto try_deallocate(std::pmr::memory_resource& res, std::byte* ptr, std::size_t bytes,
                    std::size_t alignment) noexcept -> std::expected<void, memory_error_t>;

} // namespace detail

class resource_deleter
{
  public:
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    resource_deleter(std::pmr::memory_resource& res, std::size_t bytes,
                     std::size_t alignment) noexcept;

    template <class P> auto operator()(P* ptr) const noexcept -> void;

  private:
    std::pmr::memory_resource* res_;
    std::size_t bytes_;
    std::size_t alignment_;
};

template <class P> auto resource_deleter::operator()(P* ptr) const noexcept -> void
{
    if (ptr == nullptr || res_ == nullptr)
    {
        return;
    }
    ptr->~P();
    const auto result = detail::try_deallocate(
        *res_, std::as_writable_bytes(std::span{ptr, 1}).data(), bytes_, alignment_);
    if (!result.has_value())
    {
        std::abort();
    }
}

template <memory_rebind_copyable T>
auto copy_into(std::pmr::memory_resource& dst, const T& src) noexcept
    -> std::expected<T, memory_error_t>
{
    return src.rebind_copy(dst);
}

template <detail::pmr_container T>
auto copy_into(std::pmr::memory_resource& dst, const T& src) -> std::expected<T, memory_error_t>
{
    return T(src, typename T::allocator_type(&dst));
}

namespace detail
{

template <class T, class Resource, bool Secret, class... Args>
auto allocate_unique_impl(Resource& res,
                          Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    auto result = try_allocate(res, sizeof(T), alignof(T), Secret);
    if (!result)
    {
        return std::unexpected(result.error());
    }
    allocation_guard guard(&res, *result, sizeof(T), alignof(T));
    auto owned = std::unique_ptr<T, resource_deleter>(::new (static_cast<void*>(*result))
                                                          T(std::forward<Args>(args)...),
                                                      resource_deleter(res, sizeof(T), alignof(T)));
    guard.release();
    return owned;
}

} // namespace detail

template <class T, class... Args>
auto allocate_unique(std::pmr::memory_resource& res,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    return detail::allocate_unique_impl<T, std::pmr::memory_resource, false>(
        res, std::forward<Args>(args)...);
}

template <class T, class... Args>
auto allocate_unique(std::pmr::memory_resource& res, secret_t secret,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    (void)secret;
    return detail::allocate_unique_impl<T, std::pmr::memory_resource, true>(
        res, std::forward<Args>(args)...);
}

template <class T, detail::fallible_allocator Resource, class... Args>
auto allocate_unique(Resource& res,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    return detail::allocate_unique_impl<T, Resource, false>(res, std::forward<Args>(args)...);
}

template <class T, detail::fallible_allocator Resource, class... Args>
auto allocate_unique(Resource& res, secret_t secret,
                     Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    -> std::expected<std::unique_ptr<T, resource_deleter>, memory_error_t>
{
    (void)secret;
    return detail::allocate_unique_impl<T, Resource, true>(res, std::forward<Args>(args)...);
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
    auto operator=(spsc_chunk_queue_t&&) -> spsc_chunk_queue_t& = delete;

    auto push(const segment_t& chunk) noexcept -> std::expected<void, memory_error_t>;
    auto pop() noexcept -> std::expected<segment_t, memory_error_t>;
    [[nodiscard]] auto empty() const noexcept -> bool;

  private:
    alignas(std::max_align_t) detail::spsc_chunk_queue_storage<lock_free_t> storage_;
};

} // namespace micro::memory

#endif // MICRO_MEMORY_HELPERS_HPP
