// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_PMR_BASE_HPP
#define MICRO_MEMORY_DETAIL_PMR_BASE_HPP

#include <cstddef>
#include <cstdlib>
#include <memory_resource>
#include <micro/memory/detail/storage.hpp>
#include <type_traits>
#include <utility>

namespace micro::memory::detail
{

#ifdef MICRO_MEMORY_DEBUG
struct core_debug_counters_t;
#endif

class pmr_resource_base : public std::pmr::memory_resource
{
  public:
    using allocate_fn_t = auto (*)(pmr_resource_base* self, std::size_t bytes,
                                   std::size_t alignment) -> std::byte*;
    using deallocate_fn_t = auto (*)(pmr_resource_base* self, std::byte* ptr, std::size_t bytes,
                                     std::size_t alignment) -> void;
    using is_equal_fn_t = auto (*)(const pmr_resource_base* self,
                                   const std::pmr::memory_resource* other) noexcept -> bool;

    struct dispatch_t
    {
        allocate_fn_t allocate;
        deallocate_fn_t deallocate;
        is_equal_fn_t is_equal;
    };

    explicit pmr_resource_base(dispatch_t dispatch) noexcept : dispatch_(dispatch)
    {
    }

    ~pmr_resource_base() override = default;

  protected:
    pmr_resource_base(const pmr_resource_base&) = default;
    auto operator=(const pmr_resource_base&) -> pmr_resource_base& = default;
    pmr_resource_base(pmr_resource_base&&) = default;
    auto operator=(pmr_resource_base&&) -> pmr_resource_base& = default;

  private:
    // NOSONAR: std::pmr::memory_resource::do_allocate and do_deallocate are
    // standard virtual functions whose signature mandates void*. The entire
    // framework uses std::byte*; the conversion happens only at this boundary.
    auto do_allocate(std::size_t bytes, std::size_t alignment)
        -> decltype(std::declval<std::pmr::memory_resource&>().allocate( // NOSONAR
            std::size_t{0}, alignof(std::max_align_t))) override
    {
        return dispatch_.allocate(this, bytes, alignment);
    }

    auto do_deallocate(decltype(std::declval<std::pmr::memory_resource&>().allocate( // NOSONAR
                           std::size_t{0}, alignof(std::max_align_t))) ptr,
                       std::size_t bytes, std::size_t alignment) -> void override
    {
        dispatch_.deallocate(this, static_cast<std::byte*>(ptr), bytes, alignment);
    }

    [[nodiscard]] auto do_is_equal(const std::pmr::memory_resource& other) const noexcept
        -> bool override
    {
        return dispatch_.is_equal(this, &other);
    }

    dispatch_t dispatch_;
};

template <class Derived> struct pmr_dispatch_impl
{
    static_assert(std::is_base_of_v<pmr_resource_base, Derived>);

    static auto allocate(pmr_resource_base* self, std::size_t bytes, std::size_t alignment)
        -> std::byte*
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        const auto result = static_cast<Derived*>(self)->try_allocate(bytes, alignment);
        if (!result)
        {
            std::abort();
        }
        return *result;
    }

    static auto deallocate(pmr_resource_base* self, std::byte* ptr, std::size_t bytes,
                           std::size_t alignment) noexcept -> void
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        if (!static_cast<Derived*>(self)->try_deallocate(ptr, bytes, alignment))
        {
            std::abort();
        }
    }

    [[nodiscard]] static auto is_equal(const pmr_resource_base* self,
                                       const std::pmr::memory_resource* other) noexcept -> bool
    {
        return static_cast<const std::pmr::memory_resource*>(self) == other;
    }
};

template <class Derived>
[[nodiscard]] auto make_pmr_dispatch() noexcept -> pmr_resource_base::dispatch_t
{
    return {.allocate = &pmr_dispatch_impl<Derived>::allocate,
            .deallocate = &pmr_dispatch_impl<Derived>::deallocate,
            .is_equal = &pmr_dispatch_impl<Derived>::is_equal};
}

template <class Derived> struct lifecycle_cleanup_impl
{
    static auto cleanup(Derived* owner) noexcept -> void
    {
        owner->cleanup_resources();
    }
};

template <class Owner, void (*Cleanup)(Owner*) noexcept> struct lifecycle_guard_t
{
    explicit lifecycle_guard_t(Owner* self) noexcept : owner(self)
    {
    }

    lifecycle_guard_t(const lifecycle_guard_t&) = delete;
    auto operator=(const lifecycle_guard_t&) -> lifecycle_guard_t& = delete;
    lifecycle_guard_t(lifecycle_guard_t&&) = delete;
    auto operator=(lifecycle_guard_t&&) -> lifecycle_guard_t& = delete;

    ~lifecycle_guard_t() noexcept
    {
        if (owner != nullptr)
        {
            Cleanup(owner);
        }
    }

    Owner* owner = nullptr;
};

template <class Derived>
using scoped_lifecycle_guard_t =
    lifecycle_guard_t<Derived, &lifecycle_cleanup_impl<Derived>::cleanup>;

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_PMR_BASE_HPP
