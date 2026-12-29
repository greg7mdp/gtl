#include "gtest/gtest.h"
#include <gtl/memoize.hpp>
#include <gtl/memoize_slots.hpp>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <thread>
#include <vector>

namespace {

// Value whose copy assignment can be made to throw, like a std::string whose
// allocation fails.
struct ThrowingValue {
    static inline bool fail = false;
    int                x    = 0;

    ThrowingValue() = default;
    explicit ThrowingValue(int v) : x(v) {}
    ThrowingValue(const ThrowingValue&) = default;
    ThrowingValue& operator=(const ThrowingValue& o) {
        if (fail)
            throw std::bad_alloc();
        x = o.x;
        return *this;
    }
};

} // namespace

TEST(MemoizeSlotsTest, CachesReferenceArgumentValues) {
    auto square = [](const int& value) { return value * value; };
    gtl::memoize_lru_slots<decltype(square), 0> memoized(square, 3);

    int input = 3;
    EXPECT_EQ(9, memoized(input));
    input = 4;
    auto original = memoized.contains(3);
    ASSERT_TRUE(original.has_value());
    EXPECT_EQ(9, *original);
    EXPECT_EQ(16, memoized(input));
    EXPECT_EQ(9, memoized(3));
    EXPECT_EQ(2u, memoized.size());
}

TEST(MemoizeSlotsTest, NullMutexVariant) {
    auto square = [](int value) { return value * value; };
    gtl::memoize_lru_slots<decltype(square), 2> memoized(square, 8);
    EXPECT_EQ(16, memoized(4));
    EXPECT_EQ(16, memoized(4));
    EXPECT_EQ(1u, memoized.size());
    EXPECT_TRUE(memoized.contains(4).has_value());
    EXPECT_FALSE(memoized.contains(5).has_value());
}

// One submap (N=0), tiny capacity: the exact eviction sequence must match
// mt_memoize_lru step by step. The lambdas count actual invocations (misses)
// so both caches can be compared on the same call stream.
TEST(MemoizeSlotsTest, SameEvictionSequenceAsMtMemoizeLru) {
    std::atomic<long long> ref_computes{0}, slots_computes{0};
    auto fn = [](int a, int b) { return a * 1000 + b; };
    auto ref_fn = [&](int a, int b) {
        ref_computes.fetch_add(1, std::memory_order_relaxed);
        return fn(a, b);
    };
    auto slots_fn = [&](int a, int b) {
        slots_computes.fetch_add(1, std::memory_order_relaxed);
        return fn(a, b);
    };

    gtl::mt_memoize_lru<decltype(ref_fn), 0> ref(ref_fn, 4);
    gtl::mt_memoize_lru_slots<decltype(slots_fn), 0> slots(slots_fn, 4);

    // (1,1) is promoted by its hit, so (5,5) must evict (2,2) and not (1,1).
    const int seq[][2] = {{1, 1}, {2, 2}, {3, 3}, {4, 4}, {1, 1}, {5, 5}, {1, 1}, {2, 2}};
    for (const auto& s : seq) {
        const long long before_ref = ref_computes.load();
        const int v_ref = ref(s[0], s[1]);
        const long long ref_miss = ref_computes.load() - before_ref;

        const long long before_slots = slots_computes.load();
        const int v_slots = slots(s[0], s[1]);
        const long long slots_miss = slots_computes.load() - before_slots;

        EXPECT_EQ(ref_miss, slots_miss) << "miss decision differs at (" << s[0] << "," << s[1] << ")";
        EXPECT_EQ(v_ref, v_slots);
        EXPECT_EQ(ref.size(), slots.size());
    }
    EXPECT_EQ(6, slots_computes.load());   // would be 7 with FIFO eviction
    EXPECT_EQ(4u, slots.size());
}

// Long random streams: both caches must make the same hit/miss decision at
// every step and return the same values.
// When with_nan is set, size equality is NOT expected: mt_memoize_lru evicts
// by erasing the tail KEY from the map, and a NaN key can never be found
// (NaN != NaN), so the map entry is never removed -- the map grows without
// bound (zombie entries) while the list stays bounded. mt_memoize_lru_slots
// unlinks by slot identity and does not leak; its size() stays at capacity.
void CheckStreamEquivalence(uint64_t seed, int pool_size, int stream_len,
                            bool signed_zero, bool with_nan, size_t capacity) {
    std::atomic<long long> ref_computes{0}, slots_computes{0};
    auto fn = [](double a, double b, double c, double d) {
        const double v = a * 1000 + b * 100 + c * 10 + d;
        return std::isnan(v) ? int64_t{-1} : (static_cast<int64_t>(v) & 0xFFFF);
    };
    auto ref_fn = [&](double a, double b, double c, double d) {
        ref_computes.fetch_add(1, std::memory_order_relaxed);
        return fn(a, b, c, d);
    };
    auto slots_fn = [&](double a, double b, double c, double d) {
        slots_computes.fetch_add(1, std::memory_order_relaxed);
        return fn(a, b, c, d);
    };

    gtl::mt_memoize_lru<decltype(ref_fn), 6> ref(ref_fn, capacity);
    gtl::mt_memoize_lru_slots<decltype(slots_fn), 6> slots(slots_fn, capacity);

    std::mt19937_64 gen(seed);
    std::vector<std::array<double, 4>> pool;
    for (int i = 0; i < pool_size; ++i) {
        std::array<double, 4> k{static_cast<double>(gen() % 1000) / 7.0,
                                static_cast<double>(gen() % 1000) / 13.0,
                                static_cast<double>(gen() % 1000) / 17.0,
                                static_cast<double>(gen() % 1000) / 19.0};
        if (signed_zero && i % 5 == 0)
            k[0] = (i % 10 == 0) ? 0.0 : -0.0;
        if (with_nan && i % 11 == 0)
            k[1] = std::numeric_limits<double>::quiet_NaN();
        pool.push_back(k);
    }
    if (signed_zero && !pool.empty()) {   // -0.0/+0.0 twin: == equal, must hit
        auto twin = pool[0];
        twin[0]   = -twin[0];
        if (twin[0] == 0.0)
            pool.push_back(twin);
    }

    for (int step = 0; step < stream_len; ++step) {
        const auto& k = pool[gen() % pool.size()];
        const long long before_ref = ref_computes.load();
        const int64_t v_ref = ref(k[0], k[1], k[2], k[3]);
        const long long ref_miss = ref_computes.load() - before_ref;

        const long long before_slots = slots_computes.load();
        const int64_t v_slots = slots(k[0], k[1], k[2], k[3]);
        const long long slots_miss = slots_computes.load() - before_slots;

        ASSERT_EQ(ref_miss, slots_miss) << "seed=" << seed << " step=" << step;
        ASSERT_EQ(v_ref, v_slots) << "seed=" << seed << " step=" << step;
    }
    if (!with_nan) {
        EXPECT_EQ(ref.size(), slots.size());
    }
}

TEST(MemoizeSlotsTest, EquivalentOnRandomStreams) {
    CheckStreamEquivalence(1, 100, 20000, false, false, 512);    // hit-heavy
    CheckStreamEquivalence(2, 5000, 60000, false, false, 4096);  // eviction-heavy
    CheckStreamEquivalence(3, 300, 30000, true, false, 1000);    // -0.0/+0.0 twins
    CheckStreamEquivalence(4, 300, 30000, false, true, 512);     // NaN never hits
    CheckStreamEquivalence(5, 100, 20000, false, false, 1000);   // non power-of-2 per-shard cap
}

// NaN keys never compare equal, so every call is a miss. mt_memoize_lru
// evicts by erasing the tail key from the map, which can never find a NaN
// key: its map grows without bound (verified manually: size()=1000 with
// capacity 8). mt_memoize_lru_slots unlinks by slot identity and stays at
// capacity.
TEST(MemoizeSlotsTest, NaNKeysStayWithinCapacity) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    auto fn = [](double v) { return v; };
    gtl::mt_memoize_lru_slots<decltype(fn), 0> cache(fn, 8);

    for (int i = 0; i < 1000; ++i)
        cache(nan);
    EXPECT_EQ(8u, cache.size());
}

TEST(MemoizeSlotsTest, ContainsSizeClear) {
    auto fn = [](int a) { return a * 2; };
    gtl::mt_memoize_lru_slots<decltype(fn), 2> cache(fn, 64);

    EXPECT_EQ(0u, cache.size());
    EXPECT_EQ(10, cache(5));
    EXPECT_EQ(1u, cache.size());
    EXPECT_TRUE(cache.contains(5).has_value());
    EXPECT_EQ(10, *cache.contains(5));
    EXPECT_FALSE(cache.contains(6).has_value());
    EXPECT_EQ(1u, cache.size());   // contains must not insert

    cache.clear();
    EXPECT_EQ(0u, cache.size());
    EXPECT_FALSE(cache.contains(5).has_value());
    EXPECT_EQ(10, cache(5));       // recomputed after clear
    EXPECT_EQ(1u, cache.size());
}

// clear() must release the cached values, not just forget about them.
TEST(MemoizeSlotsTest, ClearReleasesValues) {
    auto fn = [](int a) { return std::make_shared<int>(a); };
    gtl::mt_memoize_lru_slots<decltype(fn), 0> cache(fn, 4);

    std::weak_ptr<int> cached = cache(1);
    EXPECT_FALSE(cached.expired());
    cache.clear();
    EXPECT_TRUE(cached.expired());
}

// If the memoized function throws, nothing is stored.
TEST(MemoizeSlotsTest, ThrowingFunctionStoresNothing) {
    bool fail = true;
    auto fn   = [&fail](int a) {
        if (fail)
            throw std::bad_alloc();
        return a;
    };
    gtl::mt_memoize_lru_slots<decltype(fn), 0> cache(fn, 2);

    for (int i = 0; i < 10; ++i)
        EXPECT_THROW(cache(i), std::bad_alloc);
    EXPECT_EQ(0u, cache.size());
    fail = false;
    EXPECT_EQ(7, cache(7));
    EXPECT_EQ(1u, cache.size());
}

// If storing a result throws, its slot must stay available: losing it would
// shrink the shard, and then break eviction once no slot is left.
TEST(MemoizeSlotsTest, ThrowingCopyDoesNotLoseSlots) {
    auto fn = [](int a) { return ThrowingValue(a); };
    gtl::mt_memoize_lru_slots<decltype(fn), 0> cache(fn, 2);

    auto fail_calls = [&](int first) {
        ThrowingValue::fail = true;
        for (int i = first; i < first + 5; ++i)
            EXPECT_THROW(cache(i), std::bad_alloc);
        ThrowingValue::fail = false;
    };

    fail_calls(100);                 // slots taken from the free list
    EXPECT_EQ(1, cache(1).x);
    EXPECT_EQ(2, cache(2).x);
    ASSERT_EQ(2u, cache.size());
    fail_calls(200);                 // slots taken by eviction
    EXPECT_EQ(3, cache(3).x);
    EXPECT_EQ(4, cache(4).x);
    EXPECT_EQ(2u, cache.size());
    EXPECT_TRUE(cache.contains(3).has_value());
    EXPECT_TRUE(cache.contains(4).has_value());
}

TEST(MemoizeSlotsTest, ThreadStress) {
    auto fn = [](double a, double b) { return static_cast<int64_t>(a * 1000 + b) & 0xFFFF; };
    gtl::mt_memoize_lru_slots<decltype(fn), 6> cache(fn, 512);

    std::mt19937_64 gen(999);
    std::vector<std::array<double, 2>> pool;
    for (int i = 0; i < 400; ++i)
        pool.push_back({static_cast<double>(gen() % 100), static_cast<double>(gen() % 100)});

    std::vector<int64_t> ref(pool.size());
    for (size_t i = 0; i < pool.size(); ++i)
        ref[i] = fn(pool[i][0], pool[i][1]);

    std::atomic<bool> bad{false};
    constexpr int kThreads = 8, kOps = 40000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            std::mt19937_64 g(1234 + t);
            for (int i = 0; i < kOps; ++i) {
                const size_t idx = g() % pool.size();
                if (cache(pool[idx][0], pool[idx][1]) != ref[idx])
                    bad.store(true);
            }
        });
    }
    for (auto& th : threads)
        th.join();
    EXPECT_FALSE(bad.load());
}
