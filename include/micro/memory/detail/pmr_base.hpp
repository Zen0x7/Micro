// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_PMR_BASE_HPP
#define MICRO_MEMORY_DETAIL_PMR_BASE_HPP

#include <cstddef>
#include <cstdlib>
#include <memory_resource>

namespace micro::memory::detail
{

#ifdef MICRO_MEMORY_DEBUG
struct core_debug_counters_t;
#endif

class pmr_resource_base : public std::pmr::memory_resource
{
  public:
    using allocate_fn_t = auto (*)(void*, std::size_t, std::size_t) -> void*;
    using deallocate_fn_t = auto (*)(void*, void*, std::size_t, std::size_t) -> void;
    using is_equal_fn_t = auto (*)(const void*, const std::pmr::memory_resource*) noexcept -> bool;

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
    auto do_allocate(std::size_t bytes, std::size_t alignment) -> void* override
    {
        return dispatch_.allocate(this, bytes, alignment);
    }

    auto do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) -> void override
    {
        dispatch_.deallocate(this, ptr, bytes, alignment);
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
    static auto allocate(void* self, std::size_t bytes, std::size_t alignment) -> void*
    {
        const auto result = static_cast<Derived*>(self)->allocate(bytes, alignment);
        if (!result)
        {
            std::abort();
        }
        return *result;
    }

    static auto deallocate(void* self, void* ptr, std::size_t bytes, std::size_t alignment) noexcept
        -> void
    {
        if (!static_cast<Derived*>(self)->deallocate(ptr, bytes, alignment))
        {
            std::abort();
        }
    }

    [[nodiscard]] static auto is_equal(const void* self,
                                       const std::pmr::memory_resource* other) noexcept -> bool
    {
        return self == static_cast<const void*>(other);
    }
};

template <class Derived>
[[nodiscard]] auto make_pmr_dispatch() noexcept -> pmr_resource_base::dispatch_t
{
    return {.allocate = &pmr_dispatch_impl<Derived>::allocate,
            .deallocate = &pmr_dispatch_impl<Derived>::deallocate,
            .is_equal = &pmr_dispatch_impl<Derived>::is_equal};
}

struct lifecycle_guard_t
{
    lifecycle_guard_t(void (*cleanup_fn)(void* owner) noexcept, void* self) noexcept
        : cleanup(cleanup_fn), owner(self)
    {
    }

    lifecycle_guard_t(const lifecycle_guard_t&) = delete;
    auto operator=(const lifecycle_guard_t&) -> lifecycle_guard_t& = delete;
    lifecycle_guard_t(lifecycle_guard_t&&) = delete;
    auto operator=(lifecycle_guard_t&&) -> lifecycle_guard_t& = delete;

    ~lifecycle_guard_t() noexcept;

    void (*cleanup)(void* owner) noexcept = nullptr;
    void* owner = nullptr;
};

inline lifecycle_guard_t::~lifecycle_guard_t() noexcept
{
    if (cleanup != nullptr)
    {
        cleanup(owner);
    }
}

template <class Derived> struct lifecycle_cleanup_impl
{
    static auto cleanup(void* owner) noexcept -> void
    {
        static_cast<Derived*>(owner)->cleanup_resources();
    }
};

template <class Derived>
[[nodiscard]] auto make_cleanup(void* owner) noexcept -> void (*)(void*) noexcept
{
    (void)owner;
    return &lifecycle_cleanup_impl<Derived>::cleanup;
}

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_PMR_BASE_HPP
