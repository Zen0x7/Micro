// SPDX-License-Identifier: AGPL-3.0-only

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "core.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <micro/memory/detail/side_table.hpp>
#include <sys/mman.h>
#include <unistd.h>

namespace micro::memory::detail
{

namespace
{

constexpr std::size_t kMaxRoots = 8;
constexpr std::size_t kMaxClasses = 16;
constexpr std::size_t kGenericPool = kMaxClasses * 2;
constexpr std::size_t kPoolCount = kGenericPool + 1;
constexpr std::size_t kMaxChunks = 2048;
constexpr std::size_t kMaxSlabs = 16384;
constexpr std::size_t kMaxSegments = 8192;
constexpr std::size_t kMaxRecords = 65536;
constexpr std::size_t kRecordMask = kMaxRecords - 1;
constexpr std::size_t kMaxHandlers = 4096;
constexpr std::size_t kNoOffset = std::numeric_limits<std::size_t>::max();

enum class path_t : std::uint8_t
{
    slab,
    bump,
    large,
    huge,
    handler
};

struct large_seg_t
{
    void* base = nullptr;
    std::size_t bytes = 0;
    chunk_t* chunk = nullptr;
    bool in_use = false;
    bool active = false;
    bool secret = false;
    large_seg_t* next_free = nullptr;
};

struct alloc_record_t
{
    std::uintptr_t ptr = 0;
    const void* owner = nullptr;
    core_owner_kind_t owner_kind = core_owner_kind_t::root;
    std::size_t root_index = 0;
    std::size_t requested = 0;
    std::size_t charged = 0;
    std::size_t alignment = 0;
    std::size_t epoch = 0;
    std::size_t canary = 0;
    std::size_t slab_index = 0;
    std::size_t seg_index = 0;
    std::size_t chunk_index = 0;
    std::size_t next_secret = 0;
    path_t path = path_t::slab;
    bool secret = false;
};

struct secret_slot_t
{
    std::size_t slab_index;
    std::size_t offset;
};

struct handler_record_t
{
    void* ptr = nullptr;
    std::size_t bytes = 0;
    std::size_t alignment = 0;
    std::size_t root_index = 0;
    bool secret = false;
};

struct root_totals_t
{
    bool used = false;
    core_state_t* root = nullptr;
    std::size_t class_count = 0;
    std::size_t classes[kMaxClasses]{};
    pool_t pools[kPoolCount]{};
    large_seg_t* large_free = nullptr;
    std::size_t bytes_mmap = 0;
    std::size_t in_use = 0;
    std::size_t heap_bytes = 0;
    std::size_t cached_bytes = 0;
    std::size_t peak_resident = 0;
    std::size_t chunks = 0;
    std::size_t slabs = 0;
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
    std::size_t live_children = 0;
    std::size_t next_chunk_bytes = 0;
    std::size_t generation = 0;
};

class spin_lock_t
{
  public:
    auto lock() noexcept -> void
    {
        while (flag_.test_and_set(std::memory_order_acquire))
        {
            while (flag_.test(std::memory_order_relaxed))
            {
            }
        }
    }

    auto unlock() noexcept -> void
    {
        flag_.clear(std::memory_order_release);
    }

  private:
    std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
};

struct guard_t
{
    explicit guard_t(spin_lock_t& lock) noexcept : lock_(&lock)
    {
        lock_->lock();
    }

    guard_t(const guard_t&) = delete;
    auto operator=(const guard_t&) -> guard_t& = delete;

    ~guard_t()
    {
        lock_->unlock();
    }

    spin_lock_t* lock_;
};

root_totals_t g_roots[kMaxRoots];
chunk_t g_chunks[kMaxChunks];
slab_t g_slabs[kMaxSlabs];
large_seg_t g_segments[kMaxSegments];
alloc_record_t g_records[kMaxRecords];
alloc_record_t g_secret_scratch[8192];
secret_slot_t g_secret_slots[65536];
std::size_t g_secret_slot_count = 0;
handler_record_t g_handlers[kMaxHandlers];
spin_lock_t g_core_lock;

auto page_size() noexcept -> std::size_t
{
    static std::atomic<std::size_t> cached{0};
    std::size_t p = cached.load(std::memory_order_relaxed);
    if (p == 0)
    {
        const long v = ::sysconf(_SC_PAGESIZE);
        p = v > 0 ? static_cast<std::size_t>(v) : std::size_t{4096};
        cached.store(p, std::memory_order_relaxed);
    }
    return p;
}

auto align_up(std::size_t n, std::size_t a) noexcept -> std::size_t
{
    return (n + a - 1) & ~(a - 1);
}

auto hash_ptr(std::uintptr_t p) noexcept -> std::size_t
{
    auto x = static_cast<std::uint64_t>(p);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return static_cast<std::size_t>(x);
}

auto secure_zero(void* p, std::size_t bytes) noexcept -> void
{
    if (p == nullptr || bytes == 0)
    {
        return;
    }
#if defined(__GLIBC__)
    ::explicit_bzero(p, bytes);
#else
    volatile auto* q = static_cast<volatile unsigned char*>(p);
    while (bytes-- != 0)
    {
        *q++ = 0;
    }
    asm volatile("" : : "r"(p) : "memory");
#endif
}

auto debug_poison(void* p, std::size_t bytes, std::size_t canary) noexcept -> void
{
#if defined(MICRO_MEMORY_DEBUG)
    const std::size_t n = bytes < sizeof(std::size_t) ? bytes : sizeof(std::size_t);
    if (n != 0)
    {
        std::memset(static_cast<std::byte*>(p) + (bytes - n), static_cast<int>(canary & 0xFFu), n);
    }
#else
    (void)p;
    (void)bytes;
    (void)canary;
#endif
}

auto find_record(std::uintptr_t ptr) noexcept -> std::size_t
{
    const std::size_t start = hash_ptr(ptr) & kRecordMask;
    for (std::size_t step = 0; step < kMaxRecords; ++step)
    {
        const std::size_t idx = (start + step) & kRecordMask;
        if (g_records[idx].ptr == 0)
        {
            return kMaxRecords;
        }
        if (g_records[idx].ptr == ptr)
        {
            return idx;
        }
    }
    return kMaxRecords;
}

auto insert_record(const alloc_record_t& rec) noexcept -> std::size_t
{
    const std::size_t start = hash_ptr(rec.ptr) & kRecordMask;
    for (std::size_t step = 0; step < kMaxRecords; ++step)
    {
        const std::size_t idx = (start + step) & kRecordMask;
        if (g_records[idx].ptr == 0 || g_records[idx].ptr == rec.ptr)
        {
            g_records[idx] = rec;
            return idx;
        }
    }
    return kMaxRecords;
}

auto erase_record(std::size_t hole) noexcept -> void
{
    std::size_t i = hole;
    for (;;)
    {
        g_records[i] = alloc_record_t{};
        std::size_t j = i;
        for (;;)
        {
            j = (j + 1) & kRecordMask;
            if (g_records[j].ptr == 0)
            {
                return;
            }
            const std::size_t home = hash_ptr(g_records[j].ptr) & kRecordMask;
            const std::size_t to_j = (j - i) & kRecordMask;
            const std::size_t from_home = (j - home) & kRecordMask;
            if (from_home >= to_j)
            {
                g_records[i] = g_records[j];
                i = j;
                break;
            }
        }
    }
}

auto alloc_chunk_slot() noexcept -> chunk_t*
{
    for (std::size_t i = 0; i < kMaxChunks; ++i)
    {
        if (!g_chunks[i].active)
        {
            return &g_chunks[i];
        }
    }
    return nullptr;
}

auto alloc_slab_slot() noexcept -> slab_t*
{
    for (std::size_t i = 0; i < kMaxSlabs; ++i)
    {
        if (!g_slabs[i].active)
        {
            return &g_slabs[i];
        }
    }
    return nullptr;
}

auto alloc_segment_slot() noexcept -> large_seg_t*
{
    for (std::size_t i = 0; i < kMaxSegments; ++i)
    {
        if (!g_segments[i].active)
        {
            return &g_segments[i];
        }
    }
    return nullptr;
}

auto alloc_handler_slot() noexcept -> handler_record_t*
{
    for (std::size_t i = 0; i < kMaxHandlers; ++i)
    {
        if (g_handlers[i].ptr == nullptr)
        {
            return &g_handlers[i];
        }
    }
    return nullptr;
}

auto pool_at(root_totals_t& r, std::size_t class_index, bool secret) noexcept -> pool_t&
{
    return r.pools[class_index * 2 + (secret ? 1 : 0)];
}

auto unlink_slab(pool_t& pool, slab_t* target) noexcept -> void
{
    for (slab_t** link = &pool.active_slabs; *link != nullptr; link = &(*link)->next)
    {
        if (*link == target)
        {
            *link = target->next;
            target->next = nullptr;
            return;
        }
    }
    for (slab_t** link = &pool.full_slabs; *link != nullptr; link = &(*link)->next)
    {
        if (*link == target)
        {
            *link = target->next;
            target->next = nullptr;
            return;
        }
    }
}

auto update_charge(core_state_t* owner, std::size_t delta, bool increase,
                   bool count_alloc) noexcept -> void
{
    if (owner == nullptr)
    {
        return;
    }
    root_totals_t& r = g_roots[owner->root_index];
    for (core_state_t* s = owner; s != nullptr; s = s->parent)
    {
        if (increase)
        {
            s->bytes_in_use += delta;
            if (count_alloc)
            {
                ++s->allocations;
            }
        }
        else
        {
            s->bytes_in_use -= delta;
            if (count_alloc)
            {
                ++s->deallocations;
            }
        }
    }
    if (increase)
    {
        r.in_use += delta;
        ++r.allocations;
    }
    else
    {
        r.in_use -= delta;
        ++r.deallocations;
    }
}

auto update_peak(root_totals_t& r) noexcept -> void
{
    const std::size_t resident = r.bytes_mmap + r.heap_bytes;
    if (resident > r.peak_resident)
    {
        r.peak_resident = resident;
    }
}

auto total_resident(const root_totals_t& r) noexcept -> std::size_t
{
    return r.bytes_mmap + r.heap_bytes;
}

auto budget_left(const core_state_t& state) noexcept -> std::size_t
{
    const root_totals_t& r = g_roots[state.root_index];
    for (const core_state_t* s = &state; s != nullptr; s = s->parent)
    {
        if (s->kind == core_owner_kind_t::scope && s->budget != 0)
        {
            return s->budget > s->bytes_in_use ? s->budget - s->bytes_in_use : 0;
        }
    }
    for (const core_state_t* s = &state; s != nullptr; s = s->parent)
    {
        if (s->kind == core_owner_kind_t::region && s->budget != 0)
        {
            return s->budget > s->bytes_in_use ? s->budget - s->bytes_in_use : 0;
        }
    }
    return r.root->config.max_rss_bytes > total_resident(r)
               ? r.root->config.max_rss_bytes - total_resident(r)
               : 0;
}

auto release_chunk(chunk_t& chunk) noexcept -> void
{
    root_totals_t& r = g_roots[chunk.root_index];
    pool_t& pool = chunk.class_index >= kMaxClasses ? r.pools[kGenericPool]
                                                    : pool_at(r, chunk.class_index, chunk.secret);
    const std::size_t cap = r.root->config.thread_cache_cap * r.root->config.chunk_bytes;
    if (r.cached_bytes + chunk.bytes <= cap)
    {
        chunk.cached = true;
        chunk.next = pool.cached_chunks;
        pool.cached_chunks = &chunk;
        r.cached_bytes += chunk.bytes;
        return;
    }
    core_munmap(chunk);
}

auto carve_chunk(pool_t& pool, chunk_t& chunk, std::size_t class_bytes,
                 bool secret) noexcept -> bool
{
    const memory_config_t& cfg = g_roots[chunk.root_index].root->config;
    const std::size_t page = page_size();
    std::size_t target = class_bytes <= cfg.small_threshold ? std::min(cfg.chunk_bytes, page)
                                                            : align_up(class_bytes, page);
    if (target > chunk.bytes)
    {
        target = chunk.bytes;
    }
    const std::size_t slots = target / class_bytes;
    if (slots == 0)
    {
        return false;
    }
    const std::size_t slab_bytes = slots * class_bytes;
    const std::size_t slab_total = chunk.bytes / slab_bytes;
    if (slab_total > kMaxSlabs || (secret && g_secret_slot_count + slab_total * slots > 65536))
    {
        return false;
    }
    auto* base = static_cast<std::byte*>(chunk.data);
    for (std::size_t s = 0; s < slab_total; ++s)
    {
        slab_t* slab = alloc_slab_slot();
        if (slab == nullptr)
        {
            return false;
        }
        slab->active = true;
        slab->data = base + s * slab_bytes;
        slab->bytes = slab_bytes;
        slab->slot_bytes = class_bytes;
        slab->slot_count = slots;
        slab->free_count = slots;
        slab->free_head = 0;
        slab->class_index = chunk.class_index;
        slab->chunk = &chunk;
        slab->chunk_next = chunk.slabs;
        chunk.slabs = slab;
        ++chunk.slab_count;
        ++chunk.empty_count;
        ++g_roots[chunk.root_index].slabs;
        ++pool.slabs;
        pool.free_slots += slots;
        const std::size_t slab_index = static_cast<std::size_t>(slab - g_slabs) + 1;
        for (std::size_t i = 0; i < slots; ++i)
        {
            if (secret)
            {
                g_secret_slots[g_secret_slot_count++] = secret_slot_t{slab_index, i * class_bytes};
            }
            else
            {
                const std::size_t next = i + 1 < slots ? (i + 1) * class_bytes : kNoOffset;
                std::memcpy(base + s * slab_bytes + i * class_bytes, &next, sizeof(next));
            }
        }
        slab->next = pool.active_slabs;
        pool.active_slabs = slab;
    }
    chunk.used = slab_total * slab_bytes;
    if (secret)
    {
        side_table::register_secret_range(base, base + chunk.bytes);
    }
    return true;
}

auto detach_chunk(pool_t& pool, chunk_t& chunk) noexcept -> void
{
    root_totals_t& r = g_roots[chunk.root_index];
    if (chunk.secret && g_secret_slot_count != 0)
    {
        std::size_t keep = 0;
        for (std::size_t i = 0; i < g_secret_slot_count; ++i)
        {
            const secret_slot_t entry = g_secret_slots[i];
            if (entry.slab_index == 0 || g_slabs[entry.slab_index - 1].chunk == &chunk)
            {
                continue;
            }
            g_secret_slots[keep++] = entry;
        }
        g_secret_slot_count = keep;
    }
    slab_t* slab = chunk.slabs;
    while (slab != nullptr)
    {
        slab_t* next = slab->chunk_next;
        unlink_slab(pool, slab);
        slab->active = false;
        slab->chunk = nullptr;
        slab->chunk_next = nullptr;
        slab->data = nullptr;
        --r.slabs;
        --pool.slabs;
        pool.free_slots -= slab->free_count;
        slab = next;
    }
    chunk.slabs = nullptr;
    chunk.slab_count = 0;
    chunk.empty_count = 0;
    chunk.used = 0;
    if (chunk.secret)
    {
        side_table::unregister_secret_range(chunk.data,
                                            static_cast<std::byte*>(chunk.data) + chunk.bytes);
    }
}

auto acquire_class_chunk(root_totals_t& r, pool_t& pool, std::size_t class_index,
                         bool secret) noexcept -> chunk_t*
{
    constexpr std::size_t kClassLimit = kMaxClasses;
    pool_t& cache_pool = class_index < kClassLimit ? pool : r.pools[kGenericPool];
    if (cache_pool.cached_chunks != nullptr)
    {
        chunk_t* chunk = cache_pool.cached_chunks;
        cache_pool.cached_chunks = chunk->next;
        chunk->next = nullptr;
        chunk->cached = false;
        r.cached_bytes -= chunk->bytes;
        chunk->class_index = class_index;
        chunk->secret = secret;
        if (!carve_chunk(pool, *chunk,
                         class_index < kClassLimit ? pool.class_bytes : r.root->config.chunk_bytes,
                         secret))
        {
            core_munmap(*chunk);
            return nullptr;
        }
        return chunk;
    }
    const memory_config_t& cfg = r.root->config;
    std::size_t size = std::max(cfg.chunk_bytes, r.next_chunk_bytes);
    if (class_index < kClassLimit && pool.class_bytes > size)
    {
        size = align_up(pool.class_bytes, page_size());
    }
    if (size > cfg.max_rss_bytes - total_resident(r))
    {
        return nullptr;
    }
    chunk_t* chunk = core_mmap(size, static_cast<std::size_t>(&r - g_roots));
    if (chunk == nullptr)
    {
        return nullptr;
    }
    chunk->class_index = class_index;
    chunk->secret = secret;
    if (!carve_chunk(pool, *chunk, class_index < kClassLimit ? pool.class_bytes : cfg.chunk_bytes,
                     secret))
    {
        core_munmap(*chunk);
        return nullptr;
    }
    const std::size_t grown = r.next_chunk_bytes * (cfg.growth_factor > 1 ? cfg.growth_factor : 1);
    r.next_chunk_bytes =
        grown < r.next_chunk_bytes || grown > cfg.max_rss_bytes ? cfg.max_rss_bytes : grown;
    return chunk;
}

auto class_index_for(const root_totals_t& r, std::size_t bytes) noexcept -> std::size_t
{
    for (std::size_t i = 0; i < r.class_count; ++i)
    {
        if (r.classes[i] >= bytes)
        {
            return i;
        }
    }
    return r.class_count;
}

auto slab_alloc(root_totals_t& r, std::size_t class_index, bool secret,
                std::size_t& out_slab_index) noexcept -> void*
{
    pool_t& pool = pool_at(r, class_index, secret);
    if (pool.active_slabs == nullptr)
    {
        if (acquire_class_chunk(r, pool, class_index, secret) == nullptr)
        {
            return nullptr;
        }
    }
    slab_t* slab = pool.active_slabs;
    while (slab != nullptr && slab->free_count == 0)
    {
        slab = slab->next;
    }
    if (slab == nullptr)
    {
        return nullptr;
    }
    const std::size_t slab_index = static_cast<std::size_t>(slab - g_slabs) + 1;
    std::size_t offset = 0;
    if (slab->secret)
    {
        bool found = false;
        for (std::size_t i = g_secret_slot_count; i-- > 0;)
        {
            if (g_secret_slots[i].slab_index == slab_index)
            {
                offset = g_secret_slots[i].offset;
                g_secret_slots[i] = g_secret_slots[--g_secret_slot_count];
                found = true;
                break;
            }
        }
        if (!found)
        {
            return nullptr;
        }
    }
    else
    {
        offset = slab->free_head;
        std::size_t next = kNoOffset;
        std::memcpy(&next, static_cast<std::byte*>(slab->data) + offset, sizeof(next));
        slab->free_head = next;
    }
    auto* slot = static_cast<std::byte*>(slab->data) + offset;
    --slab->free_count;
    --pool.free_slots;
    if (slab->free_count == 0)
    {
        unlink_slab(pool, slab);
        slab->next = pool.full_slabs;
        pool.full_slabs = slab;
    }
    out_slab_index = slab_index;
    return slot;
}

auto slab_free(root_totals_t& r, std::size_t slab_index, void* ptr, std::size_t charged,
               std::size_t canary) noexcept -> void
{
    slab_t& slab = g_slabs[slab_index - 1];
    pool_t& pool = pool_at(r, slab.class_index, slab.secret);
    const bool wipe = slab.secret || side_table::is_secret_range(ptr);
    if (wipe)
    {
        secure_zero(ptr, charged);
    }
    else
    {
        debug_poison(ptr, charged, canary);
    }
#if defined(MICRO_MEMORY_DEBUG)
    side_table::register_canary(ptr, charged, wipe ? 0 : canary);
#endif
    const std::size_t offset =
        static_cast<std::size_t>(static_cast<std::byte*>(ptr) - static_cast<std::byte*>(slab.data));
    if (wipe)
    {
        // Secret slots keep their out-of-line free index so the wiped block stays zeroed.
        if (g_secret_slot_count < 65536)
        {
            g_secret_slots[g_secret_slot_count++] = secret_slot_t{slab_index, offset};
        }
    }
    else
    {
        std::memcpy(ptr, &slab.free_head, sizeof(slab.free_head));
    }
    slab.free_head = offset;
    ++slab.free_count;
    ++pool.free_slots;
    if (slab.free_count == 1)
    {
        unlink_slab(pool, &slab);
        slab.next = pool.active_slabs;
        pool.active_slabs = &slab;
    }
    chunk_t& chunk = *slab.chunk;
    if (slab.free_count == slab.slot_count)
    {
        ++chunk.empty_count;
        if (chunk.empty_count == chunk.slab_count)
        {
            pool_t& owner_pool = chunk.class_index >= kMaxClasses
                                     ? r.pools[kGenericPool]
                                     : pool_at(r, chunk.class_index, chunk.secret);
            detach_chunk(owner_pool, chunk);
            release_chunk(chunk);
        }
    }
}

auto unlink_segment(root_totals_t& r, large_seg_t* target) noexcept -> void
{
    for (large_seg_t** link = &r.large_free; *link != nullptr; link = &(*link)->next_free)
    {
        if (*link == target)
        {
            *link = target->next_free;
            target->next_free = nullptr;
            return;
        }
    }
}

auto segment_alloc(root_totals_t& r, std::size_t want, bool secret,
                   std::size_t& out_seg_index) noexcept -> large_seg_t*
{
    large_seg_t* best = nullptr;
    for (large_seg_t* s = r.large_free; s != nullptr; s = s->next_free)
    {
        if (s->secret == secret && s->bytes >= want && (best == nullptr || s->bytes < best->bytes))
        {
            best = s;
        }
    }
    if (best != nullptr)
    {
        unlink_segment(r, best);
        best->in_use = true;
        out_seg_index = static_cast<std::size_t>(best - g_segments) + 1;
        return best;
    }
    const memory_config_t& cfg = r.root->config;
    const std::size_t page = page_size();
    std::size_t size = std::max(cfg.chunk_bytes, want);
    size = align_up(size, page);
    if (size > cfg.max_rss_bytes - total_resident(r))
    {
        return nullptr;
    }
    chunk_t* chunk = core_mmap(size, static_cast<std::size_t>(&r - g_roots));
    if (chunk == nullptr)
    {
        return nullptr;
    }
    chunk->class_index = kGenericPool;
    chunk->secret = secret;
    auto* base = static_cast<std::byte*>(chunk->data);
    std::size_t offset = 0;
    while (offset + want <= chunk->bytes)
    {
        large_seg_t* seg = alloc_segment_slot();
        if (seg == nullptr)
        {
            break;
        }
        seg->base = base + offset;
        seg->bytes = want;
        seg->chunk = chunk;
        seg->in_use = false;
        seg->active = true;
        seg->secret = secret;
        seg->next_free = r.large_free;
        r.large_free = seg;
        ++chunk->slab_count;
        ++chunk->empty_count;
        offset += want;
    }
    if (chunk->slab_count == 0)
    {
        core_munmap(*chunk);
        return nullptr;
    }
    chunk->used = offset;
    if (secret)
    {
        side_table::register_secret_range(base, base + chunk->bytes);
    }
    return segment_alloc(r, want, secret, out_seg_index);
}

auto segment_free(root_totals_t& r, std::size_t seg_index, std::size_t charged,
                  std::size_t canary) noexcept -> void
{
    large_seg_t& seg = g_segments[seg_index - 1];
    const bool wipe = side_table::is_secret_range(seg.base);
    if (wipe)
    {
        secure_zero(seg.base, charged);
    }
    else
    {
        debug_poison(seg.base, charged, canary);
    }
#if defined(MICRO_MEMORY_DEBUG)
    side_table::register_canary(seg.base, charged, wipe ? 0 : canary);
#endif
    seg.in_use = false;
    seg.next_free = r.large_free;
    r.large_free = &seg;
    chunk_t& chunk = *seg.chunk;
    ++chunk.empty_count;
    if (chunk.empty_count == chunk.slab_count)
    {
        large_seg_t** link = &r.large_free;
        while (*link != nullptr)
        {
            large_seg_t* s = *link;
            if (s->chunk == &chunk)
            {
                *link = s->next_free;
                s->active = false;
                s->in_use = false;
                s->next_free = nullptr;
            }
            else
            {
                link = &s->next_free;
            }
        }
        if (chunk.secret)
        {
            side_table::unregister_secret_range(chunk.data,
                                                static_cast<std::byte*>(chunk.data) + chunk.bytes);
        }
        release_chunk(chunk);
    }
}

auto dedicated_alloc(root_totals_t& r, std::size_t bytes, std::size_t alignment,
                     bool secret) noexcept -> chunk_t*
{
    const std::size_t page = page_size();
    const std::size_t align = alignment > alignof(std::max_align_t) ? alignment : page;
    if (bytes > std::numeric_limits<std::size_t>::max() - align ||
        bytes + align - 1 > std::numeric_limits<std::size_t>::max() - (page - 1))
    {
        return nullptr;
    }
    const std::size_t len = align_up(bytes + align - 1, page);
    if (len > r.root->config.max_rss_bytes - total_resident(r))
    {
        return nullptr;
    }
    chunk_t* chunk = alloc_chunk_slot();
    if (chunk == nullptr)
    {
        return nullptr;
    }
    void* base = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
    chunk->data = base;
    chunk->bytes = len;
    chunk->alignment = align;
    chunk->root_index = static_cast<std::size_t>(&r - g_roots);
    chunk->class_index = kGenericPool;
    chunk->secret = secret;
    chunk->active = true;
    chunk->origin = segment_origin_t::dedicated_mmap;
    r.bytes_mmap += len;
    ++r.chunks;
    update_peak(r);
    if (secret)
    {
        side_table::register_secret_range(base, static_cast<std::byte*>(base) + len);
    }
    return chunk;
}

auto invoke_handler(core_state_t& state, std::size_t want, std::size_t alignment, bool secret,
                    std::size_t& out_handler_index) noexcept -> std::expected<void*, memory_error_t>
{
    root_totals_t& r = g_roots[state.root_index];
    const auto handler = state.config.on_exhausted != nullptr ? state.config.on_exhausted
                                                              : &default_exhaustion_handler;
    const auto result = handler(want, alignment, budget_left(state));
    if (!result)
    {
        return std::unexpected(result.error());
    }
    segment_t seg = *result;
    if (seg.data == nullptr || seg.bytes == 0)
    {
        return std::unexpected(memory_error_t::exhausted);
    }
    if (seg.alignment != 0 && reinterpret_cast<std::uintptr_t>(seg.data) % seg.alignment != 0)
    {
        if (seg.release != nullptr)
        {
            seg.release(seg);
        }
        return std::unexpected(memory_error_t::alignment_unsupported);
    }
    // Handler-supplied heap segments are explicitly outside the root's mmap ceiling;
    // max_rss_bytes bounds mmap acquisition, while heap_bytes is reported separately.
    handler_record_t* rec = alloc_handler_slot();
    if (rec == nullptr)
    {
        if (seg.release != nullptr)
        {
            seg.release(seg);
        }
        return std::unexpected(memory_error_t::exhausted);
    }
    rec->ptr = seg.data;
    rec->bytes = seg.bytes;
    rec->alignment = alignment;
    rec->root_index = state.root_index;
    rec->secret = secret;
    side_table::register_handler_segment(seg.data, seg.bytes, seg.release);
    r.heap_bytes += seg.bytes;
    update_peak(r);
    out_handler_index = static_cast<std::size_t>(rec - g_handlers) + 1;
    return seg.data;
}

auto check_budgets(const core_state_t& state,
                   std::size_t estimate) noexcept -> std::expected<void, memory_error_t>
{
    for (const core_state_t* s = &state; s != nullptr; s = s->parent)
    {
        if (s->kind == core_owner_kind_t::scope && s->budget != 0 &&
            s->bytes_in_use + estimate > s->budget)
        {
            return std::unexpected(memory_error_t::out_of_scope_budget);
        }
    }
    for (const core_state_t* s = &state; s != nullptr; s = s->parent)
    {
        if (s->kind == core_owner_kind_t::region && s->budget != 0 &&
            s->bytes_in_use + estimate > s->budget)
        {
            return std::unexpected(memory_error_t::out_of_region_budget);
        }
    }
    return {};
}

auto estimate_charge(const root_totals_t& r, std::size_t bytes,
                     std::size_t alignment) noexcept -> std::size_t
{
    const std::size_t page = page_size();
    if (alignment > alignof(std::max_align_t))
    {
        return align_up(bytes + alignment - 1, page);
    }
    const memory_config_t& cfg = r.root->config;
    if (bytes <= cfg.medium_threshold)
    {
        const std::size_t idx = class_index_for(r, bytes);
        if (idx < r.class_count)
        {
            return r.classes[idx];
        }
        return align_up(bytes, page);
    }
    if (bytes <= cfg.large_pool_max)
    {
        return align_up(bytes, page);
    }
    return align_up(bytes, page);
}

auto acquire_bump_chunk(root_totals_t& r, std::size_t bytes) noexcept -> chunk_t*
{
    for (std::size_t i = 0; i < kPoolCount; ++i)
    {
        pool_t& pool = r.pools[i];
        if (pool.cached_chunks != nullptr)
        {
            chunk_t* chunk = pool.cached_chunks;
            pool.cached_chunks = chunk->next;
            chunk->next = nullptr;
            chunk->cached = false;
            r.cached_bytes -= chunk->bytes;
            chunk->class_index = kGenericPool;
            return chunk;
        }
    }
    const memory_config_t& cfg = r.root->config;
    std::size_t size =
        std::max(cfg.chunk_bytes, align_up(bytes + alignof(std::max_align_t), page_size()));
    if (size > cfg.max_rss_bytes - total_resident(r))
    {
        return nullptr;
    }
    chunk_t* chunk = core_mmap(size, static_cast<std::size_t>(&r - g_roots));
    if (chunk != nullptr)
    {
        chunk->class_index = kGenericPool;
    }
    return chunk;
}

} // namespace

auto core_thread_token() noexcept -> std::size_t
{
    thread_local std::size_t token = 0;
    if (token == 0)
    {
        static std::atomic<std::size_t> counter{0};
        token = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    return token;
}

auto core_init(core_state_t& state, const memory_config_t& cfg, const void* id,
               std::string_view name, std::size_t budget, core_owner_kind_t kind,
               core_state_t* parent) noexcept -> bool
{
    guard_t guard(g_core_lock);
    std::size_t ri = kMaxRoots;
    if (kind == core_owner_kind_t::root)
    {
        for (std::size_t i = 0; i < kMaxRoots; ++i)
        {
            if (!g_roots[i].used)
            {
                ri = i;
                break;
            }
        }
        if (ri == kMaxRoots)
        {
            return false;
        }
        const auto& classes = cfg.size_classes.empty() ? default_size_classes() : cfg.size_classes;
        const std::size_t max_align = alignof(std::max_align_t);
        if (cfg.chunk_bytes == 0 || cfg.chunk_bytes < cfg.large_pool_max ||
            cfg.small_threshold == 0 || cfg.small_threshold >= cfg.medium_threshold ||
            cfg.medium_threshold > cfg.large_pool_max || cfg.slabs_per_class == 0 ||
            cfg.thread_cache_cap == 0 || cfg.growth_factor == 0 ||
            cfg.max_rss_bytes < cfg.chunk_bytes || classes.empty() || classes.size() > kMaxClasses)
        {
            return false;
        }
        if (classes[0] < max_align || classes[0] < 16)
        {
            return false;
        }
        for (std::size_t i = 0; i < classes.size(); ++i)
        {
            if (classes[i] == 0 || (classes[i] & (classes[i] - 1)) != 0 ||
                (i != 0 && classes[i] != classes[i - 1] * 2))
            {
                return false;
            }
        }
        root_totals_t& r = g_roots[ri];
        const std::size_t generation = r.generation + 1;
        r = root_totals_t{};
        r.generation = generation;
        r.used = true;
        r.root = &state;
        r.next_chunk_bytes = cfg.chunk_bytes;
        r.class_count = classes.size();
        for (std::size_t i = 0; i < classes.size(); ++i)
        {
            r.classes[i] = classes[i];
        }
        std::size_t next = r.classes[r.class_count - 1];
        while (next < cfg.medium_threshold && r.class_count < kMaxClasses)
        {
            next *= 2;
            r.classes[r.class_count++] = next;
        }
        for (std::size_t c = 0; c < r.class_count; ++c)
        {
            for (std::size_t v = 0; v < 2; ++v)
            {
                pool_t& pool = pool_at(r, c, v != 0);
                pool.class_bytes = r.classes[c];
                pool.base_alignment = max_align;
                pool.secret = v != 0;
                pool.initialized = true;
            }
        }
        r.pools[kGenericPool].base_alignment = max_align;
        r.pools[kGenericPool].initialized = true;
        state = core_state_t{};
        state.root = &state;
        state.root_index = ri;
        state.root_generation = generation;
        state.kind = core_owner_kind_t::root;
        state.config = cfg;
        const std::size_t n = std::min(name.size(), sizeof(state.name) - 1);
        if (n != 0)
        {
            std::memcpy(state.name, name.data(), n);
        }
        state.name[n] = '\0';
    }
    else
    {
        if (parent == nullptr || !parent->initialized)
        {
            return false;
        }
        ri = parent->root_index;
        state = core_state_t{};
        state.parent = parent;
        state.root = parent->root;
        state.root_index = ri;
        state.root_generation = parent->root_generation;
        state.config = parent->config;
        state.budget = budget;
        state.kind = kind;
        if (kind == core_owner_kind_t::region)
        {
            const std::size_t n = std::min(name.size(), sizeof(state.name) - 1);
            std::memcpy(state.name, name.data(), n);
            state.name[n] = '\0';
        }
        else
        {
            std::memcpy(state.name, parent->name, sizeof(state.name));
        }
        state.scope_depth = parent->scope_depth + (kind == core_owner_kind_t::scope ? 1 : 0);
        state.parent_epoch = parent->epoch;
        state.closed = parent->closed;
        if (kind != core_owner_kind_t::region)
        {
            ++g_roots[ri].live_children;
        }
    }
    state.id = id;
    state.epoch = side_table::next_epoch();
    state.initialized = true;
    side_table::register_resource(id, core_thread_token());
    return true;
}

auto core_rebind(core_state_t& state, const void* new_id) noexcept -> void
{
    guard_t guard(g_core_lock);
    const void* old_id = state.id;
    side_table::unregister_resource(old_id);
    state.id = new_id;
    side_table::register_resource(new_id, core_thread_token());
    for (std::size_t i = 0; i < kMaxRecords; ++i)
    {
        if (g_records[i].ptr != 0 && g_records[i].owner == old_id)
        {
            g_records[i].owner = new_id;
        }
    }
}

auto core_unregister(core_state_t& state) noexcept -> void
{
    guard_t guard(g_core_lock);
    if (!state.initialized)
    {
        return;
    }
    side_table::unregister_resource(state.id);
    if (state.kind != core_owner_kind_t::root && state.kind != core_owner_kind_t::region)
    {
        root_totals_t& r = g_roots[state.root_index];
        if (r.live_children != 0)
        {
            --r.live_children;
        }
    }
    state.initialized = false;
}

auto core_allocate(core_state_t& state, std::size_t bytes, std::size_t alignment,
                   bool secret) noexcept -> std::expected<void*, memory_error_t>
{
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        bytes > std::numeric_limits<std::size_t>::max() - alignment)
    {
        return std::unexpected(memory_error_t::alignment_unsupported);
    }
#if defined(MICRO_MEMORY_DEBUG)
    if ((state.kind == core_owner_kind_t::thread || state.kind == core_owner_kind_t::scope) &&
        !side_table::check_thread_token(state.id))
    {
        std::abort();
    }
#endif
    guard_t guard(g_core_lock);
    if (state.closed || state.root->closed)
    {
        return std::unexpected(memory_error_t::shut_down);
    }
    root_totals_t& r = g_roots[state.root_index];
    const std::size_t estimate = estimate_charge(r, bytes, alignment);
    const auto budget_check = check_budgets(state, estimate);
    if (!budget_check)
    {
        return std::unexpected(budget_check.error());
    }

    const std::size_t page = page_size();
    const std::size_t max_align = alignof(std::max_align_t);
    const memory_config_t& cfg = r.root->config;
    alloc_record_t rec{};
    rec.owner = state.id;
    rec.owner_kind = state.kind;
    rec.root_index = state.root_index;
    rec.requested = bytes;
    rec.alignment = alignment;
    rec.epoch = state.epoch;
    rec.canary = (state.epoch * 0x9E3779B97F4A7C15ULL + bytes * 0xBF58476D1CE4E5B9ULL) & 0xFFu;
    rec.secret = secret;

    void* ptr = nullptr;
    chunk_t* acquired_bump = nullptr;
    std::size_t bump_mmap_before = r.bytes_mmap;
    if (secret && bytes <= cfg.medium_threshold && alignment <= max_align)
    {
        const std::size_t idx = class_index_for(r, bytes);
        if (idx < r.class_count)
        {
            std::size_t slab_index = 0;
            ptr = slab_alloc(r, idx, true, slab_index);
            if (ptr != nullptr)
            {
                rec.path = path_t::slab;
                rec.slab_index = slab_index;
                rec.charged = r.classes[idx];
            }
        }
    }
    else if (state.kind == core_owner_kind_t::scope && !secret && alignment <= max_align &&
             bytes <= cfg.chunk_bytes)
    {
        if (state.bump_chunk == nullptr ||
            static_cast<std::size_t>(state.bump_end - state.bump_cur) < bytes + max_align - 1)
        {
            bump_mmap_before = r.bytes_mmap;
            chunk_t* chunk = acquire_bump_chunk(r, bytes);
            if (chunk != nullptr)
            {
                chunk->next = state.bump_chunk;
                state.bump_chunk = chunk;
                acquired_bump = chunk;
                state.bump_cur = reinterpret_cast<std::byte*>(
                    align_up(reinterpret_cast<std::uintptr_t>(chunk->data), max_align));
                state.bump_end = static_cast<std::byte*>(chunk->data) + chunk->bytes;
            }
        }
        if (state.bump_chunk != nullptr)
        {
            ptr = reinterpret_cast<void*>(
                align_up(reinterpret_cast<std::uintptr_t>(state.bump_cur), max_align));
            const std::size_t span = bytes == 0 ? 1 : bytes;
            auto* next = static_cast<std::byte*>(ptr) + span;
            if (next <= state.bump_end)
            {
                state.bump_cur = next;
                rec.path = path_t::bump;
                rec.charged = span;
            }
            else
            {
                ptr = nullptr;
            }
        }
    }
    else if (!secret && bytes <= cfg.medium_threshold && alignment <= max_align)
    {
        const std::size_t idx = class_index_for(r, bytes);
        if (idx < r.class_count)
        {
            std::size_t slab_index = 0;
            ptr = slab_alloc(r, idx, false, slab_index);
            if (ptr != nullptr)
            {
                rec.path = path_t::slab;
                rec.slab_index = slab_index;
                rec.charged = r.classes[idx];
            }
        }
    }
    else if (alignment <= max_align && bytes > cfg.medium_threshold && bytes <= cfg.large_pool_max)
    {
        const std::size_t want = align_up(bytes, page);
        std::size_t seg_index = 0;
        large_seg_t* seg = segment_alloc(r, want, secret, seg_index);
        if (seg != nullptr)
        {
            ptr = seg->base;
            rec.path = path_t::large;
            rec.seg_index = seg_index;
            rec.charged = seg->bytes;
        }
    }

    if (ptr == nullptr)
    {
        chunk_t* chunk = dedicated_alloc(r, bytes, alignment, secret);
        if (chunk != nullptr)
        {
            const std::size_t align = alignment > max_align ? alignment : max_align;
            ptr = reinterpret_cast<void*>(
                align_up(reinterpret_cast<std::uintptr_t>(chunk->data), align));
            rec.path = path_t::huge;
            rec.chunk_index = static_cast<std::size_t>(chunk - g_chunks) + 1;
            rec.charged = chunk->bytes;
        }
        else
        {
            std::size_t handler_index = 0;
            auto hr = invoke_handler(state, bytes, alignment, secret, handler_index);
            if (!hr)
            {
                if (acquired_bump != nullptr)
                {
                    state.bump_chunk = acquired_bump->next;
                    state.bump_cur = nullptr;
                    state.bump_end = nullptr;
                    if (r.bytes_mmap != bump_mmap_before)
                    {
                        core_munmap(*acquired_bump);
                    }
                    else
                    {
                        release_chunk(*acquired_bump);
                    }
                }
                return std::unexpected(hr.error());
            }
            ptr = *hr;
            rec.path = path_t::handler;
            rec.charged = g_handlers[handler_index - 1].bytes;
            rec.secret = g_handlers[handler_index - 1].secret;
            rec.ptr = reinterpret_cast<std::uintptr_t>(ptr);
            if (state.kind == core_owner_kind_t::scope && rec.secret && rec.path == path_t::slab)
            {
                rec.next_secret = state.secret_head;
                state.secret_bytes += rec.charged;
            }
            const std::size_t inserted = insert_record(rec);
            if (inserted == kMaxRecords)
            {
                g_handlers[handler_index - 1] = handler_record_t{};
                r.heap_bytes -= rec.charged;
                segment_t seg{ptr, rec.charged, rec.alignment, segment_origin_t::handler_supplied,
                              &side_table::release_handler_segment};
                side_table::release_handler_segment(seg);
                return std::unexpected(memory_error_t::exhausted);
            }
            if (state.kind == core_owner_kind_t::scope && rec.secret && rec.path == path_t::slab)
            {
                state.secret_head = inserted + 1;
            }
            side_table::register_allocation(state.id, ptr, rec.requested, rec.alignment, rec.secret,
                                            rec.epoch, rec.canary);
            update_charge(&state, 0, true, true);
            return ptr;
        }
    }

    rec.ptr = reinterpret_cast<std::uintptr_t>(ptr);
    const std::size_t prev_secret_head = state.secret_head;
    const std::size_t prev_secret_bytes = state.secret_bytes;
    const bool track_secret =
        state.kind == core_owner_kind_t::scope && rec.secret && rec.path == path_t::slab;
    if (track_secret)
    {
        rec.next_secret = state.secret_head;
        state.secret_bytes += rec.charged;
    }
    const std::size_t inserted = insert_record(rec);
    if (inserted == kMaxRecords)
    {
        state.secret_head = prev_secret_head;
        state.secret_bytes = prev_secret_bytes;
        switch (rec.path)
        {
        case path_t::slab:
            slab_free(r, rec.slab_index, ptr, rec.charged, rec.canary);
            break;
        case path_t::large:
            segment_free(r, rec.seg_index, rec.charged, rec.canary);
            break;
        case path_t::huge:
        {
            chunk_t& chunk = g_chunks[rec.chunk_index - 1];
            if (secret)
            {
                secure_zero(ptr, rec.charged);
            }
            core_munmap(chunk);
            break;
        }
        case path_t::bump:
            state.bump_cur = static_cast<std::byte*>(ptr);
            if (acquired_bump != nullptr)
            {
                state.bump_chunk = acquired_bump->next;
                state.bump_cur = nullptr;
                state.bump_end = nullptr;
                if (r.bytes_mmap != bump_mmap_before)
                {
                    core_munmap(*acquired_bump);
                }
                else
                {
                    release_chunk(*acquired_bump);
                }
            }
            break;
        case path_t::handler:
            break;
        }
        return std::unexpected(memory_error_t::exhausted);
    }
    if (track_secret)
    {
        state.secret_head = inserted + 1;
    }
    side_table::register_allocation(state.id, ptr, rec.requested, rec.alignment, rec.secret,
                                    rec.epoch, rec.canary);
    update_charge(&state, rec.charged, true, true);
    return ptr;
}

auto core_deallocate(core_state_t& state, void* ptr, std::size_t bytes,
                     std::size_t alignment) noexcept -> std::expected<void, memory_error_t>
{
    (void)bytes;
    (void)alignment;
    if (ptr == nullptr)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
#if defined(MICRO_MEMORY_DEBUG)
    if ((state.kind == core_owner_kind_t::thread || state.kind == core_owner_kind_t::scope) &&
        !side_table::check_thread_token(state.id))
    {
        std::abort();
    }
#endif
    guard_t guard(g_core_lock);
    const std::size_t idx = find_record(reinterpret_cast<std::uintptr_t>(ptr));
    if (idx == kMaxRecords)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    const alloc_record_t rec = g_records[idx];
    if (rec.owner != state.id)
    {
        if (rec.root_index == state.root_index && rec.owner_kind == core_owner_kind_t::scope)
        {
            return std::unexpected(memory_error_t::scope_violation);
        }
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    if (rec.epoch != 0 && rec.epoch != state.epoch && state.kind == core_owner_kind_t::scope)
    {
        return std::unexpected(memory_error_t::foreign_pointer);
    }
    root_totals_t& r = g_roots[state.root_index];
    if (state.kind == core_owner_kind_t::scope && rec.secret && rec.path == path_t::slab &&
        rec.epoch == state.epoch)
    {
        std::size_t* link = &state.secret_head;
        while (*link != 0)
        {
            const std::size_t cur = *link;
            if (cur == idx + 1)
            {
                *link = g_records[cur - 1].next_secret;
                state.secret_bytes -= rec.charged;
                break;
            }
            link = &g_records[cur - 1].next_secret;
        }
    }
    side_table::unregister_allocation(state.id, ptr);
    switch (rec.path)
    {
    case path_t::slab:
        slab_free(r, rec.slab_index, ptr, rec.charged, rec.canary);
        break;
    case path_t::large:
        segment_free(r, rec.seg_index, rec.charged, rec.canary);
        break;
    case path_t::huge:
    {
        chunk_t& chunk = g_chunks[rec.chunk_index - 1];
        const bool wipe = chunk.secret || side_table::is_secret_range(ptr);
        if (wipe)
        {
            secure_zero(ptr, rec.charged);
        }
        else
        {
            debug_poison(ptr, rec.charged, rec.canary);
        }
#if defined(MICRO_MEMORY_DEBUG)
        side_table::register_canary(ptr, rec.charged, wipe ? 0 : rec.canary);
#endif
        if (chunk.secret)
        {
            side_table::unregister_secret_range(chunk.data,
                                                static_cast<std::byte*>(chunk.data) + chunk.bytes);
        }
        core_munmap(chunk);
        break;
    }
    case path_t::bump:
        debug_poison(ptr, rec.charged, rec.canary);
#if defined(MICRO_MEMORY_DEBUG)
        side_table::register_canary(ptr, rec.charged, rec.canary);
#endif
        break;
    case path_t::handler:
        break;
    }

    if (rec.path == path_t::handler)
    {
        segment_t seg{ptr, rec.charged, rec.alignment, segment_origin_t::handler_supplied,
                      &side_table::release_handler_segment};
        bool found = false;
        for (std::size_t i = 0; i < kMaxHandlers; ++i)
        {
            if (g_handlers[i].ptr == ptr)
            {
                found = g_handlers[i].secret;
                g_handlers[i] = handler_record_t{};
                r.heap_bytes -= seg.bytes;
                break;
            }
        }
        if (found)
        {
            secure_zero(ptr, seg.bytes);
        }
        side_table::release_handler_segment(seg);
        update_charge(&state, 0, false, true);
    }
    else
    {
        update_charge(&state, rec.charged, false, true);
    }
    erase_record(idx);
    return {};
}

auto core_scope_reset(core_state_t& state) noexcept -> std::expected<void, memory_error_t>
{
    if (state.kind != core_owner_kind_t::scope)
    {
        return std::unexpected(memory_error_t::invalid_config);
    }
#if defined(MICRO_MEMORY_DEBUG)
    if ((state.kind == core_owner_kind_t::thread || state.kind == core_owner_kind_t::scope) &&
        !side_table::check_thread_token(state.id))
    {
        std::abort();
    }
#endif
    guard_t guard(g_core_lock);
    root_totals_t& r = g_roots[state.root_index];
    const std::size_t secret_bytes = state.secret_bytes;
    constexpr std::size_t kMaxScratch = sizeof(g_secret_scratch) / sizeof(g_secret_scratch[0]);
    std::size_t count = 0;
    std::size_t next = state.secret_head;
    while (next != 0 && next <= kMaxRecords && count < kMaxScratch)
    {
        g_secret_scratch[count++] = g_records[next - 1];
        next = g_records[next - 1].next_secret;
    }
    state.secret_head = 0;
    state.secret_bytes = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const alloc_record_t& rec = g_secret_scratch[i];
        side_table::unregister_allocation(state.id, reinterpret_cast<void*>(rec.ptr));
        slab_free(r, rec.slab_index, reinterpret_cast<void*>(rec.ptr), rec.charged, rec.canary);
        update_charge(state.parent, rec.charged, false, false);
        const std::size_t slot = find_record(rec.ptr);
        if (slot < kMaxRecords)
        {
            erase_record(slot);
        }
    }
    const std::size_t bump_bytes = state.bytes_in_use - secret_bytes;
    if (bump_bytes != 0)
    {
        update_charge(state.parent, bump_bytes, false, false);
    }
    state.bytes_in_use = 0;
    chunk_t* chunk = state.bump_chunk;
    state.bump_chunk = nullptr;
    state.bump_cur = nullptr;
    state.bump_end = nullptr;
    while (chunk != nullptr)
    {
        chunk_t* next_chunk = chunk->next;
        chunk->next = nullptr;
        release_chunk(*chunk);
        chunk = next_chunk;
    }
    state.epoch = side_table::next_epoch();
    return {};
}

auto core_stats(const core_state_t& state) noexcept -> memory_stats_t
{
    guard_t guard(g_core_lock);
    const root_totals_t& r = g_roots[state.root_index];
    memory_stats_t out{};
    const std::size_t resident = total_resident(r);
    out.bytes_in_use = state.kind == core_owner_kind_t::root ? r.in_use : state.bytes_in_use;
    out.bytes_cached = r.bytes_mmap >= r.in_use ? r.bytes_mmap - r.in_use : 0;
    out.bytes_mmap = r.bytes_mmap;
    out.heap_bytes = r.heap_bytes;
    out.total_resident = resident;
    out.peak_resident = r.peak_resident > resident ? r.peak_resident : resident;
    out.chunks = r.chunks;
    out.slabs = r.slabs;
    out.allocations = state.kind == core_owner_kind_t::root ? r.allocations : state.allocations;
    out.deallocations =
        state.kind == core_owner_kind_t::root ? r.deallocations : state.deallocations;
    std::memcpy(out.region_name, state.name, sizeof(out.region_name));
    out.region_name[sizeof(out.region_name) - 1] = '\0';
    out.scope_depth = state.scope_depth;
    return out;
}

auto core_close(core_state_t& state) noexcept -> void
{
    guard_t guard(g_core_lock);
    state.closed = true;
    if (state.kind == core_owner_kind_t::root)
    {
        state.root->closed = true;
    }
}

auto core_shutdown(core_state_t& state) noexcept -> void
{
    if (state.kind != core_owner_kind_t::root)
    {
        return;
    }
    guard_t guard(g_core_lock);
    root_totals_t& r = g_roots[state.root_index];
#if defined(MICRO_MEMORY_DEBUG)
    if (r.live_children != 0)
    {
        std::abort();
    }
#endif
    for (std::size_t i = 0; i < kPoolCount; ++i)
    {
        pool_t& pool = r.pools[i];
        chunk_t* chunk = pool.cached_chunks;
        pool.cached_chunks = nullptr;
        while (chunk != nullptr)
        {
            chunk_t* next = chunk->next;
            chunk->next = nullptr;
            core_munmap(*chunk);
            chunk = next;
        }
    }
    for (std::size_t i = 0; i < kMaxChunks; ++i)
    {
        if (g_chunks[i].active && g_chunks[i].root_index == state.root_index)
        {
            if (g_chunks[i].secret)
            {
                side_table::unregister_secret_range(g_chunks[i].data,
                                                    static_cast<std::byte*>(g_chunks[i].data) +
                                                        g_chunks[i].bytes);
            }
            core_munmap(g_chunks[i]);
        }
    }
    for (std::size_t i = 0; i < kMaxHandlers; ++i)
    {
        if (g_handlers[i].ptr != nullptr && g_handlers[i].root_index == state.root_index)
        {
            segment_t seg{g_handlers[i].ptr, g_handlers[i].bytes, g_handlers[i].alignment,
                          segment_origin_t::handler_supplied, &side_table::release_handler_segment};
            g_handlers[i] = handler_record_t{};
            r.heap_bytes -= seg.bytes;
            side_table::release_handler_segment(seg);
        }
    }
    for (std::size_t i = 0; i < kMaxRecords; ++i)
    {
        if (g_records[i].ptr != 0 && g_records[i].root_index == state.root_index)
        {
            g_records[i] = alloc_record_t{};
        }
    }
    for (std::size_t i = 0; i < kMaxSegments; ++i)
    {
        if (g_segments[i].active && g_segments[i].chunk != nullptr &&
            g_segments[i].chunk->root_index == state.root_index)
        {
            g_segments[i] = large_seg_t{};
        }
    }
    for (std::size_t i = 0; i < kMaxSlabs; ++i)
    {
        if (g_slabs[i].active && g_slabs[i].chunk != nullptr &&
            g_slabs[i].chunk->root_index == state.root_index)
        {
            g_slabs[i] = slab_t{};
        }
    }
    r.large_free = nullptr;
    g_secret_slot_count = 0;
    r.in_use = 0;
    r.heap_bytes = 0;
    r.cached_bytes = 0;
    r.peak_resident = 0;
    r.chunks = 0;
    r.slabs = 0;
    r.allocations = 0;
    r.deallocations = 0;
    r.live_children = 0;
    r.next_chunk_bytes = 0;
    r.class_count = 0;
    for (std::size_t i = 0; i < kPoolCount; ++i)
    {
        r.pools[i] = pool_t{};
    }
    const std::size_t generation = r.generation;
    r = root_totals_t{};
    r.generation = generation;
    r.root = &state;
    state.closed = true;
    state.bytes_in_use = 0;
    state.allocations = 0;
    state.deallocations = 0;
    side_table::unregister_resource(state.id);
}

auto core_set_budget(core_state_t& state, std::size_t bytes) noexcept -> void
{
    guard_t guard(g_core_lock);
    state.budget = bytes;
}

auto core_check_reconciliation(const core_state_t& state) noexcept -> bool
{
    guard_t guard(g_core_lock);
    const root_totals_t& r = g_roots[state.root_index];
    return r.in_use <= r.bytes_mmap && r.in_use + (r.bytes_mmap - r.in_use) == r.bytes_mmap &&
           total_resident(r) == r.bytes_mmap + r.heap_bytes;
}

auto core_is_equal(const core_state_t& lhs, const core_state_t& rhs) noexcept -> bool
{
    return lhs.id != nullptr && lhs.id == rhs.id;
}

auto core_check_parent_epoch(const core_state_t& state) noexcept -> bool
{
    if (state.parent == nullptr || !state.parent->initialized)
    {
        return false;
    }
    return state.parent_epoch == state.parent->epoch;
}

auto core_mmap(std::size_t bytes, std::size_t root_index) noexcept -> chunk_t*
{
    if (root_index >= kMaxRoots || bytes == 0)
    {
        return nullptr;
    }
    const std::size_t page = page_size();
    if (bytes > std::numeric_limits<std::size_t>::max() - (page - 1))
    {
        return nullptr;
    }
    const std::size_t len = align_up(bytes, page);
    chunk_t* chunk = alloc_chunk_slot();
    if (chunk == nullptr)
    {
        return nullptr;
    }
    void* base = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return nullptr;
    }
    *chunk = chunk_t{};
    chunk->data = base;
    chunk->bytes = len;
    chunk->alignment = page_size();
    chunk->root_index = root_index;
    chunk->active = true;
    chunk->origin = segment_origin_t::root_chunk;
    root_totals_t& r = g_roots[root_index];
    r.bytes_mmap += len;
    ++r.chunks;
    update_peak(r);
    return chunk;
}

auto core_munmap(chunk_t& chunk) noexcept -> void
{
    if (!chunk.active || chunk.data == nullptr)
    {
        return;
    }
    root_totals_t& r = g_roots[chunk.root_index];
    if (chunk.secret)
    {
        side_table::unregister_secret_range(chunk.data,
                                            static_cast<std::byte*>(chunk.data) + chunk.bytes);
    }
    ::munmap(chunk.data, chunk.bytes);
    r.bytes_mmap -= chunk.bytes;
    --r.chunks;
    chunk = chunk_t{};
}

auto core_large_pool_alloc(core_state_t& state, std::size_t bytes,
                           std::size_t alignment) noexcept -> void*
{
    if (alignment > alignof(std::max_align_t) || bytes <= state.config.medium_threshold ||
        bytes > state.config.large_pool_max)
    {
        return nullptr;
    }
    guard_t guard(g_core_lock);
    std::size_t seg_index = 0;
    large_seg_t* seg =
        segment_alloc(g_roots[state.root_index], align_up(bytes, page_size()), false, seg_index);
    return seg != nullptr ? seg->base : nullptr;
}

auto core_large_pool_free(core_state_t& state, void* ptr) noexcept -> bool
{
    guard_t guard(g_core_lock);
    root_totals_t& r = g_roots[state.root_index];
    for (std::size_t i = 0; i < kMaxSegments; ++i)
    {
        large_seg_t& seg = g_segments[i];
        if (seg.active && seg.in_use && seg.base == ptr && seg.chunk != nullptr &&
            seg.chunk->root_index == state.root_index)
        {
            segment_free(r, i + 1, seg.bytes, 0);
            return true;
        }
    }
    return false;
}

auto core_register_secret_range(const core_state_t& state, const void* begin,
                                const void* end) noexcept -> void
{
    (void)state;
    side_table::register_secret_range(begin, end);
}

auto core_unregister_secret_range(const core_state_t& state, const void* begin,
                                  const void* end) noexcept -> void
{
    (void)state;
    side_table::unregister_secret_range(begin, end);
}

auto core_is_secret_address(const core_state_t& state, const void* ptr) noexcept -> bool
{
    (void)state;
    return side_table::is_secret_range(ptr);
}

} // namespace micro::memory::detail
