// SPDX-License-Identifier: AGPL-3.0-only

#pragma once

#include <cstddef>

// Test-binary-only mmap fault injection (-Wl,--wrap=mmap). After n successful
// calls on the current thread, every mmap fails with ENOMEM/MAP_FAILED until
// fault_disarm(), so teardown mappings proceed normally. Counters are per-thread.
auto fault_arm_after(std::size_t n) noexcept -> void;
auto fault_disarm() noexcept -> void;
[[nodiscard]] auto fault_mmap_calls() noexcept -> std::size_t;
