// torn_touch_test -- FastOrderBook::publishedTouch() must hand a reader thread
// a consistent {bid, ask} pair while the owning thread keeps changing the book.
//
// The writer cycles through three states, none of them crossed:
//   bid 99 / ask 100   (initial book: bid 99, asks 100 and 102)
//   bid 101 / ask 102  (a buy at 101 takes the ask at 100 and rests at 101)
//   bid 99 / ask 102   (that buy is canceled)
//   bid 99 / ask 100   (the ask at 100 is re-added)
// A reader thread polls publishedTouch() and counts every snapshot that is
// crossed (bid >= ask) or is not one of those three pairs; both counts must
// be 0. With two independent atomics (v1), readers saw 1,000-500,000 crossed
// pairs such as 101/100 per run. The reader must also observe both 99/100 and
// 101/102, which shows the run was not vacuous.
//
// Every shared access is an atomic inside FastOrderBook, so the test is also
// meant to run under ThreadSanitizer.
//
// Usage: torn_touch_test [minCycles] [maxSeconds]
//   The writer runs at least minCycles cycles (default 2,000,000; 200,000 when
//   ORDERBOOK_CHECK_INVARIANTS re-checks the book after every call), or stops
//   earlier once maxSeconds (default 10) have passed -- slow or sanitized
//   builds -- provided the reader has seen both states. It keeps going, up to
//   6 x maxSeconds, until the reader has.

#include "orderbook/fast_order_book.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace orderbook;

namespace {

#ifdef ORDERBOOK_CHECK_INVARIANTS
constexpr long long kDefaultCycles = 200'000;
#else
constexpr long long kDefaultCycles = 2'000'000;
#endif

bool parsePositive(const char* s, long long& out) {
    char* end = nullptr;
    const long long v = std::strtoll(s, &end, 10);
    if (end == s || *end != '\0' || v <= 0) return false;
    out = v;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    long long minCycles = kDefaultCycles;
    long long maxSeconds = 10;
    if ((argc > 1 && !parsePositive(argv[1], minCycles)) || (argc > 2 && !parsePositive(argv[2], maxSeconds)) || argc > 3) {
        std::fprintf(stderr, "usage: torn_touch_test [minCycles] [maxSeconds]\n");
        return 2;
    }

    FastOrderBook book("X", 0, 1000, 64, 100);
    (void)book.addLimitOrder(1, Side::Buy, 99, 10);
    (void)book.addLimitOrder(2, Side::Sell, 100, 20);
    (void)book.addLimitOrder(3, Side::Sell, 102, 10);

    std::atomic<bool> stop{false};
    std::atomic<bool> sawLow{false};   // 99/100
    std::atomic<bool> sawHigh{false};  // 101/102
    long long reads = 0, crossed = 0, unknown = 0;
    FastOrderBook::Touch firstBad{0, 0};

    std::thread reader([&] {
        long long r = 0, c = 0, u = 0;
        bool low = false, high = false;
        while (!stop.load(std::memory_order_relaxed)) {
            const FastOrderBook::Touch t = book.publishedTouch();
            ++r;
            const bool isLow = t.bid == 99 && t.ask == 100;
            const bool isHigh = t.bid == 101 && t.ask == 102;
            const bool isMid = t.bid == 99 && t.ask == 102;
            if (t.bid != FastOrderBook::kNoPrice && t.ask != FastOrderBook::kNoPrice && t.bid >= t.ask) ++c;
            if (!isLow && !isHigh && !isMid) {
                if (u == 0) firstBad = t;
                ++u;
            }
            if (isLow && !low) {
                low = true;
                sawLow.store(true, std::memory_order_relaxed);
            }
            if (isHigh && !high) {
                high = true;
                sawHigh.store(true, std::memory_order_relaxed);
            }
        }
        reads = r;
        crossed = c;
        unknown = u;
    });

    const auto start = std::chrono::steady_clock::now();
    auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
    long long cycles = 0;
    long long writerCrossed = 0;
    for (;;) {
        (void)book.addLimitOrder(4, Side::Buy, 101, 40); // takes 20 @ 100, rests 20 @ 101 -> 101/102
        if (*book.bestBid() >= *book.bestAsk()) ++writerCrossed;
        (void)book.cancelOrder(4);                         // -> 99/102
        (void)book.addLimitOrder(2, Side::Sell, 100, 20);  // -> 99/100
        if (*book.bestBid() >= *book.bestAsk()) ++writerCrossed;
        ++cycles;
        if ((cycles & 1023) != 0) continue;
        const bool bothSeen = sawLow.load(std::memory_order_relaxed) && sawHigh.load(std::memory_order_relaxed);
        const double t = seconds();
        if (bothSeen && (cycles >= minCycles || t >= static_cast<double>(maxSeconds))) break;
        if (t >= 6.0 * static_cast<double>(maxSeconds)) break; // the reader never got both: fail below
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();

    const bool both = sawLow.load() && sawHigh.load();
    std::printf("torn touch test: %lld writer cycles, %lld reader snapshots in %.1fs; crossed=%lld unknown=%lld "
                "saw 99/100=%s saw 101/102=%s\n",
                cycles, reads, seconds(), crossed, unknown, sawLow.load() ? "yes" : "no", sawHigh.load() ? "yes" : "no");
    bool ok = true;
    if (writerCrossed != 0) {
        std::printf("FAIL: the book itself was crossed %lld times\n", writerCrossed);
        ok = false;
    }
    if (crossed != 0 || unknown != 0) {
        std::printf("FAIL: the reader saw pairs the book was never in (first: bid=%lld ask=%lld)\n",
                    static_cast<long long>(firstBad.bid), static_cast<long long>(firstBad.ask));
        ok = false;
    }
    if (!both) {
        std::printf("FAIL: the reader did not observe both states, so the run proves nothing\n");
        ok = false;
    }
    try {
        book.checkInvariants(true);
    } catch (const std::exception& e) {
        std::printf("FAIL: %s\n", e.what());
        ok = false;
    }
    return ok ? 0 : 1;
}
