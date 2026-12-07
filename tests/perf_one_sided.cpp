// perf_one_sided -- regression test for the v1 empty-side rescan (BF3).
//
// v1 FastOrderBook rescanned the whole occupancy bitmap of an empty side on
// every best-price lookup, and publishTouch() does one after every call: on a
// 10,000,000-tick ladder with the ask side empty, each add or cancel cost
// ~150,000 word reads (~250 us per add+cancel pair, ~5 s for this test). With
// the exact best index and per-side level counts, both are O(1) (~2 ms).
//
// A second phase empties a side on every cancel: on fresh, empty books it
// adds and cancels the only bid at the top of the ladder, then the only ask
// at the bottom. Cancelling the last level of a side must take the "side is
// now empty" shortcut; scanning the bitmap from the emptied level instead
// walks the whole ladder on every cancel (~850x slower).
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

    // Phase 2: every cancel empties its side (bid at the top, ask at the bottom).
    FastOrderBook bidOnly("B", 0, 10'000'000, 16, 1000);
    FastOrderBook askOnly("A", 0, 10'000'000, 16, 1000);
    const auto t3 = Clock::now();
    for (int i = 0; i < kPairs; ++i) {
        (void)bidOnly.addLimitOrder(1, Side::Buy, 9'999'999, 1);
        if (!bidOnly.cancelOrder(1)) ok = false;
    }
    const auto t4 = Clock::now();
    for (int i = 0; i < kPairs; ++i) {
        (void)askOnly.addLimitOrder(1, Side::Sell, 0, 1);
        if (!askOnly.cancelOrder(1)) ok = false;
    }
    const auto t5 = Clock::now();

    const double pairs = std::chrono::duration<double>(t1 - t0).count();
    const double queries = std::chrono::duration<double>(t2 - t1).count();
    const double emptyingBids = std::chrono::duration<double>(t4 - t3).count();
    const double emptyingAsks = std::chrono::duration<double>(t5 - t4).count();
    std::printf("perf_one_sided: %d add+cancel pairs in %.4fs (budget %.1fs), %d bestAsk() on the empty side in "
                "%.4fs (budget %.1fs)\n",
                kPairs, pairs, kPairBudget, kQueries, queries, kQueryBudget);
    std::printf("perf_one_sided: %d add+cancel pairs emptying the bid side in %.4fs, emptying the ask side in "
                "%.4fs (budget %.1fs each)\n",
                kPairs, emptyingBids, emptyingAsks, kPairBudget);
    if (!ok || empty != kQueries || book.orderCount() != 1 || book.bestBid() != 5'000'000
        || bidOnly.orderCount() != 0 || bidOnly.bestBid().has_value() || askOnly.orderCount() != 0
        || askOnly.bestAsk().has_value()) {
        std::printf("FAIL: wrong results\n");
        return 1;
    }
    if (pairs > kPairBudget || queries > kQueryBudget || emptyingBids > kPairBudget || emptyingAsks > kPairBudget) {
        std::printf("FAIL: the one-sided book is far slower than expected (empty-side rescan?)\n");
        return 1;
    }
    return 0;
#endif
}
