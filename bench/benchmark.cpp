// benchmark.cpp -- throughput / latency benchmark for both matching engines.
//
// Design
// ------
// 1. Op streams are generated ONCE per workload, ahead of time, from a fixed
//    seed (0xC0FFEE, std::mt19937_64), by driving a shadow reference
//    OrderBook, so the generator knows which ids are actually resting:
//    cancels target real resting orders, sweeps are sized from real depth and
//    FOK orders are sized around real available liquidity. The SAME op vector
//    is replayed against every engine, so both engines do identical work.
// 2. Each workload has an untimed warm-up prefix (book pre-population) and a
//    timed body.
// 3. Throughput: the timed body is replayed with no per-op instrumentation and
//    timed end to end with std::chrono::steady_clock. One discarded rep plus
//    `reps` reps, each on a fresh book; reports the median and the best.
// 4. Latency (x86-64 only; compiled out elsewhere): a separate replay times
//    each op with __rdtscp pairs, converted to ns with a ratio calibrated
//    against steady_clock over the whole replay, minus the median cost of an
//    empty pair. Reports p50/p99/p99.9/max overall and per op kind, so a rare
//    expensive kind (sweeps) is not hidden in the mix.
// 5. A checksum (trade count, traded quantity, xor-fold of resting ids and
//    prices, no-trade count, successful cancels) is folded from every result,
//    so nothing can be optimized away, and the two engines' checksums are
//    compared: a mismatch aborts with exit code 3. That makes every run a
//    cheap differential check at scale too.
//
// Usage: benchmark [workload|all] [reps] [opsScale] [opts]
//   workload  mix churn sweep fok mixwide sparse onesided all   (default all)
//   reps      timed repetitions per engine                     (default 5)
//   opsScale  multiplies the 1,000,000-op base size            (default 1.0)
//   opts      comma-separated: nolat     skip the latency pass
//                              fastonly  A/B mode, FastOrderBook only
//                              refonly   A/B mode, OrderBook only
//   CI smoke: benchmark all 1 0.05 nolat
//
// A/B comparisons (e.g. a change against v1): build the benchmark from both
// trees, then INTERLEAVE the two binaries so machine noise hits both equally,
// and compare the median of the per-round medians, e.g. 7 rounds:
//   for i in 1 2 3 4 5 6 7; do
//     ./benchmark_A mix 5 1 nolat,fastonly; ./benchmark_B mix 5 1 nolat,fastonly
//   done
// On a noisy machine, pin each run to one core at high priority (Linux:
// taskset -c 2 nice -n -5 ./benchmark_A ...; Windows cmd:
// start /b /wait /high /affinity 4 benchmark_A.exe ...): unpinned medians
// can swing by 2x between rounds.
// A/B mode prints the engine's checksum; it must be identical across A and B
// unless the change is meant to alter matching results.

#include "orderbook/engine.h"
#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <vector>

#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#define ORDERBOOK_BENCH_HAVE_TSC 1
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
#include <x86intrin.h>
#define ORDERBOOK_BENCH_HAVE_TSC 1
#endif

using namespace orderbook;
using Clock = std::chrono::steady_clock;

namespace {

enum class K : uint8_t { Add, Market, Cancel, Reduce, NumKinds };
#ifdef ORDERBOOK_BENCH_HAVE_TSC // only the latency report uses these
const char* const kKindName[] = {"add", "market", "cancel", "reduce"};
constexpr size_t kMaxTags = 4;
#endif

struct Op {
    K           kind;
    Side        side;
    TimeInForce tif;
    uint8_t     tag; // workload-specific sub-kind for reporting (0 = plain)
    OrderId     id;
    Price       price;
    Quantity    qty;
};

struct Workload {
    std::string name;
    std::vector<Op> ops;
    size_t warm = 0; // ops [0, warm) are untimed pre-population
    Price minP = 0, maxP = 100000;
    size_t maxId = 0;
    std::vector<std::string> tagNames; // tag -> label
};

Quantity q(int v) { return static_cast<Quantity>(v); }

// ---------------------------------------------------------------------------
// Generator: shadow reference book + live-id set with O(1) random removal.
struct Shadow {
    OrderBook book{"GEN"};
    std::vector<OrderId> live;
    std::vector<int64_t> pos;  // id -> index in live, -1 = not live
    std::vector<Quantity> rem; // id -> remaining qty
    OrderId nextId = 0;
    Workload* w;

    Shadow(Workload* wl, size_t maxIds) : pos(maxIds, -1), rem(maxIds, 0), w(wl) {}

    void addLive(OrderId id, Quantity qty) {
        pos[id] = static_cast<int64_t>(live.size());
        live.push_back(id);
        rem[id] = qty;
    }
    void delLive(OrderId id) {
        const int64_t p = pos[id];
        if (p < 0) return;
        const OrderId last = live.back();
        live[static_cast<size_t>(p)] = last;
        pos[last] = p;
        live.pop_back();
        pos[id] = -1;
        rem[id] = 0;
    }
    void applyTrades(const std::vector<Trade>& ts) {
        for (const Trade& t : ts) {
            rem[t.restingOrderId] -= t.quantity;
            if (rem[t.restingOrderId] == 0) delLive(t.restingOrderId);
        }
    }
    void limit(Side s, Price p, Quantity qty, TimeInForce tif = TimeInForce::GoodTillCancel, uint8_t tag = 0) {
        const OrderId id = nextId++;
        w->ops.push_back(Op{K::Add, s, tif, tag, id, p, qty});
        auto ts = book.addLimitOrder(id, s, p, qty, tif);
        applyTrades(ts);
        Quantity filled = 0;
        for (const Trade& t : ts) filled += t.quantity;
        if ((tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay) && filled < qty) {
            addLive(id, qty - filled);
        }
    }
    void market(Side s, Quantity qty, uint8_t tag = 0) {
        const OrderId id = nextId++;
        w->ops.push_back(Op{K::Market, s, TimeInForce::FillAndKill, tag, id, 0, qty});
        applyTrades(book.addMarketOrder(id, s, qty));
    }
    void cancel(OrderId id, uint8_t tag = 0) {
        w->ops.push_back(Op{K::Cancel, Side::Buy, TimeInForce::GoodTillCancel, tag, id, 0, 0});
        (void)book.cancelOrder(id);
        delLive(id);
    }
    void cancelRandom(std::mt19937_64& rng, uint8_t tag = 0) {
        if (live.empty()) return;
        cancel(live[static_cast<size_t>(rng() % live.size())], tag);
    }
};

Price clampP(Price p, Price lo, Price hi) { return std::max(lo, std::min(hi - 1, p)); }
Price smallOffset(std::mt19937_64& rng, uint64_t n) { return static_cast<Price>(rng() % n); }

// mix: 60% passive adds clustered near the touch, 30% cancels of random
// resting orders, 10% marketable (half market, half crossing GTC limit).
Workload genMix(size_t n, uint64_t seed, Price minP, Price maxP, const char* name) {
    Workload w;
    w.name = name;
    w.minP = minP;
    w.maxP = maxP;
    w.tagNames = {"passive", "marketable"};
    Shadow sh(&w, n + 20000 + 16);
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> U(0, 1);
    std::geometric_distribution<int> dist(0.2); // mean 4 ticks from the touch
    std::uniform_int_distribution<int> qd(1, 100);
    const Price anchor = minP + (maxP - minP) / 2;
    auto ref = [&](Side s) -> Price {
        auto b = sh.book.bestBid();
        auto a = sh.book.bestAsk();
        if (s == Side::Buy) return a ? *a : (b ? *b + 1 : anchor + 1);
        return b ? *b : (a ? *a - 1 : anchor - 1);
    };
    for (int i = 0; i < 10000; ++i) { // warm: 10k passive orders around the anchor
        const Side s = (i & 1) ? Side::Buy : Side::Sell;
        const Price p = s == Side::Buy ? anchor - 1 - dist(rng) : anchor + 1 + dist(rng);
        sh.limit(s, clampP(p, minP, maxP), q(qd(rng)));
    }
    w.warm = w.ops.size();
    while (w.ops.size() < w.warm + n) {
        const double r = U(rng);
        const Side s = U(rng) < 0.5 ? Side::Buy : Side::Sell;
        if (r < 0.60) {
            const Price p = s == Side::Buy ? ref(Side::Buy) - 1 - dist(rng) : ref(Side::Sell) + 1 + dist(rng);
            sh.limit(s, clampP(p, minP, maxP), q(qd(rng)), TimeInForce::GoodTillCancel, 0);
        } else if (r < 0.90) {
            sh.cancelRandom(rng, 0);
        } else if (U(rng) < 0.5) {
            sh.market(s, q(qd(rng)) * 2, 1);
        } else {
            const Price p = s == Side::Buy ? ref(Side::Buy) + smallOffset(rng, 3) : ref(Side::Sell) - smallOffset(rng, 3);
            sh.limit(s, clampP(p, minP, maxP), q(qd(rng)) * 2, TimeInForce::GoodTillCancel, 1);
        }
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen %s] ops=%zu warm=%zu final live=%zu\n", name, w.ops.size(), w.warm, sh.live.size());
    return w;
}

// churn: pure add/cancel around a fixed mid with ~L live orders; never crosses.
Workload genChurn(size_t n, uint64_t seed, size_t L, Price minP, Price maxP) {
    Workload w;
    w.name = "churn";
    w.minP = minP;
    w.maxP = maxP;
    Shadow sh(&w, n + L + 16);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> off(1, 50), qd(1, 100);
    const Price mid = minP + (maxP - minP) / 2;
    for (size_t i = 0; i < L; ++i) {
        const Side s = (i & 1) ? Side::Buy : Side::Sell;
        sh.limit(s, s == Side::Buy ? mid - off(rng) : mid + off(rng), q(qd(rng)));
    }
    w.warm = w.ops.size();
    while (w.ops.size() < w.warm + n) {
        const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
        sh.limit(s, s == Side::Buy ? mid - off(rng) : mid + off(rng), q(qd(rng)));
        sh.cancelRandom(rng);
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen churn] ops=%zu warm=%zu final live=%zu\n", w.ops.size(), w.warm, sh.live.size());
    return w;
}

// sweep: deep book (levelsPerSide x ordersPerLevel each side), then large
// market orders that clear `sweepLevels` levels, each followed by refilling
// the swept levels so depth stays constant.
Workload genSweep(size_t n, uint64_t seed, int levelsPerSide, int ordersPerLevel, int sweepLevels) {
    Workload w;
    w.name = "sweep";
    w.minP = 0;
    w.maxP = 100000;
    w.tagNames = {"refill", "SWEEP"};
    const size_t est = static_cast<size_t>(levelsPerSide) * static_cast<size_t>(ordersPerLevel) * 2 + n + 200000;
    Shadow sh(&w, est);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> qd(1, 100);
    const Price mid = 50000;
    for (int l = 0; l < levelsPerSide; ++l) {
        for (int k = 0; k < ordersPerLevel; ++k) {
            sh.limit(Side::Sell, mid + 1 + l, q(qd(rng)));
            sh.limit(Side::Buy, mid - 1 - l, q(qd(rng)));
        }
    }
    w.warm = w.ops.size();
    bool buy = true;
    while (w.ops.size() < w.warm + n) {
        const Side s = buy ? Side::Buy : Side::Sell;
        auto lv = buy ? sh.book.askLevels(static_cast<size_t>(sweepLevels)) : sh.book.bidLevels(static_cast<size_t>(sweepLevels));
        Quantity total = 0;
        for (const BookLevel& l : lv) total += l.totalQuantity;
        sh.market(s, total, 1);
        const Side rs = buy ? Side::Sell : Side::Buy;
        for (const BookLevel& l : lv) {
            for (int k = 0; k < ordersPerLevel; ++k) sh.limit(rs, l.price, q(qd(rng)), TimeInForce::GoodTillCancel, 0);
        }
        buy = !buy;
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen sweep] ops=%zu warm=%zu final live=%zu\n", w.ops.size(), w.warm, sh.live.size());
    return w;
}

// fok: deep queues of small orders. Each step sends a FOK limit priced
// k = 1..8 levels through the touch: 70% ask for more than those k levels
// hold (rejected after a full feasibility scan, the worst case), 30% are
// small and fill. Every resting order a FOK consumes is replaced at the same
// price so depth stays constant.
Workload genFok(size_t n, uint64_t seed, int levelsPerSide, int ordersPerLevel) {
    Workload w;
    w.name = "fok";
    w.minP = 0;
    w.maxP = 100000;
    w.tagNames = {"refill", "FOK"};
    const size_t est = static_cast<size_t>(levelsPerSide) * static_cast<size_t>(ordersPerLevel) * 2 + n + 200000;
    Shadow sh(&w, est);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> qd(1, 20);
    std::uniform_real_distribution<double> U(0, 1);
    const Price mid = 50000;
    for (int l = 0; l < levelsPerSide; ++l) {
        for (int k = 0; k < ordersPerLevel; ++k) {
            sh.limit(Side::Sell, mid + 1 + l, q(qd(rng)));
            sh.limit(Side::Buy, mid - 1 - l, q(qd(rng)));
        }
    }
    w.warm = w.ops.size();
    while (w.ops.size() < w.warm + n) {
        const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
        const size_t k = 1 + static_cast<size_t>(rng() % 8);
        auto lv = s == Side::Buy ? sh.book.askLevels(k) : sh.book.bidLevels(k);
        if (lv.empty()) {
            std::printf("fok: book drained\n");
            std::exit(4);
        }
        Quantity avail = 0;
        for (const BookLevel& l : lv) avail += l.totalQuantity;
        const Quantity qty = U(rng) < 0.7
                                 ? avail + 1 + static_cast<Quantity>(U(rng) * static_cast<double>(avail) * 0.5)
                                 : static_cast<Quantity>(1 + rng() % 30);
        const OrderId id = sh.nextId++;
        w.ops.push_back(Op{K::Add, s, TimeInForce::FillOrKill, 1, id, lv.back().price, qty});
        auto ts = sh.book.addLimitOrder(id, s, lv.back().price, qty, TimeInForce::FillOrKill);
        std::vector<Price> refill;
        for (const Trade& t : ts) {
            sh.rem[t.restingOrderId] -= t.quantity;
            if (sh.rem[t.restingOrderId] == 0) {
                sh.delLive(t.restingOrderId);
                refill.push_back(t.price);
            }
        }
        const Side rs = s == Side::Buy ? Side::Sell : Side::Buy;
        for (Price p : refill) sh.limit(rs, p, q(qd(rng)), TimeInForce::GoodTillCancel, 0);
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen fok] ops=%zu warm=%zu final live=%zu\n", w.ops.size(), w.warm, sh.live.size());
    return w;
}

// onesided-wide: only bids rest (the ask side stays permanently empty) on the
// CLI's wide ladder, add/cancel churn.
Workload genOneSided(size_t n, uint64_t seed, size_t L, Price minP, Price maxP) {
    Workload w;
    w.name = "onesided-wide";
    w.minP = minP;
    w.maxP = maxP;
    Shadow sh(&w, n + L + 16);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> off(1, 50), qd(1, 100);
    const Price mid = minP + (maxP - minP) / 2;
    for (size_t i = 0; i < L; ++i) sh.limit(Side::Buy, mid - off(rng), q(qd(rng)));
    w.warm = w.ops.size();
    while (w.ops.size() < w.warm + n) {
        sh.limit(Side::Buy, mid - off(rng), q(qd(rng)));
        sh.cancelRandom(rng);
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen onesided-wide] ops=%zu warm=%zu final live=%zu\n", w.ops.size(), w.warm, sh.live.size());
    return w;
}

// sparse-wide: ~levelsPerSide levels per side scattered over each half of a
// wide ladder; each step either clears the best level on one side with a
// market order (forcing a search for the next, far-away level) or adds a
// passive order at a random price in that side's half.
Workload genSparse(size_t n, uint64_t seed, int levelsPerSide, Price minP, Price maxP) {
    Workload w;
    w.name = "sparse-wide";
    w.minP = minP;
    w.maxP = maxP;
    w.tagNames = {"passive", "CLEAR-LEVEL"};
    Shadow sh(&w, n + static_cast<size_t>(levelsPerSide) * 2 + 16);
    std::mt19937_64 rng(seed);
    const Price mid = minP + (maxP - minP) / 2;
    std::uniform_int_distribution<Price> bidP(minP, mid - 1), askP(mid + 1, maxP - 1);
    std::uniform_int_distribution<int> qd(1, 100);
    for (int i = 0; i < levelsPerSide; ++i) {
        sh.limit(Side::Buy, bidP(rng), q(qd(rng)));
        sh.limit(Side::Sell, askP(rng), q(qd(rng)));
    }
    w.warm = w.ops.size();
    while (w.ops.size() < w.warm + n) {
        const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
        if (rng() & 1) {
            auto lv = s == Side::Buy ? sh.book.askLevels(1) : sh.book.bidLevels(1);
            if (lv.empty()) continue;
            sh.market(s, lv[0].totalQuantity, 1);
        } else {
            sh.limit(s, s == Side::Buy ? bidP(rng) : askP(rng), q(qd(rng)), TimeInForce::GoodTillCancel, 0);
        }
    }
    w.maxId = sh.nextId + 1;
    std::printf("  [gen sparse-wide] ops=%zu warm=%zu final live=%zu\n", w.ops.size(), w.warm, sh.live.size());
    return w;
}

// ---------------------------------------------------------------------------
struct Sum {
    uint64_t trades = 0, qty = 0, x = 0, noTrade = 0, cancels = 0;
    bool operator==(const Sum&) const = default;
};

template <TradeRange R>
inline void fold(Sum& s, const R& ts) {
    if (ts.empty()) {
        s.noTrade++;
        return;
    }
    for (const Trade& t : ts) {
        s.trades++;
        s.qty += t.quantity;
        s.x ^= t.restingOrderId * 0x9E3779B97F4A7C15ULL + static_cast<uint64_t>(t.price);
    }
}

template <OrderEngine B>
inline void apply(B& b, const Op& op, Sum& s) {
    switch (op.kind) {
        case K::Add:    fold(s, b.addLimitOrder(op.id, op.side, op.price, op.qty, op.tif)); break;
        case K::Market: fold(s, b.addMarketOrder(op.id, op.side, op.qty)); break;
        case K::Cancel: s.cancels += b.cancelOrder(op.id) ? 1u : 0u; break;
        case K::Reduce: s.cancels += b.reduceOrder(op.id, op.qty) ? 1u : 0u; break;
        default: break;
    }
}

// Both engines are built in place (FastOrderBook holds atomics and is not
// movable), so make() returns a prvalue that is constructed directly.
struct Ref {
    static OrderBook make(const Workload&) { return OrderBook("B"); }
    static constexpr const char* name = "OrderBook";
};
struct Fast {
    static FastOrderBook make(const Workload& w) { return FastOrderBook("B", w.minP, w.maxP, size_t{1} << 16, w.maxId); }
    static constexpr const char* name = "FastOrderBook";
};

#ifdef ORDERBOOK_BENCH_HAVE_TSC
double percentile(std::vector<double>& v, double p) {
    if (v.empty()) return 0;
    const size_t k = std::min(v.size() - 1, static_cast<size_t>(p / 100.0 * static_cast<double>(v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

inline uint64_t tsc() {
    unsigned aux = 0;
    return __rdtscp(&aux);
}
#endif

template <class E>
Sum runThroughput(const Workload& w, int reps, std::vector<double>& mops) {
    Sum last;
    for (int r = 0; r < reps + 1; ++r) { // rep 0 = warm-up, discarded
        auto b = E::make(w);
        Sum s;
        for (size_t i = 0; i < w.warm; ++i) apply(b, w.ops[i], s);
        s = Sum{};
        const auto t0 = Clock::now();
        for (size_t i = w.warm; i < w.ops.size(); ++i) apply(b, w.ops[i], s);
        const auto t1 = Clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        if (r > 0) mops.push_back(static_cast<double>(w.ops.size() - w.warm) / sec / 1e6);
        if (r > 1 && !(s == last)) {
            std::printf("NONDETERMINISTIC CHECKSUM in %s\n", E::name);
            std::exit(2);
        }
        last = s;
    }
    return last;
}

template <class E>
void runLatency(const Workload& w) {
#ifdef ORDERBOOK_BENCH_HAVE_TSC
    std::vector<double> overheadSamples;
    overheadSamples.reserve(100000);
    for (int i = 0; i < 100000; ++i) {
        const uint64_t a = tsc();
        const uint64_t b = tsc();
        overheadSamples.push_back(static_cast<double>(b - a));
    }
    const double overhead = percentile(overheadSamples, 50);
    auto b = E::make(w);
    Sum s;
    for (size_t i = 0; i < w.warm; ++i) apply(b, w.ops[i], s);
    std::vector<uint32_t> ticks(w.ops.size() - w.warm);
    const auto c0 = Clock::now();
    const uint64_t r0 = tsc();
    for (size_t i = w.warm; i < w.ops.size(); ++i) {
        const uint64_t a = tsc();
        apply(b, w.ops[i], s);
        const uint64_t e = tsc();
        ticks[i - w.warm] = static_cast<uint32_t>(std::min<uint64_t>(e - a, 0xFFFFFFFFu));
    }
    const uint64_t r1 = tsc();
    const auto c1 = Clock::now();
    const double nsPerTick = std::chrono::duration<double, std::nano>(c1 - c0).count() / static_cast<double>(r1 - r0);
    std::vector<double> all;
    all.reserve(ticks.size());
    std::vector<std::vector<double>> byKind(static_cast<size_t>(K::NumKinds) * kMaxTags);
    for (size_t i = 0; i < ticks.size(); ++i) {
        const double ns = std::max(0.0, (static_cast<double>(ticks[i]) - overhead) * nsPerTick);
        all.push_back(ns);
        const Op& op = w.ops[w.warm + i];
        byKind[static_cast<size_t>(op.kind) * kMaxTags + op.tag].push_back(ns);
    }
    if (all.empty()) return;
    const double mx = *std::max_element(all.begin(), all.end());
    std::printf("    %-14s latency ns: p50 %7.0f  p99 %8.0f  p99.9 %9.0f  max %10.0f   (timer overhead %.0f ticks subtracted)\n",
                E::name, percentile(all, 50), percentile(all, 99), percentile(all, 99.9), mx, overhead);
    for (size_t k = 0; k < byKind.size(); ++k) {
        auto& v = byKind[k];
        if (v.empty()) continue;
        const size_t kind = k / kMaxTags, tag = k % kMaxTags;
        std::string label = kKindName[kind];
        if (tag < w.tagNames.size()) label += "/" + w.tagNames[tag];
        const double vmax = *std::max_element(v.begin(), v.end());
        std::printf("        %-18s n=%8zu p50 %7.0f p99 %8.0f p99.9 %9.0f max %10.0f\n", label.c_str(), v.size(),
                    percentile(v, 50), percentile(v, 99), percentile(v, 99.9), vmax);
    }
#else
    (void)w;
#endif
}

bool gFastOnly = false, gRefOnly = false;

void printChecksum(const char* engine, const Sum& s) {
    std::printf("%s checksum trades=%llu qty=%llu x=%llx notrade=%llu cancels=%llu", engine,
                static_cast<unsigned long long>(s.trades), static_cast<unsigned long long>(s.qty),
                static_cast<unsigned long long>(s.x), static_cast<unsigned long long>(s.noTrade),
                static_cast<unsigned long long>(s.cancels));
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
double best(const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()); }

void runWorkload(const Workload& w, int reps, bool latency) {
    std::printf("== %s  (timed ops %zu, ladder [%lld,%lld))\n", w.name.c_str(), w.ops.size() - w.warm,
                static_cast<long long>(w.minP), static_cast<long long>(w.maxP));
    if (gFastOnly || gRefOnly) {
        // A/B mode: one engine only; prints its checksum for cross-build comparison.
        std::vector<double> m;
        const Sum s = gFastOnly ? runThroughput<Fast>(w, reps, m) : runThroughput<Ref>(w, reps, m);
        std::printf("    AB %s %s median %.3f best %.3f Mops/s  ", gFastOnly ? "FastOrderBook" : "OrderBook",
                    w.name.c_str(), median(m), best(m));
        printChecksum("", s);
        std::printf("\n");
        if (latency) {
            if (gFastOnly) runLatency<Fast>(w);
            else runLatency<Ref>(w);
        }
        return;
    }
    std::vector<double> mr, mf;
    const Sum sr = runThroughput<Ref>(w, reps, mr);
    const Sum sf = runThroughput<Fast>(w, reps, mf);
    if (!(sr == sf)) {
        std::printf("CHECKSUM MISMATCH between engines in %s:\n    ", w.name.c_str());
        printChecksum("OrderBook", sr);
        std::printf("\n    ");
        printChecksum("FastOrderBook", sf);
        std::printf("\n");
        std::exit(3);
    }
    std::printf("    throughput Mops/s  OrderBook median %7.2f best %7.2f | FastOrderBook median %7.2f best %7.2f | "
                "speedup(median) %.2fx  [trades=%llu]\n",
                median(mr), best(mr), median(mf), best(mf), median(mf) / median(mr),
                static_cast<unsigned long long>(sr.trades));
    if (latency) {
        runLatency<Ref>(w);
        runLatency<Fast>(w);
    }
}

void usage() {
    std::printf("usage: benchmark [mix|churn|sweep|fok|mixwide|sparse|onesided|all] [reps] [opsScale] "
                "[nolat,fastonly,refonly]\n"
                "       (mix-wide, sparse-wide and onesided-wide, the names the results print, are accepted too)\n");
}

} // namespace

int main(int argc, char** argv) {
    std::string which = argc > 1 ? argv[1] : "all";
    // The display names the results print are accepted as aliases.
    if (which == "mix-wide") which = "mixwide";
    if (which == "sparse-wide") which = "sparse";
    if (which == "onesided-wide") which = "onesided";
    if (which == "-h" || which == "--help") {
        usage();
        return 0;
    }
    static const char* const kWorkloads[] = {"all", "mix", "churn", "sweep", "fok", "mixwide", "sparse", "onesided"};
    if (std::find_if(std::begin(kWorkloads), std::end(kWorkloads), [&](const char* n) { return which == n; })
        == std::end(kWorkloads)) {
        usage();
        return 2;
    }
    const int reps = argc > 2 ? std::atoi(argv[2]) : 5;
    const double scale = argc > 3 ? std::atof(argv[3]) : 1.0;
    const std::string opts = argc > 4 ? argv[4] : "";
    if (reps < 1 || !(scale > 0.0)) {
        usage();
        return 2;
    }
    const bool latency = opts.find("nolat") == std::string::npos;
    gFastOnly = opts.find("fastonly") != std::string::npos;
    gRefOnly = opts.find("refonly") != std::string::npos;
    const size_t N = std::max<size_t>(1, static_cast<size_t>(1'000'000 * scale));
    const uint64_t seed = 0xC0FFEE;
    auto want = [&](const char* n) { return which == "all" || which == n; };

    if (want("mix"))      runWorkload(genMix(N, seed, 0, 100000, "mix"), reps, latency);
    if (want("churn"))    runWorkload(genChurn(N, seed, 10000, 0, 100000), reps, latency);
    if (want("sweep"))    runWorkload(genSweep(N / 2, seed, 1000, 20, 50), reps, latency);
    if (want("fok"))      runWorkload(genFok(N, seed, 200, 50), reps, latency);
    // the CLI's own ladder: [1, 1000000)
    if (want("mixwide"))  runWorkload(genMix(N, seed, 1, 1000000, "mix-wide"), reps, latency);
    if (want("sparse"))   runWorkload(genSparse(N, seed, 100, 1, 1000000), reps, latency);
    if (want("onesided")) runWorkload(genOneSided(std::max<size_t>(1, N / 4), seed, 1000, 1, 1000000), reps, latency);
    if (!gFastOnly && !gRefOnly) std::printf("benchmark: all checksums matched across engines\n");
    return 0;
}
