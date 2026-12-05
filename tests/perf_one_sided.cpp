// perf_one_sided -- regression test for the v1 empty-side rescan (BF3).
//
// v1 FastOrderBook rescanned the whole occupancy bitmap of an empty side on
// every best-price lookup, and publishTouch() does one after every call: on a
// 10,000,000-tick ladder with the ask side empty, each add or cancel cost
// ~150,000 word reads (~250 us per add+cancel pair, ~5 s for this test). With
// the exact best index and per-side level counts, both are O(1) (~2 ms).
//
// The bounds are ~500x above the expected times, so this only catches the
// algorithmic regression, not noise. It is meant for optimized builds (CMake
// registers it for Release only, label "perf") and skips itself when
// ORDERBOOK_CHECK_INVARIANTS re-verifies the whole book after every call.

#include "orderbook/fast_order_book.h"

#include <chrono>
#include <cstdio>

using namespace orderbook;

int main() {
#ifdef ORDERBOOK_CHECK_INVARIANTS
    std::printf("perf_one_sided: skipped (ORDERBOOK_CHECK_INVARIANTS makes every call O(levels))\n");
    return 0;
#else
    constexpr int kPairs = 20'000;
    constexpr int kQueries = 20'000;
    constexpr double kPairBudget = 1.0;   // seconds
    constexpr double kQueryBudget = 0.1;  // seconds

    FastOrderBook book("P", 0, 10'000'000, 16, 1000);
    (void)book.addLimitOrder(1, Side::Buy, 5'000'000, 10); // the ask side stays empty

    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    bool ok = true;
    for (int i = 0; i < kPairs; ++i) {
        (void)book.addLimitOrder(2, Side::Buy, 4'000'000, 1);
        if (!book.cancelOrder(2)) ok = false;
    }
    const auto t1 = Clock::now();
    long long empty = 0;
    for (int i = 0; i < kQueries; ++i) {
        if (!book.bestAsk().has_value()) ++empty;
    }
    const auto t2 = Clock::now();

    const double pairs = std::chrono::duration<double>(t1 - t0).count();
    const double queries = std::chrono::duration<double>(t2 - t1).count();
    std::printf("perf_one_sided: %d add+cancel pairs in %.4fs (budget %.1fs), %d bestAsk() on the empty side in "
                "%.4fs (budget %.1fs)\n",
                kPairs, pairs, kPairBudget, kQueries, queries, kQueryBudget);
    if (!ok || empty != kQueries || book.orderCount() != 1 || book.bestBid() != 5'000'000) {
        std::printf("FAIL: wrong results\n");
        return 1;
    }
    if (pairs > kPairBudget || queries > kQueryBudget) {
        std::printf("FAIL: the one-sided book is far slower than expected (empty-side rescan?)\n");
        return 1;
    }
    return 0;
#endif
}
