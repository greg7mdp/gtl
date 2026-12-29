#ifndef gtl_memoize_slots_hpp_
#define gtl_memoize_slots_hpp_

// ---------------------------------------------------------------------------
// Copyright (c) 2026, Gregory Popovitch - greg7mdp@gmail.com
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
// ---------------------------------------------------------------------------

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <gtl/memoize.hpp>      // pack, this_pack_helper
#include <gtl/phmap_utils.hpp>  // gtl::Hash, gtl::phmap_mix
#include <mutex>
#include <optional>
#include <tuple>
#include <type_traits>
#include <vector>

namespace gtl {

// ------------------------------------------------------------------------------
// Given a callable object (often a function), this class provides a new
// callable which either invokes the original one, caching the returned value,
// or returns the cached returned value if the arguments match a previous call.
// Of course this should be used only for pure functions without side effects.
//
// if a mutex (such as std::mutex) is provided, this callable object can be
// used safely from multiple threads without any additional locking.
//
// This version keeps up to max_size unique results, evicting the least
// recently used one, like mt_memoize_lru. It differs from mt_memoize_lru in
// its within-shard storage: entries live in preallocated slots chained by
// indices instead of std::list nodes plus a flat hash map. The cache itself
// therefore allocates nothing on a miss (copying a key or a result may still
// allocate, depending on their types), and evicting an entry does not need to
// hash its key again. This matters when misses are frequent and the memoized
// function is cheap.
//
// Sharding, per-shard capacity, LRU discipline, key equality (elementwise ==,
// so -0.0/+0.0 collide, and a key containing NaN never matches so it is not
// cached at all) and locking (exclusive, held
// across the whole lookup, compute included) mirror mt_memoize_lru, so both
// classes observe the same hits and misses on the same call stream (see
// tests/misc/memoize_slots_test.cpp).
//
// the size_t N parameter configures the number of submaps as a power of 2, so
// N=6 create 64 submaps. Each submap has its own mutex to reduce contention
// in a heavily multithreaded context.
//
// The cache capacity is fixed at construction, and all the slots are allocated
// upfront. key_type and result_type must be default constructible and copy
// assignable. Unlike mt_memoize_lru, this class can't be copied or moved.
//
// the memoized function is called under the shard lock, as in mt_memoize_lru:
// do not use it for recursive functions.
//
// when the memoized function is used from a single thread, use the
// gtl::NullMutex so we don't incur any locking cost.
//
// see example: examples/memoize/mt_memoize_lru_slots_bench.cpp
// ------------------------------------------------------------------------------
template<class F, size_t N = 6, class Mutex = std::mutex, class = this_pack_helper<F>>
class mt_memoize_lru_slots;

template<class F, size_t N, class Mutex, class... Args>
class mt_memoize_lru_slots<F, N, Mutex, pack<Args...>> {
public:
    using key_type    = std::tuple<std::decay_t<Args>...>;
    using result_type = decltype(std::declval<F>()(std::declval<Args>()...));

    static constexpr size_t num_submaps = size_t{1} << N;

    mt_memoize_lru_slots(F&& f, size_t max_size = 65536)
        : _f(std::move(f)) {
        init(max_size);
    }

    mt_memoize_lru_slots(F& f, size_t max_size = 65536)
        : _f(f) {
        init(max_size);
    }

    mt_memoize_lru_slots(const mt_memoize_lru_slots&)            = delete;
    mt_memoize_lru_slots& operator=(const mt_memoize_lru_slots&) = delete;

    std::optional<result_type> contains(Args... args) {
        const key_type key(args...);
        const size_t   h = mix_hash(key);
        shard&         sh = _shards[shard_index(h)];
        if (sh.slots.empty())
            return {};
        std::lock_guard<Mutex> lock(sh.mu);
        const uint32_t b = static_cast<uint32_t>(h) & sh.bucket_mask;
        for (uint32_t i = sh.buckets[b]; i != nil; i = sh.slots[i].hash_next) {
            if (sh.slots[i].key == key)
                return { sh.slots[i].value };
        }
        return {};
    }

    result_type operator()(Args... args) {
        const key_type key(args...);
        // A key that is not equal to itself (e.g. one containing NaN) can never
        // be found, so don't let it take a slot and evict a useful entry. This
        // also matches mt_memoize_lru, which does not cache such keys either.
        if constexpr (priv::has_floating_point_v<key_type>) {
            if (!(key == key))
                return _f(args...);
        }
        const size_t   h = mix_hash(key);
        shard&         sh = _shards[shard_index(h)];
        if (sh.slots.empty())
            return _f(args...);   // zero capacity (asserts in debug builds): always recompute
        std::lock_guard<Mutex> lock(sh.mu);
        const uint32_t b = static_cast<uint32_t>(h) & sh.bucket_mask;
        for (uint32_t i = sh.buckets[b]; i != nil; i = sh.slots[i].hash_next) {
            if (sh.slots[i].key == key) {
                if (i != sh.lru_head) {   // hit: move to front (LRU)
                    lru_unlink(sh, i);
                    lru_push_front(sh, i);
                }
                return sh.slots[i].value;
            }
        }
        result_type res = _f(args...);   // miss: compute under the lock, as mt_memoize_lru does
        uint32_t    i;
        if (sh.free_slots.empty()) {
            // full: evict the least recently used entry first, then reuse its
            // slot. Equivalent to mt_memoize_lru pushing the new entry then
            // popping the tail when the size exceeds the capacity.
            i = sh.lru_tail;
            lru_unlink(sh, i);
            hash_unlink(sh, i);
            --sh.size;
        } else {
            i = sh.free_slots.back();
            sh.free_slots.pop_back();
        }
        slot&      s = sh.slots[i];
        slot_guard guard{ sh, i };   // the two assignments below may throw
        s.key       = key;
        s.value     = res;
        guard.armed = false;
        s.bucket    = b;
        s.hash_next = sh.buckets[b];
        sh.buckets[b] = i;
        lru_push_front(sh, i);
        ++sh.size;
        return res;
    }

    void clear() {
        for (shard& sh : _shards) {
            std::lock_guard<Mutex> lock(sh.mu);
            // release the resources held by the cached keys and values
            for (uint32_t i = sh.lru_head; i != nil; i = sh.slots[i].lru_next) {
                sh.slots[i].key   = key_type();
                sh.slots[i].value = result_type();
            }
            std::fill(sh.buckets.begin(), sh.buckets.end(), nil);
            sh.free_slots.resize(sh.slots.size());
            for (uint32_t i = 0; i < sh.slots.size(); ++i)
                sh.free_slots[i] = static_cast<uint32_t>(sh.slots.size()) - 1 - i;
            sh.lru_head = sh.lru_tail = nil;
            sh.size = 0;
        }
    }

    size_t size() const {
        size_t n = 0;
        for (const shard& sh : _shards) {
            std::lock_guard<Mutex> lock(sh.mu);
            n += sh.size;
        }
        return n;
    }

private:
    static constexpr uint32_t nil = 0xFFFFFFFFU;

    struct slot {
        key_type    key;
        result_type value;
        uint32_t    hash_next;   // next slot in the bucket chain, nil at end
        uint32_t    lru_prev;
        uint32_t    lru_next;
        uint32_t    bucket;      // bucket this slot is chained in
    };

    struct shard {
        mutable Mutex       mu;
        std::vector<uint32_t> buckets;      // bucket heads, nil = empty
        std::vector<slot>     slots;         // capacity slots
        std::vector<uint32_t> free_slots;    // stack of unused slot indices
        uint32_t              lru_head = nil;
        uint32_t              lru_tail = nil;
        uint32_t              size = 0;
        uint32_t              bucket_mask = 0;
    };

    // returns an unlinked slot to the free list if filling it throws, so that
    // it can't be lost (free_slots has room for all the slots: no reallocation)
    struct slot_guard {
        shard&   sh;
        uint32_t i;
        bool     armed = true;

        ~slot_guard() {
            if (armed)
                sh.free_slots.push_back(i);
        }
    };

    std::array<shard, num_submaps> _shards;
    F                              _f;

    static_assert(std::is_default_constructible_v<key_type> &&
                  std::is_default_constructible_v<result_type>,
                  "mt_memoize_lru_slots requires default-constructible key and result types");

    static size_t mix_hash(const key_type& key) {
        // same hash mt_memoize_lru shards on: parallel_hash_set::hash() applies
        // phmap_mix to the raw hasher output, and subidx() folds bits 8..31.
        return gtl::phmap_mix<sizeof(size_t)>()(gtl::Hash<key_type>{}(key));
    }

    static constexpr size_t shard_index(size_t h) {
        return ((h >> 8) ^ (h >> 16) ^ (h >> 24)) & (num_submaps - 1);
    }

    void init(size_t max_size) {
        // same per-submap capacity rule as mt_memoize_lru::set_cache_size
        const size_t cap = (max_size / num_submaps > 0) ? (max_size / num_submaps)
                                                        : (max_size > 0 ? 1 : 0);
        assert(cap > 0);
        if (cap == 0)
            return;   // release builds: shards stay empty, nothing is ever stored
        for (shard& sh : _shards) {
            size_t bucket_count = 8;
            while (bucket_count < 2 * cap)
                bucket_count <<= 1;
            sh.bucket_mask = static_cast<uint32_t>(bucket_count - 1);
            sh.buckets.assign(bucket_count, nil);
            sh.slots.resize(cap);
            sh.free_slots.resize(cap);
            for (uint32_t i = 0; i < cap; ++i)
                sh.free_slots[i] = static_cast<uint32_t>(cap) - 1 - i;
        }
    }

    static void lru_unlink(shard& sh, uint32_t i) {
        slot& s = sh.slots[i];
        if (s.lru_prev != nil) sh.slots[s.lru_prev].lru_next = s.lru_next;
        else                   sh.lru_head = s.lru_next;
        if (s.lru_next != nil) sh.slots[s.lru_next].lru_prev = s.lru_prev;
        else                   sh.lru_tail = s.lru_prev;
    }

    static void lru_push_front(shard& sh, uint32_t i) {
        slot& s = sh.slots[i];
        s.lru_prev = nil;
        s.lru_next = sh.lru_head;
        if (sh.lru_head != nil) sh.slots[sh.lru_head].lru_prev = i;
        else                    sh.lru_tail = i;
        sh.lru_head = i;
    }

    static void hash_unlink(shard& sh, uint32_t i) {
        uint32_t* cur = &sh.buckets[sh.slots[i].bucket];
        while (*cur != i)
            cur = &sh.slots[*cur].hash_next;
        *cur = sh.slots[i].hash_next;
    }
};

// ------------------------------------------------------------------------------
// when the memoized function is used from a single thread, use the gtl::NullMutex
// so we don't incur any locking cost.
// ------------------------------------------------------------------------------
template<class F, size_t N = 4>
using memoize_lru_slots = mt_memoize_lru_slots<F, N, gtl::NullMutex>;

} // namespace gtl

#endif // gtl_memoize_slots_hpp_
