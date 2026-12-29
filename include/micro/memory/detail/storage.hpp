// SPDX-License-Identifier: AGPL-3.0-only

#ifndef MICRO_MEMORY_DETAIL_STORAGE_HPP
#define MICRO_MEMORY_DETAIL_STORAGE_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <micro/memory/types.hpp>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <type_traits>

namespace micro::memory::detail
{

inline constexpr std::size_t storage_bytes = 1024;

struct no_sync_t
{
};

template <memory_policy Policy> struct sync_members;

template <> struct sync_members<single_thread_t> : no_sync_t
{
};

template <> struct sync_members<lock_free_t>
{
    std::atomic<std::size_t> producer_seq{0};
    std::atomic<std::size_t> consumer_seq{0};
    std::atomic_flag spin;
    std::atomic<std::thread::id> spin_owner;
};

template <> struct sync_members<thread_safe_t>
{
    std::recursive_mutex mutex;
    std::shared_mutex shared_mutex;
};

template <class T> struct is_lock_or_atomic : std::false_type
{
};

template <class T> struct is_lock_or_atomic<std::atomic<T>> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::atomic_flag> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::mutex> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::recursive_mutex> : std::true_type
{
};

template <> struct is_lock_or_atomic<std::shared_mutex> : std::true_type
{
};

template <class T> inline constexpr bool is_lock_or_atomic_v = is_lock_or_atomic<T>::value;

template <memory_policy Policy> struct process_memory_storage : sync_members<Policy>
{
    alignas(std::max_align_t) std::array<std::byte, storage_bytes> state{};
};

template <memory_policy Policy> struct region_storage : sync_members<Policy>
{
    alignas(std::max_align_t) std::array<std::byte, storage_bytes> state{};
};

template <memory_policy Policy> struct thread_memory_storage : sync_members<Policy>
{
    alignas(std::max_align_t) std::array<std::byte, storage_bytes> state{};
};

template <memory_policy Policy> struct scoped_memory_storage : sync_members<Policy>
{
    alignas(std::max_align_t) std::array<std::byte, storage_bytes> state{};
};

template <memory_policy Policy> struct spsc_chunk_queue_storage : sync_members<Policy>
{
    alignas(std::max_align_t) std::array<std::byte, storage_bytes> state{};
};

template <class S>
concept no_lock_no_atomic_storage = !is_lock_or_atomic_v<S> && std::is_base_of_v<no_sync_t, S> &&
                                    std::is_trivially_copyable_v<decltype(S::state)>;

static_assert(std::is_empty_v<sync_members<single_thread_t>>);
static_assert(!is_lock_or_atomic_v<sync_members<single_thread_t>>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::producer_seq)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::consumer_seq)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::spin)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<lock_free_t>::spin_owner)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<thread_safe_t>::mutex)>);
static_assert(is_lock_or_atomic_v<decltype(sync_members<thread_safe_t>::shared_mutex)>);
static_assert(no_lock_no_atomic_storage<process_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<region_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<thread_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<scoped_memory_storage<single_thread_t>>);
static_assert(no_lock_no_atomic_storage<spsc_chunk_queue_storage<single_thread_t>>);

} // namespace micro::memory::detail

#endif // MICRO_MEMORY_DETAIL_STORAGE_HPP
