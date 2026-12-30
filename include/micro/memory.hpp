// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_HPP
#define MICRO_MEMORY_HPP

// L8 (residual risk, not enforced by std::pmr): a std::pmr container bound to
// scoped_memory_t must never be copied or assigned into an ancestor-bound
// container; std::pmr::polymorphic_allocator::select_on_container_copy_construction
// returns the default heap resource. Promotion requires explicit copy_into.
#include <micro/memory/detail/side_table.hpp>
#include <micro/memory/detail/storage.hpp>
#include <micro/memory/helpers.hpp>
#include <micro/memory/process_memory.hpp>
#include <micro/memory/region.hpp>
#include <micro/memory/scoped_memory.hpp>
#include <micro/memory/thread_memory.hpp>
#include <micro/memory/types.hpp>

#endif // MICRO_MEMORY_HPP
