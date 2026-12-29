// Benchmark: mt_memoize_lru vs mt_memoize_lru_slots.
//
// Measures the pure cache overhead (the memoized function is trivial) on
// two regimes:
//   - all-miss: every key is distinct, so each call pays the miss path
//     (mt_memoize_lru allocates a std::list node and inserts/erases in the
//     flat hash map; mt_memoize_lru_slots reuses a preallocated slot);
//   - all-hit: a small key pool repeats, so each call pays the hit path.
//
// With a trivial memoized function the measured time is essentially the
// cache overhead itself. Two capacities are measured: a small one, and the
// default one (65536). Run: ex_mt_memoize_lru_slots_bench
#include <chrono>
#include <cstdio>
#include <gtl/memoize.hpp>
#include <gtl/memoize_slots.hpp>
#include <random>
#include <tuple>
#include <vector>

namespace {

using key_type = std::tuple<double, double, double, double>;

template<class Cache>
double time_per_call(Cache& cache, const std::vector<key_type>& keys, int reps) {
    double best = 1e300;
    for (int r = 0; r < reps; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        long long acc = 0;
        for (const auto& k : keys)
            acc += cache(std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k));
        const double ns = std::chrono::duration<double, std::nano>(
                              std::chrono::steady_clock::now() - t0)
                              .count() /
                          static_cast<double>(keys.size());
        if (ns < best)
            best = ns;
        if (acc == -1)   // never true; keeps the loop observable
            printf("%lld\n", acc);
    }
    return best;
}

void run(size_t capacity) {
    constexpr int n_keys = 200000;

    auto trivial = [](double, double, double, double) { return 7; };

    gtl::mt_memoize_lru<decltype(trivial), 7>       lru(trivial, capacity);
    gtl::mt_memoize_lru_slots<decltype(trivial), 7> slots(trivial, capacity);

    std::mt19937_64 gen(42);
    std::vector<key_type> keys;
    keys.reserve(n_keys);
    for (int i = 0; i < n_keys; ++i)
        keys.emplace_back(static_cast<double>(gen()), static_cast<double>(gen()),
                          static_cast<double>(gen()), static_cast<double>(gen()));

    std::vector<key_type> small(keys.begin(), keys.begin() + 200);

    const double lru_miss   = time_per_call(lru, keys, 5);
    const double slots_miss = time_per_call(slots, keys, 5);
    const double lru_hit    = time_per_call(lru, small, 5);
    const double slots_hit  = time_per_call(slots, small, 5);

    printf("all-miss (trivial function, capacity %zu):\n", capacity);
    printf("  mt_memoize_lru        %8.1f ns/call\n", lru_miss);
    printf("  mt_memoize_lru_slots  %8.1f ns/call\n", slots_miss);
    printf("all-hit (200 repeating keys):\n");
    printf("  mt_memoize_lru        %8.1f ns/call\n", lru_hit);
    printf("  mt_memoize_lru_slots  %8.1f ns/call\n", slots_hit);
}

} // namespace

int main() {
    run(4096);
    run(65536);
    return 0;
}
