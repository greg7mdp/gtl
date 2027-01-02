#include "gtest/gtest.h"
#include <functional>
#include <gtl/lru_cache.hpp>
#include <gtl/memoize.hpp>
#include <limits>
#include <memory>
#include <stdexcept>

constexpr int CACHETEST1_NUM_OF_RECORDS = 100;
constexpr int CACHETEST1_CACHE_CAPACITY = 50;

namespace {

template<class Cache>
void CheckReferenceArgumentValues(Cache& memoized) {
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

} // namespace

TEST(MemoizeTest, CachesReferenceArgumentValues) {
    auto square = [](const int& value) { return value * value; };
    gtl::memoize<decltype(square), 0> memoized(square);
    CheckReferenceArgumentValues(memoized);

    gtl::mt_memoize<decltype(square), true, 0> recursive(square);
    CheckReferenceArgumentValues(recursive);

    gtl::mt_memoize<decltype(square), false, 0> nonrecursive(square);
    CheckReferenceArgumentValues(nonrecursive);
}

TEST(MemoizeLruTest, CachesReferenceArgumentValues) {
    auto square = [](const int& value) { return value * value; };
    gtl::memoize_lru<decltype(square), 0> memoized(square, 3);
    CheckReferenceArgumentValues(memoized);

    gtl::mt_memoize_lru<decltype(square), 0> concurrent(square, 3);
    CheckReferenceArgumentValues(concurrent);
}

TEST(CacheTest, SimplePut) {
    gtl::lru_cache<int, int> cache;
    cache.insert(7, 777);
    EXPECT_TRUE(cache.exists(7));
    EXPECT_EQ(777, *cache.get(7));
}

TEST(CacheTest, MissingValue) {
    gtl::lru_cache<int, int> cache;
    EXPECT_FALSE(cache.get(7));
}

TEST(MemoizeLruTest, EvictsLeastRecentOnlyAfterCapacity) {
    auto identity = [](int value) { return value; };
    gtl::memoize_lru<decltype(identity), 0> memoized(identity, 3);

    for (int value : {1, 2, 3}) {
        EXPECT_EQ(value, memoized(value));
    }
    EXPECT_EQ(3u, memoized.size());
    EXPECT_EQ(1, memoized.contains(1));

    EXPECT_EQ(1, memoized(1));
    EXPECT_EQ(4, memoized(4));
    EXPECT_EQ(3u, memoized.size());
    EXPECT_FALSE(memoized.contains(2));
    EXPECT_EQ(1, memoized.contains(1));
    EXPECT_EQ(3, memoized.contains(3));
    EXPECT_EQ(4, memoized.contains(4));
}

TEST(CacheTest1, KeepsAllValuesWithinCapacity) {
    gtl::lru_cache<int, int> cache(CACHETEST1_CACHE_CAPACITY);

    for (int i = 0; i < CACHETEST1_NUM_OF_RECORDS; ++i) {
        cache.insert(i, i);
    }

    for (int i = 0; i < CACHETEST1_NUM_OF_RECORDS - CACHETEST1_CACHE_CAPACITY; ++i) {
        EXPECT_FALSE(cache.exists(i));
    }

    for (int i = CACHETEST1_NUM_OF_RECORDS - CACHETEST1_CACHE_CAPACITY; i < CACHETEST1_NUM_OF_RECORDS; ++i) {
        EXPECT_TRUE(cache.exists(i));
        EXPECT_EQ(i, *cache.get(i));
    }

    size_t size = cache.size();
    EXPECT_EQ(static_cast<size_t>(CACHETEST1_CACHE_CAPACITY), size);
}

TEST(CacheTest1, mtKeepsAllValuesWithinCapacity) {
    gtl::mt_lru_cache<int, int> cache(5000); // an approximation

    for (int i = 0; i < 10000; ++i) {
        cache.insert(i, i);
    }

    for (int i = 0; i < 2000; ++i) {
        EXPECT_FALSE(cache.exists(i));
    }

    for (int i = 8000; i < 10000; ++i) {
        EXPECT_TRUE(cache.exists(i));
        EXPECT_EQ(i, *cache.get(i));
    }
}

TEST(CacheTest, BoundaryCapacityOneAndTwo) {
    // Capacity 1
    gtl::lru_cache<int, int> cache1(1);
    cache1.insert(1, 10);
    EXPECT_EQ(1u, cache1.size());
    EXPECT_TRUE(cache1.contains(1));

    cache1.insert(2, 20);
    EXPECT_EQ(1u, cache1.size());
    EXPECT_FALSE(cache1.contains(1));
    EXPECT_TRUE(cache1.contains(2));

    // Capacity 2
    gtl::lru_cache<int, int> cache2(2);
    cache2.insert(1, 10);
    cache2.insert(2, 20);
    EXPECT_EQ(2u, cache2.size());
    EXPECT_TRUE(cache2.contains(1));
    EXPECT_TRUE(cache2.contains(2));

    cache2.insert(3, 30);
    EXPECT_EQ(2u, cache2.size());
    EXPECT_FALSE(cache2.contains(1));
    EXPECT_TRUE(cache2.contains(2));
    EXPECT_TRUE(cache2.contains(3));

    // Access 2 to make it most recently used, so 3 becomes least recently used
    EXPECT_EQ(20, *cache2.get(2));
    cache2.insert(4, 40);
    EXPECT_EQ(2u, cache2.size());
    EXPECT_FALSE(cache2.contains(3));
    EXPECT_TRUE(cache2.contains(2));
    EXPECT_TRUE(cache2.contains(4));
}

TEST(CacheTest, SetCacheSizeEvictsLeastRecent) {
    gtl::lru_cache<int, int> cache(10);
    for (int i = 0; i < 10; ++i)
        cache.insert(i, i * 10);
    EXPECT_EQ(0, *cache.get(0)); // 0 becomes the most recent

    cache.set_cache_size(3);
    EXPECT_EQ(3u, cache.size());
    for (int i : { 0, 8, 9 })
        EXPECT_EQ(i * 10, *cache.get(i));

    cache.insert(10, 100); // 0 is the oldest
    EXPECT_EQ(3u, cache.size());
    EXPECT_FALSE(cache.exists(0));

    cache.set_cache_size(5); // growing keeps everything
    cache.insert(11, 110);
    cache.insert(12, 120);
    EXPECT_EQ(5u, cache.size());
    EXPECT_TRUE(cache.exists(8));
}

TEST(CacheTest, mtSetCacheSizeShrinks) {
    gtl::mt_lru_cache<int, int> cache(64 * 20);
    for (int i = 0; i < 10000; ++i)
        cache.insert(i, i);
    EXPECT_EQ(64u * 20u, cache.size());

    cache.set_cache_size(64 * 2);
    EXPECT_EQ(64u * 2u, cache.size());
}

TEST(MemoizeLruTest, SetCacheSizeEvictsLeastRecent) {
    auto                                 square = [](int x) { return x * x; };
    gtl::memoize_lru<decltype(square), 0> memoized(square, 10);
    for (int i = 0; i < 10; ++i)
        memoized(i);

    memoized.set_cache_size(3);
    EXPECT_EQ(3u, memoized.size());
    EXPECT_FALSE(memoized.contains(6).has_value());
    for (int i : { 7, 8, 9 })
        EXPECT_EQ(i * i, memoized.contains(i));

    EXPECT_EQ(100, memoized(10));
    EXPECT_EQ(3u, memoized.size());
    EXPECT_FALSE(memoized.contains(7).has_value());
}

TEST(CacheTest, ConstContainsAndExists) {
    gtl::lru_cache<int, int> cache(5);
    cache.insert(42, 100);

    const auto& const_cache = cache;
    EXPECT_TRUE(const_cache.contains(42));
    EXPECT_TRUE(const_cache.exists(42));
    EXPECT_FALSE(const_cache.contains(99));
    EXPECT_FALSE(const_cache.exists(99));
}

TEST(MemoizeLruTest, BoundaryCapacityOneAndTwo) {
    auto sq = [](int x) { return x * x; };
    gtl::memoize_lru<decltype(sq), 0> memoized1(sq, 1);
    EXPECT_EQ(1, memoized1(1));
    EXPECT_EQ(1u, memoized1.size());
    EXPECT_TRUE(memoized1.contains(1).has_value());

    EXPECT_EQ(4, memoized1(2));
    EXPECT_EQ(1u, memoized1.size());
    EXPECT_FALSE(memoized1.contains(1).has_value());
    EXPECT_TRUE(memoized1.contains(2).has_value());

    gtl::memoize_lru<decltype(sq), 0> memoized2(sq, 2);
    EXPECT_EQ(1, memoized2(1));
    EXPECT_EQ(4, memoized2(2));
    EXPECT_EQ(2u, memoized2.size());

    EXPECT_EQ(9, memoized2(3));
    EXPECT_EQ(2u, memoized2.size());
    EXPECT_FALSE(memoized2.contains(1).has_value());
    EXPECT_TRUE(memoized2.contains(2).has_value());
    EXPECT_TRUE(memoized2.contains(3).has_value());
}

template<class Memoized>
static void CheckCopiedCache(Memoized& copy, int& calls) {
    // holds 1, 2 and 3, 1 being the most recent
    calls = 0;
    EXPECT_EQ(3u, copy.size());
    EXPECT_EQ(10, copy(1));
    EXPECT_EQ(30, copy(3));
    EXPECT_EQ(0, calls);

    EXPECT_EQ(40, copy(4)); // evicts 2
    EXPECT_EQ(1, calls);
    EXPECT_EQ(3u, copy.size());
    EXPECT_FALSE(copy.contains(2).has_value());
}

// If the memoized function throws, nothing is stored.
TEST(MemoizeLruTest, ThrowingFunctionStoresNothing) {
    bool fail = true;
    auto fn   = [&](int i) {
        if (fail)
            throw std::runtime_error("no result");
        return i * 2;
    };
    gtl::mt_memoize_lru<decltype(fn), 0> memoized(fn, 4);

    for (int i = 0; i < 100; ++i)
        EXPECT_THROW(memoized(i), std::runtime_error);
    EXPECT_EQ(memoized.size(), 0u);
    EXPECT_FALSE(memoized.contains(1).has_value());

    fail = false;
    for (int i = 0; i < 10; ++i)
        EXPECT_EQ(memoized(i), i * 2);
    EXPECT_EQ(memoized.size(), 4u);
}

TEST(MemoizeLruTest, CopyHasItsOwnCache) {
    static int calls = 0;
    auto       fn    = [](int x) { ++calls; return x * 10; };
    using memo       = gtl::memoize_lru<decltype(fn), 0>;

    auto source = std::make_unique<memo>(fn, 3);
    for (int i : { 1, 2, 3, 1 })
        (*source)(i);

    memo copy(*source);
    memo assigned(fn, 1);
    assigned(7);
    assigned = *source;

    CheckCopiedCache(copy, calls);
    EXPECT_TRUE(source->contains(2).has_value()); // not affected by the copy
    source.reset();
    CheckCopiedCache(assigned, calls);
}

TEST(MemoizeLruTest, CopiedStdFunction) {
    auto                    square = [](int x) { return x * x; };
    std::function<int(int)> copy;
    {
        std::function<int(int)> f = gtl::mt_memoize_lru<decltype(square)>(square, 1000);
        for (int i = 0; i < 100; ++i)
            f(i);
        copy = f;
    }
    for (int i = 0; i < 100; ++i)
        EXPECT_EQ(i * i, copy(i));
}

TEST(MemoizeLruTest, CopyAndMoveTraits) {
    int  n       = 0;
    auto capture = [&n](int x) { return x + n; };
    using memo   = gtl::memoize_lru<decltype(capture)>;
    EXPECT_TRUE(std::is_copy_constructible_v<memo>);
    EXPECT_TRUE(std::is_move_constructible_v<memo>);
    EXPECT_FALSE(std::is_copy_assignable_v<memo>); // like the lambda itself
}

TEST(CacheTest, MoveConstructKeepsRecencyLists) {
    gtl::lru_cache<int, int> source(2);
    source.insert(1, 1);
    source.insert(2, 2);

    gtl::lru_cache<int, int> cache(std::move(source));
    EXPECT_EQ(2u, cache.size());
    EXPECT_EQ(1, cache.get(1).value()); // 1 becomes the most recent
    cache.insert(3, 3);                 // so 2 is the one evicted

    EXPECT_EQ(2u, cache.size());
    EXPECT_TRUE(cache.exists(1));
    EXPECT_FALSE(cache.exists(2));
    EXPECT_TRUE(cache.exists(3));
}

TEST(CacheTest, MoveAssignKeepsRecencyLists) {
    gtl::lru_cache<int, int> source(2);
    source.insert(1, 1);
    source.insert(2, 2);

    gtl::lru_cache<int, int> cache(2);
    cache.insert(7, 7);
    cache = std::move(source);
    cache.insert(3, 3); // 1 is the oldest

    EXPECT_EQ(2u, cache.size());
    EXPECT_FALSE(cache.exists(1));
    EXPECT_TRUE(cache.exists(2));
    EXPECT_TRUE(cache.exists(3));
    EXPECT_FALSE(cache.exists(7));
}

TEST(CacheTest, IsMoveOnly) {
    EXPECT_FALSE((std::is_copy_constructible_v<gtl::lru_cache<int, int>>));
    EXPECT_FALSE((std::is_copy_assignable_v<gtl::lru_cache<int, int>>));
    EXPECT_TRUE((std::is_move_constructible_v<gtl::lru_cache<int, int>>));
    EXPECT_TRUE((std::is_move_assignable_v<gtl::lru_cache<int, int>>));
}

// A key that is not equal to itself (e.g. containing NaN) can never be found by
// lookup, so storing it in the LRU map leaks an entry on every insert/eviction.
TEST(CacheTest, NaNKeyDoesNotLeakEntries) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    gtl::lru_cache<double, int> cache(8);

    for (int i = 0; i < 1000; ++i)
        cache.insert(nan, i);
    EXPECT_EQ(0u, cache.size());
    EXPECT_FALSE(cache.exists(nan));

    // Regular keys still cache and evict normally.
    for (int i = 0; i < 100; ++i)
        cache.insert(static_cast<double>(i), i);
    EXPECT_EQ(8u, cache.size());
    EXPECT_EQ(99, *cache.get(99.0));
    cache.insert(nan, 42);
    EXPECT_EQ(8u, cache.size());
}

TEST(MemoizeLruTest, NaNKeyDoesNotLeakEntries) {
    int calls = 0;
    auto fn = [&](double) { ++calls; return 7; };
    gtl::memoize_lru<decltype(fn), 0> memoized(fn, 8);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(7, memoized(nan));
    EXPECT_EQ(1000, calls); // NaN is never cached, so fn runs on every call
    EXPECT_EQ(0u, memoized.size());

    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(1001, calls);
    EXPECT_EQ(1u, memoized.size());
}

TEST(MemoizeLruTest, MtNaNKeyDoesNotLeakEntries) {
    int calls = 0;
    auto fn = [&](double) { ++calls; return 7; };
    gtl::mt_memoize_lru<decltype(fn), 0> memoized(fn, 8);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(7, memoized(nan));
    EXPECT_EQ(1000, calls);
    EXPECT_EQ(0u, memoized.size());

    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(1001, calls);
    EXPECT_EQ(1u, memoized.size());
}

TEST(MemoizeLruTest, NaNInMultiArgKeyDoesNotLeakEntries) {
    int calls = 0;
    auto fn = [&](double, int) { ++calls; return 7; };
    gtl::memoize_lru<decltype(fn), 0> memoized(fn, 8);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(7, memoized(nan, i % 3));
    EXPECT_EQ(1000, calls);
    EXPECT_EQ(0u, memoized.size());

    EXPECT_EQ(7, memoized(1.0, 2));
    EXPECT_EQ(7, memoized(1.0, 2));
    EXPECT_EQ(1001, calls);
    EXPECT_EQ(1u, memoized.size());
}

TEST(MemoizeTest, NaNKeyDoesNotGrowCache) {
    int  calls = 0;
    auto fn    = [&](double, int) { ++calls; return 7; };
    gtl::memoize<decltype(fn), 0> memoized(fn);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(7, memoized(nan, i % 3));
    EXPECT_EQ(1000, calls); // NaN is never cached, so fn runs on every call
    EXPECT_EQ(0u, memoized.size());

    EXPECT_EQ(7, memoized(1.0, 2));
    EXPECT_EQ(7, memoized(1.0, 2));
    EXPECT_EQ(1001, calls);
    EXPECT_EQ(1u, memoized.size());
}

TEST(MemoizeTest, MtNaNKeyDoesNotGrowCache) {
    // non recursive with a mutex: uses the lazy_emplace_l code path
    int  calls = 0;
    auto fn    = [&](double) { ++calls; return 7; };
    gtl::mt_memoize<decltype(fn), false> memoized(fn);

    const double nan = std::numeric_limits<double>::quiet_NaN();
    for (int i = 0; i < 1000; ++i)
        EXPECT_EQ(7, memoized(nan));
    EXPECT_EQ(1000, calls);
    EXPECT_EQ(0u, memoized.size());

    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(7, memoized(1.0));
    EXPECT_EQ(1001, calls);
    EXPECT_EQ(1u, memoized.size());
}
