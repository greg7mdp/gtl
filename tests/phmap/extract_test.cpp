// ---------------------------------------------------------------------------
// Tests for raw_hash_set::extract() &&, which moves the elements of a flat
// hash set or map into a gtl::vector, taking over the table's buffer when it
// can.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

#include "gtest/gtest.h"

#include <gtl/phmap.hpp>
#include <gtl/vector.hpp>

#if GTL_HAS_PMR
    #include <memory_resource>
#endif

namespace gtl {
namespace priv {
namespace {

static_assert(std::is_same_v<decltype(std::declval<gtl::flat_hash_set<int>>().extract()), gtl::vector<int>>);
static_assert(std::is_same_v<decltype(std::declval<gtl::flat_hash_map<int, std::string>>().extract()),
                             gtl::vector<std::pair<int, std::string>>>);

std::string long_string(int i) { return "a string long enough to be on the heap " + std::to_string(i); }

TEST(Extract, EmptyTable) {
    gtl::flat_hash_set<int> s;
    auto                    v = std::move(s).extract();
    EXPECT_TRUE(v.empty());
    EXPECT_EQ(v.capacity(), 0u);

    // allocated, but empty
    gtl::flat_hash_set<int> s2;
    s2.reserve(100);
    auto v2 = std::move(s2).extract();
    EXPECT_TRUE(v2.empty());
    EXPECT_TRUE(s2.empty());
    EXPECT_EQ(s2.capacity(), 0u);
}

TEST(Extract, FlatHashSetOfInts) {
    gtl::flat_hash_set<int> s;
    for (int i = 0; i < 1000; ++i)
        s.insert(i);
    for (int i = 0; i < 1000; i += 3)
        s.erase(i); // leaves deleted slots behind
    const size_t sz  = s.size();
    const size_t cap = s.capacity();

    auto v = std::move(s).extract();
    EXPECT_TRUE(s.empty());
    EXPECT_EQ(s.capacity(), 0u);
    ASSERT_EQ(v.size(), sz);
    // the vector took over the whole buffer: slots and ctrl bytes
    EXPECT_GE(v.capacity(), cap);

    std::sort(v.begin(), v.end());
    size_t k = 0;
    for (int i = 0; i < 1000; ++i) {
        if (i % 3 != 0) {
            ASSERT_EQ(v[k++], i);
        }
    }

    // both stay usable
    v.push_back(5000);
    s.insert(42);
    EXPECT_EQ(s.count(42), 1u);
    v.shrink_to_fit();
    EXPECT_EQ(v.size(), sz + 1);
}

TEST(Extract, FlatHashMapOfStrings) {
    // not trivially relocatable: elements are moved one by one
    gtl::flat_hash_map<std::string, std::string> m;
    for (int i = 0; i < 500; ++i)
        m.emplace(long_string(i), long_string(-i));
    for (int i = 0; i < 500; i += 7)
        m.erase(long_string(i));
    const size_t sz  = m.size();
    const size_t cap = m.capacity();

    auto v = std::move(m).extract();
    EXPECT_TRUE(m.empty());
    ASSERT_EQ(v.size(), sz);
    EXPECT_GE(v.capacity(), cap);

    // the key is not const, so the vector can be sorted
    std::sort(v.begin(), v.end());
    std::map<std::string, std::string> expected;
    for (int i = 0; i < 500; ++i)
        if (i % 7 != 0)
            expected.emplace(long_string(i), long_string(-i));
    ASSERT_EQ(expected.size(), v.size());
    size_t k = 0;
    for (const auto& [key, value] : expected) {
        EXPECT_EQ(v[k].first, key);
        EXPECT_EQ(v[k].second, value);
        ++k;
    }
}

// large elements in a small table: the ctrl bytes in front of the slots are
// fewer than the bytes of one element, so the elements cannot be moved to the
// start of the buffer one by one, and are moved into a new vector instead.
struct Big {
    std::string s;
    char        pad[200] = {};

    explicit Big(std::string str)
        : s(std::move(str)) {}
    bool operator==(const Big& o) const { return s == o.s; }
};
struct BigHash {
    size_t operator()(const Big& b) const { return std::hash<std::string>()(b.s); }
};

TEST(Extract, SmallTableOfLargeElements) {
    gtl::flat_hash_set<Big, BigHash> s;
    for (int i = 0; i < 3; ++i)
        s.emplace(long_string(i));

    auto v = std::move(s).extract();
    EXPECT_TRUE(s.empty());
    ASSERT_EQ(v.size(), 3u);
    EXPECT_EQ(v.capacity(), 3u); // a new vector of exactly size() elements
    std::sort(v.begin(), v.end(), [](const Big& a, const Big& b) { return a.s < b.s; });
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(v[i].s, long_string(i));

    // enough elements, the buffer is taken over
    gtl::flat_hash_set<Big, BigHash> s2;
    for (int i = 0; i < 300; ++i)
        s2.emplace(long_string(i));
    const size_t cap = s2.capacity();
    auto         v2  = std::move(s2).extract();
    ASSERT_EQ(v2.size(), 300u);
    EXPECT_GE(v2.capacity(), cap);
}

// ---------------------------------------------------------------------------
// an element whose move constructor throws once a budget of moves is spent
struct ThrowingMove {
    static int live;
    static int budget; // < 0: unlimited

    int  id;
    char pad[sizeof(void*)] = {}; // keep it non-trivial and a bit larger than an int

    explicit ThrowingMove(int i)
        : id(i) {
        ++live;
    }
    ThrowingMove(const ThrowingMove& o)
        : id(o.id) {
        ++live;
    }
    ThrowingMove(ThrowingMove&& o)
        : id(o.id) {
        if (budget == 0)
            throw std::runtime_error("move failed");
        if (budget > 0)
            --budget;
        ++live;
    }
    ~ThrowingMove() { --live; }
    bool operator==(const ThrowingMove& o) const { return id == o.id; }
};
int ThrowingMove::live   = 0;
int ThrowingMove::budget = -1;

struct ThrowingMoveHash {
    size_t operator()(const ThrowingMove& t) const { return std::hash<int>()(t.id); }
};

TEST(Extract, ThrowingMoveLeavesTableEmpty) {
    // the moves to pack the slots, then to move them to the start of the
    // buffer: let each of them throw in turn
    for (int budget = 0; budget < 400; budget += 7) {
        {
            gtl::flat_hash_set<ThrowingMove, ThrowingMoveHash> s;
            for (int i = 0; i < 150; ++i)
                s.emplace(i);
            ThrowingMove::budget = budget;
            bool threw           = false;
            try {
                auto v = std::move(s).extract();
                EXPECT_EQ(v.size(), 150u);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            ThrowingMove::budget = -1;
            if (threw) {
                EXPECT_TRUE(s.empty());
                EXPECT_EQ(s.capacity(), 0u);
                EXPECT_EQ(ThrowingMove::live, 0);
            }
            s.emplace(1000); // still usable
            EXPECT_EQ(s.size(), 1u);
        }
        EXPECT_EQ(ThrowingMove::live, 0) << "budget " << budget;
    }
}

struct BigThrowingMove : ThrowingMove {
    char more[200] = {};
    using ThrowingMove::ThrowingMove;
};

TEST(Extract, ThrowingMoveIntoNewVector) {
    for (int budget = 0; budget < 4; ++budget) {
        {
            gtl::flat_hash_set<BigThrowingMove, ThrowingMoveHash> s;
            for (int i = 0; i < 3; ++i)
                s.emplace(i);
            ThrowingMove::budget = budget;
            bool threw           = false;
            try {
                auto v = std::move(s).extract();
                EXPECT_EQ(v.size(), 3u);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            ThrowingMove::budget = -1;
            EXPECT_EQ(threw, budget < 3);
            if (threw) {
                EXPECT_TRUE(s.empty());
                EXPECT_EQ(ThrowingMove::live, 0);
            }
        }
        EXPECT_EQ(ThrowingMove::live, 0) << "budget " << budget;
    }
}

#if GTL_HAS_PMR
// memory resource checking that every deallocation matches an allocation, with
// the same size and alignment
class strict_resource : public std::pmr::memory_resource {
public:
    size_t allocations = 0;

    ~strict_resource() override { EXPECT_TRUE(blocks_.empty()) << "memory leaked from resource"; }

private:
    std::map<void*, std::pair<size_t, size_t>> blocks_;

    void* do_allocate(size_t bytes, size_t align) override {
        ++allocations;
        void* p = std::pmr::new_delete_resource()->allocate(bytes, align);
        blocks_.emplace(p, std::make_pair(bytes, align));
        return p;
    }
    void do_deallocate(void* p, size_t bytes, size_t align) override {
        auto it = blocks_.find(p);
        EXPECT_NE(it, blocks_.end()) << "deallocating a block which was not allocated";
        if (it != blocks_.end()) {
            EXPECT_EQ(it->second.first, bytes) << "deallocating with a different size";
            EXPECT_EQ(it->second.second, align) << "deallocating with a different alignment";
            blocks_.erase(it);
        }
        std::pmr::new_delete_resource()->deallocate(p, bytes, align);
    }
    bool do_is_equal(const std::pmr::memory_resource& o) const noexcept override { return this == &o; }
};

TEST(Extract, PmrTakesOverBufferWithoutAllocating) {
    strict_resource res;
    {
        gtl::pmr::flat_hash_map<int, int> m(&res);
        for (int i = 0; i < 1000; ++i)
            m.emplace(i, 2 * i);
        const size_t before = res.allocations;

        auto v = std::move(m).extract();
        static_assert(std::is_same_v<decltype(v),
                                     gtl::vector<std::pair<int, int>, std::pmr::polymorphic_allocator<std::pair<int, int>>>>);
        EXPECT_EQ(res.allocations, before); // no new memory
        EXPECT_EQ(v.get_allocator().resource(), &res);
        ASSERT_EQ(v.size(), 1000u);
        std::sort(v.begin(), v.end());
        for (int i = 0; i < 1000; ++i)
            ASSERT_EQ(v[i], std::make_pair(i, 2 * i));

        // growing the vector releases the buffer through the resource
        while (v.size() < v.capacity())
            v.emplace_back(0, 0);
        v.emplace_back(0, 0);
    }
    {
        gtl::pmr::flat_hash_set<std::pmr::string> s(&res);
        for (int i = 0; i < 300; ++i)
            s.emplace(long_string(i));
        auto v = std::move(s).extract();
        ASSERT_EQ(v.size(), 300u);
        // elements keep using the table's resource
        for (const auto& str : v)
            EXPECT_EQ(str.get_allocator().resource(), &res);
    }
}

TEST(Extract, PmrPoolResource) {
    std::pmr::unsynchronized_pool_resource pool;
    for (int n : { 1, 7, 50, 3000 }) {
        gtl::pmr::flat_hash_set<int> s(&pool);
        for (int i = 0; i < n; ++i)
            s.insert(i);
        auto v = std::move(s).extract();
        ASSERT_EQ(v.size(), size_t(n));
        v.shrink_to_fit();
    }
}
#endif

} // namespace
} // namespace priv
} // namespace gtl
