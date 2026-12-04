// Differential/fuzz test: generates random operation sequences and applies
// each one, in lockstep, to both OrderBook (the simple, obviously-correct
// std::map-based reference) and FastOrderBook (the optimized engine). After
// every single operation it compares trades, best bid/ask, and full book
// depth between the two. Any divergence is a real bug -- there's no
// approximation here, the two engines are specified to behave identically.
//
// Besides well-formed orders it deliberately sends invalid ones (an id that
// is still resting, a zero quantity) and reuses ids of orders that already
// filled or were canceled: both engines must accept or reject exactly the
// same orders, and a rejected order must leave both books untouched.
//
// Usage: differential_test [numSeeds] [opsPerSeed]   (defaults: 5000 800)

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <cstdint>
#include <iostream>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace orderbook;

namespace {

enum class OpKind { LimitBuy, LimitSell, MarketBuy, MarketSell, Cancel, Reduce, AdvanceDay };

struct Op {
    OpKind      kind;
    OrderId     id;
    Price       price;
    Quantity    qty;
    TimeInForce tif = TimeInForce::GoodTillCancel;
};

Op generateBaseOp(std::mt19937_64& rng, OrderId& nextId, std::vector<OrderId>& issuedLimitIds, Price minP, Price maxP) {
    std::uniform_int_distribution<int> kindDist(0, 99);
    std::uniform_int_distribution<long long> priceDist(minP, maxP - 1);
    std::uniform_int_distribution<unsigned long long> qtyDist(1, 50);
    std::uniform_int_distribution<unsigned long long> reduceQtyDist(0, 50); // include 0 to hit the reject-zero path

    int r = kindDist(rng);

    // 24%+24% GTC, 7%+7% FillAndKill, 3%+3% FillOrKill, 7%+7% GoodForDay,
    // 5%+5% market, 3% cancel, 3% reduce, 2% advance to the next day.
    if (r < 24) {
        Op op{OpKind::LimitBuy, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::GoodTillCancel};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 48) {
        Op op{OpKind::LimitSell, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::GoodTillCancel};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 55) {
        Op op{OpKind::LimitBuy, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::FillAndKill};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 62) {
        Op op{OpKind::LimitSell, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::FillAndKill};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 65) {
        Op op{OpKind::LimitBuy, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::FillOrKill};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 68) {
        Op op{OpKind::LimitSell, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::FillOrKill};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 75) {
        Op op{OpKind::LimitBuy, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::GoodForDay};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 82) {
        Op op{OpKind::LimitSell, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng)),
              TimeInForce::GoodForDay};
        issuedLimitIds.push_back(op.id);
        return op;
    }
    if (r < 87) {
        return Op{OpKind::MarketBuy, nextId++, 0, static_cast<Quantity>(qtyDist(rng))};
    }
    if (r < 92) {
        return Op{OpKind::MarketSell, nextId++, 0, static_cast<Quantity>(qtyDist(rng))};
    }
    if (r < 98) {
        if (issuedLimitIds.empty()) {
            // nothing to cancel/reduce yet -- fall back to creating an order
            Op op{OpKind::LimitBuy, nextId++, static_cast<Price>(priceDist(rng)), static_cast<Quantity>(qtyDist(rng))};
            issuedLimitIds.push_back(op.id);
            return op;
        }
        std::uniform_int_distribution<size_t> pick(0, issuedLimitIds.size() - 1);
        OrderId target = issuedLimitIds[pick(rng)];
        if (r < 96) {
            return Op{OpKind::Cancel, target, 0, 0};
        }
        return Op{OpKind::Reduce, target, 0, static_cast<Quantity>(reduceQtyDist(rng))};
    }
    // r in [98, 100): advance to the next day -- needs no target id at all
    return Op{OpKind::AdvanceDay, 0, 0, 0};
}

// Wraps generateBaseOp with the adversarial cases: ~6% of new orders reuse
// an earlier id (which is rejected if that order is still resting, accepted
// if it has gone), ~1% carry a zero quantity (always rejected).
Op generateOp(std::mt19937_64& rng, OrderId& nextId, std::vector<OrderId>& issuedLimitIds, Price minP, Price maxP) {
    Op op = generateBaseOp(rng, nextId, issuedLimitIds, minP, maxP);
    const bool isNewOrder = op.kind == OpKind::LimitBuy || op.kind == OpKind::LimitSell ||
                            op.kind == OpKind::MarketBuy || op.kind == OpKind::MarketSell;
    if (!isNewOrder) return op;

    std::uniform_int_distribution<int> pct(0, 99);
    if (pct(rng) < 6 && issuedLimitIds.size() > 1) {
        std::uniform_int_distribution<size_t> pick(0, issuedLimitIds.size() - 2); // not the one just issued
        op.id = issuedLimitIds[pick(rng)];
    }
    if (pct(rng) < 1) {
        op.qty = 0;
    }
    return op;
}

// Result of submitting a new order: the trades, or nullopt if the engine
// rejected it with std::invalid_argument.
using Submission = std::optional<std::vector<Trade>>;

template <typename Fn>
Submission submit(Fn&& fn) {
    try {
        auto trades = fn();
        return std::vector<Trade>(trades.begin(), trades.end());
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

bool tradesMatch(const Submission& ra, const Submission& rb) {
    if (ra.has_value() != rb.has_value()) {
        std::cerr << "accept/reject mismatch (reference " << (ra ? "accepted" : "rejected") << ", fast "
                  << (rb ? "accepted" : "rejected") << ")\n";
        return false;
    }
    if (!ra) return true; // both rejected
    const auto& a = *ra;
    const auto& b = *rb;
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].restingOrderId != b[i].restingOrderId) return false;
        if (a[i].incomingOrderId != b[i].incomingOrderId) return false;
        if (a[i].price != b[i].price) return false;
        if (a[i].quantity != b[i].quantity) return false;
    }
    return true;
}

bool levelsMatch(const std::vector<BookLevel>& a, const std::vector<BookLevel>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].price != b[i].price) return false;
        if (a[i].totalQuantity != b[i].totalQuantity) return false;
        if (a[i].orderCount != b[i].orderCount) return false;
    }
    return true;
}

void dumpOp(const Op& op) {
    static const char* names[] = {"LimitBuy", "LimitSell", "MarketBuy", "MarketSell", "Cancel", "Reduce", "AdvanceDay"};
    static const char* tifNames[] = {"GTC", "FAK", "FOK", "GFD"};
    std::cerr << "  op: " << names[static_cast<int>(op.kind)]
              << " id=" << op.id << " price=" << op.price << " qty=" << op.qty
              << " tif=" << tifNames[static_cast<int>(op.tif)] << "\n";
}

bool compareState(const OrderBook& ref, const FastOrderBook& fast, uint64_t seed, int opIndex) {
    if (ref.bestBid() != fast.bestBid()) {
        std::cerr << "seed " << seed << " op " << opIndex << ": bestBid mismatch\n";
        return false;
    }
    if (ref.bestAsk() != fast.bestAsk()) {
        std::cerr << "seed " << seed << " op " << opIndex << ": bestAsk mismatch\n";
        return false;
    }
    if (ref.orderCount() != fast.orderCount()) {
        std::cerr << "seed " << seed << " op " << opIndex << ": orderCount mismatch ("
                  << ref.orderCount() << " vs " << fast.orderCount() << ")\n";
        return false;
    }
    if (!levelsMatch(ref.bidLevels(10000), fast.bidLevels(10000))) {
        std::cerr << "seed " << seed << " op " << opIndex << ": bid levels mismatch\n";
        return false;
    }
    if (!levelsMatch(ref.askLevels(10000), fast.askLevels(10000))) {
        std::cerr << "seed " << seed << " op " << opIndex << ": ask levels mismatch\n";
        return false;
    }
    return true;
}

bool applyAndCompare(OrderBook& ref, FastOrderBook& fast, const Op& op, uint64_t seed, int opIndex) {
    switch (op.kind) {
        case OpKind::LimitBuy: {
            auto rt = submit([&] { return ref.addLimitOrder(op.id, Side::Buy, op.price, op.qty, op.tif); });
            auto ft = submit([&] { return fast.addLimitOrder(op.id, Side::Buy, op.price, op.qty, op.tif); });
            if (!tradesMatch(rt, ft)) { std::cerr << "trade mismatch\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::LimitSell: {
            auto rt = submit([&] { return ref.addLimitOrder(op.id, Side::Sell, op.price, op.qty, op.tif); });
            auto ft = submit([&] { return fast.addLimitOrder(op.id, Side::Sell, op.price, op.qty, op.tif); });
            if (!tradesMatch(rt, ft)) { std::cerr << "trade mismatch\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::MarketBuy: {
            auto rt = submit([&] { return ref.addMarketOrder(op.id, Side::Buy, op.qty); });
            auto ft = submit([&] { return fast.addMarketOrder(op.id, Side::Buy, op.qty); });
            if (!tradesMatch(rt, ft)) { std::cerr << "trade mismatch\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::MarketSell: {
            auto rt = submit([&] { return ref.addMarketOrder(op.id, Side::Sell, op.qty); });
            auto ft = submit([&] { return fast.addMarketOrder(op.id, Side::Sell, op.qty); });
            if (!tradesMatch(rt, ft)) { std::cerr << "trade mismatch\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::Cancel: {
            bool r = ref.cancelOrder(op.id);
            bool f = fast.cancelOrder(op.id);
            if (r != f) { std::cerr << "cancel result mismatch (" << r << " vs " << f << ")\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::Reduce: {
            bool r = ref.reduceOrder(op.id, op.qty);
            bool f = fast.reduceOrder(op.id, op.qty);
            if (r != f) { std::cerr << "reduce result mismatch (" << r << " vs " << f << ")\n"; dumpOp(op); return false; }
            break;
        }
        case OpKind::AdvanceDay: {
            size_t rp = ref.advanceToNextDay();
            size_t fp = fast.advanceToNextDay();
            if (rp != fp) {
                std::cerr << "advanceToNextDay pruned-count mismatch (" << rp << " vs " << fp << ")\n";
                dumpOp(op);
                return false;
            }
            if (ref.currentDay() != fast.currentDay()) {
                std::cerr << "currentDay mismatch (" << ref.currentDay() << " vs " << fast.currentDay() << ")\n";
                return false;
            }
            break;
        }
    }
    return compareState(ref, fast, seed, opIndex);
}

} // namespace

int main(int argc, char** argv) {
    const int numSeeds   = argc > 1 ? std::stoi(argv[1]) : 5000;
    const int opsPerSeed = argc > 2 ? std::stoi(argv[2]) : 800;
    constexpr Price minP = 0;
    constexpr Price maxP = 20000;

    int failures = 0;
    long long totalOps = 0;

    for (int s = 0; s < numSeeds; ++s) {
        uint64_t seed = static_cast<uint64_t>(s) * 0x9E3779B97F4A7C15ULL + 12345;
        std::mt19937_64 rng(seed);

        OrderBook ref("DIFF");
        FastOrderBook fast("DIFF", minP, maxP, 512, static_cast<size_t>(opsPerSeed) + 10);

        OrderId nextId = 1;
        std::vector<OrderId> issuedLimitIds;

        bool ok = true;
        for (int i = 0; i < opsPerSeed && ok; ++i) {
            Op op = generateOp(rng, nextId, issuedLimitIds, minP, maxP);
            ok = applyAndCompare(ref, fast, op, seed, i);
            ++totalOps;
        }

        if (!ok) {
            std::cerr << "SEED " << seed << " (index " << s << ") DIVERGED\n";
            ++failures;
        }
    }

    if (failures == 0) {
        std::cout << "differential test: " << numSeeds << " seeds x " << opsPerSeed
                  << " ops (" << totalOps << " total) -- all matched the reference engine\n";
    } else {
        std::cout << failures << " / " << numSeeds << " seed(s) diverged\n";
    }

    return failures == 0 ? 0 : 1;
}
