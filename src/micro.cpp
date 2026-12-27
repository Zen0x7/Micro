// SPDX-License-Identifier: AGPL-3.0-only

#include "micro/micro.hpp"

namespace micro
{

auto get_version() -> version_t
{
    return {.major = MICRO_MAJOR, .minor = MICRO_MINOR, .patch = MICRO_PATCH};
}

} // namespace micro