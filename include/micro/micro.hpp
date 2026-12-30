// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MICRO_HPP
#define MICRO_MICRO_HPP

#include <micro/memory.hpp>
#include <micro/version.hpp>

namespace micro
{

struct version_t
{
    int major;
    int minor;
    int patch;
};

auto get_version() -> version_t;

} // namespace micro

static_assert(MICRO_MAJOR >= 0);

#endif // MICRO_MICRO_HPP