// SPDX-License-Identifier: AGPL-3.0-only

#include "fault_injection.hpp"

#include <cerrno>
#include <cstddef>
#include <sys/mman.h>
#include <sys/types.h>

extern "C" auto __real_mmap(void* addr, std::size_t length, int prot, int flags, int fd,
                            off_t offset) noexcept -> void*;

namespace
{

thread_local std::size_t tl_mmap_calls = 0;
thread_local std::size_t tl_fail_after = 0;
thread_local bool tl_armed = false;

} // namespace

auto fault_arm_after(std::size_t n) noexcept -> void
{
    tl_mmap_calls = 0;
    tl_fail_after = n;
    tl_armed = true;
}

auto fault_disarm() noexcept -> void
{
    tl_armed = false;
    tl_fail_after = 0;
}

auto fault_mmap_calls() noexcept -> std::size_t
{
    return tl_mmap_calls;
}

extern "C" auto __wrap_mmap(void* addr, std::size_t length, int prot, int flags, int fd,
                            off_t offset) noexcept -> void*
{
    const std::size_t index = tl_mmap_calls++;
    if (tl_armed && index >= tl_fail_after)
    {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap(addr, length, prot, flags, fd, offset);
}

extern "C" auto __real_mmap64(void* addr, std::size_t length, int prot, int flags, int fd,
                              off64_t offset) noexcept -> void*;

extern "C" auto __wrap_mmap64(void* addr, std::size_t length, int prot, int flags, int fd,
                              off64_t offset) noexcept -> void*
{
    const std::size_t index = tl_mmap_calls++;
    if (tl_armed && index >= tl_fail_after)
    {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return __real_mmap64(addr, length, prot, flags, fd, offset);
}

extern "C" auto __real_abort() noexcept -> void;

#ifdef MICRO_TESTS_GCOV
// Death-test children die via SIGABRT; flush gcov counters first so the
// defensive abort branches are represented in the coverage report.
extern "C" auto __gcov_dump() noexcept -> void;
#endif

extern "C" auto __wrap_abort() noexcept -> void
{
#ifdef MICRO_TESTS_GCOV
    __gcov_dump();
#endif
    __real_abort();
}
