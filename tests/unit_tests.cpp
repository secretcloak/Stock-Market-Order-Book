// Unit tests for both matching engines.
//
// Every behavioural scenario is written once, as a template over the engine
// type, and run against both OrderBook (reference) and FastOrderBook
// (optimized) -- the two are specified to behave identically, so there is no
// reason to maintain two copies of the same test. The templated FastOrderBook
// uses the ladder [-50'000, 150'000), so every shared test also runs with a
// non-zero, negative minPrice. Scenarios that are asymmetric by nature (FAK,
// FOK, GFD) take the aggressor's side as a parameter and run mirrored for
// both sides. Engine-specific behaviour (FastOrderBook's bounds checks,
// ladder edges and published touch price) is tested separately, and the
// invariant checker is tested by corrupting each engine's private state
// through InvariantTestAccess.
//
// CHECK is a plain function-style macro, not assert(): it keeps working in
// Release / -DNDEBUG builds instead of silently compiling away. Failures are
// printed as "file:line: expr" so IDEs can jump to them.

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

// The CLI's parsing/formatting helpers (header-only, so they are testable).
#include "../apps/cli_format.h"

#include <cstdint>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace orderbook;

// BF2: OrderBook is move-only (a copy would share std::list iterators with
// its source); FastOrderBook is pinned in place by its atomics.
static_assert(!std::is_copy_constructible_v<OrderBook> && !std::is_copy_assignable_v<OrderBook>);
static_assert(std::is_move_constructible_v<OrderBook> && std::is_move_assignable_v<OrderBook>);
static_assert(!std::is_copy_constructible_v<FastOrderBook> && !std::is_copy_assignable_v<FastOrderBook>);
static_assert(!std::is_move_constructible_v<FastOrderBook> && !std::is_move_assignable_v<FastOrderBook>);

// BF5: removing orders never throws, in either engine.
static_assert(noexcept(std::declval<OrderBook&>().cancelOrder(0)));
static_assert(noexcept(std::declval<OrderBook&>().reduceOrder(0, 0)));
static_assert(noexcept(std::declval<OrderBook&>().advanceToNextDay()));
static_assert(noexcept(std::declval<FastOrderBook&>().cancelOrder(0)));
static_assert(noexcept(std::declval<FastOrderBook&>().reduceOrder(0, 0)));
static_assert(noexcept(std::declval<FastOrderBook&>().advanceToNextDay()));
static_assert(noexcept(std::declval<const FastOrderBook&>().publishedTouch()));

namespace {

int failures = 0;
int checks   = 0;
const char* currentEngine = "";

#define CHECK(cond)                                                                                  \
    do {                                                                                             \
        ++checks;                                                                                    \
        if (!(cond)) {                                                                               \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" << #cond << ") failed [" << currentEngine \
                      << "] in " << __func__ << "\n";                                                \
            ++failures;                                                                              \
        }                                                                                            \
    } while (0)

template <typename Fn>
bool throwsInvalidArgument(Fn&& fn) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

template <typename Fn>
bool throwsOutOfRange(Fn&& fn) {
    try {
        fn();
    } catch (const std::out_of_range&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

template <typename Fn>
bool throwsOverflow(Fn&& fn) {
    try {
        fn();
    } catch (const std::overflow_error&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

template <typename Fn>
bool throwsNothing(Fn&& fn) {
    try {
        fn();
    } catch (...) {
        return false;
    }
    return true;
}

constexpr Quantity kTwo63 = Quantity{1} << 63;
constexpr Quantity kQtyMax = std::numeric_limits<Quantity>::max();

constexpr Price kFastMin = -50'000;
constexpr Price kFastMax = 150'000;
constexpr size_t kFastMaxOrderId = 1000;

// Uniform construction + uniform trade result type for both engines.
template <typename Engine> Engine makeBook();
template <> OrderBook makeBook<OrderBook>() { return OrderBook("TEST"); }
template <> FastOrderBook makeBook<FastOrderBook>() {
    return FastOrderBook("TEST", kFastMin, kFastMax, /*expectedOrders=*/16, kFastMaxOrderId);
}

std::vector<Trade> toVec(const std::vector<Trade>& t) { return t; }
std::vector<Trade> toVec(std::span<const Trade> t) { return {t.begin(), t.end()}; }

// Every order placed through these helpers is followed by a full invariant
// check (including FastOrderBook's O(levels) scan).
template <typename Engine>
bool invariantsHold(const Engine& b) {
    try {
        b.checkInvariants(true);
        return true;
    } catch (const std::logic_error& e) {
        std::cerr << "  invariant violated: " << e.what() << "\n";
        return false;
    }
}

template <typename Engine>
std::vector<Trade> limit(Engine& b, OrderId id, Side side, Price price, Quantity qty,
                         TimeInForce tif = TimeInForce::GoodTillCancel) {
    auto trades = toVec(b.addLimitOrder(id, side, price, qty, tif));
    CHECK(invariantsHold(b));
    return trades;
}

template <typename Engine>
std::vector<Trade> market(Engine& b, OrderId id, Side side, Quantity qty) {
    auto trades = toVec(b.addMarketOrder(id, side, qty));
    CHECK(invariantsHold(b));
    return trades;
}

Quantity totalQty(const std::vector<Trade>& trades) {
    Quantity total = 0;
    for (const auto& t : trades) total += t.quantity;
    return total;
}

Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

// Mirrors a price written for a Buy aggressor around 10,000 so the same
// scenario can be replayed with a Sell aggressor: "above the buyer's limit"
// becomes "below the seller's limit".
Price mirror(Side aggressor, Price p) { return aggressor == Side::Buy ? p : 20'000 - p; }

template <typename Engine>
std::vector<OrderId> ids(const Engine& b, Side side) {
    std::vector<OrderId> out;
    b.forEachOrder(side, [&](const Order& o) { out.push_back(o.id); });
    return out;
}

template <typename Engine>
std::vector<Order> l3(const Engine& b) {
    std::vector<Order> out;
    b.forEachOrder(Side::Buy, [&](const Order& o) { out.push_back(o); });
    b.forEachOrder(Side::Sell, [&](const Order& o) { out.push_back(o); });
    return out;
}

bool sameOrders(const std::vector<Order>& a, const std::vector<Order>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].side != b[i].side || a[i].type != b[i].type || a[i].tif != b[i].tif
            || a[i].price != b[i].price || a[i].quantity != b[i].quantity || a[i].sequence != b[i].sequence) {
            return false;
        }
    }
    return true;
}

// ---- core matching --------------------------------------------------------

template <typename Engine>
void test_resting_order_when_no_cross() {
    auto book = makeBook<Engine>();
    auto trades = limit(book, 1, Side::Buy, 10000, 100);
    CHECK(trades.empty());
    CHECK(book.bestBid() == 10000);
    CHECK(!book.bestAsk().has_value());
    CHECK(book.orderCount() == 1);
}

template <typename Engine>
void test_partial_fill_and_price_priority() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10100, 10);
    limit(book, 2, Side::Sell, 10000, 10); // better price, must fill first
    auto trades = limit(book, 3, Side::Buy, 10100, 15);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].restingOrderId == 2 && trades[0].quantity == 10 && trades[0].price == 10000);
        CHECK(trades[1].restingOrderId == 1 && trades[1].quantity == 5 && trades[1].price == 10100);
        CHECK(trades[0].incomingOrderId == 3 && trades[1].incomingOrderId == 3);
    }
    CHECK(book.bestAsk() == 10100);
    CHECK(!book.bestBid().has_value()); // incoming fully filled, nothing rests
}

template <typename Engine>
void test_time_priority_within_price_level() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 10); // arrives first
    limit(book, 2, Side::Sell, 10000, 10); // arrives second, same price
    auto trades = limit(book, 3, Side::Buy, 10000, 12);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].restingOrderId == 1 && trades[0].quantity == 10);
        CHECK(trades[1].restingOrderId == 2 && trades[1].quantity == 2);
    }
}

template <typename Engine>
void test_sell_side_matches_highest_bid_first() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 9900, 10);
    limit(book, 2, Side::Buy, 10000, 10);
    auto trades = limit(book, 3, Side::Sell, 9900, 15);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].restingOrderId == 2 && trades[0].price == 10000);
        CHECK(trades[1].restingOrderId == 1 && trades[1].price == 9900 && trades[1].quantity == 5);
    }
}

template <typename Engine>
void test_trade_executes_at_resting_price() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 10);
    auto trades = limit(book, 2, Side::Buy, 10500, 10); // willing to pay more
    CHECK(trades.size() == 1 && trades[0].price == 10000);
}

template <typename Engine>
void test_unfilled_remainder_rests_at_limit_price() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 4);
    auto trades = limit(book, 2, Side::Buy, 10050, 10);
    CHECK(totalQty(trades) == 4);
    CHECK(book.bestBid() == 10050);
    auto bids = book.bidLevels(5);
    CHECK(bids.size() == 1 && bids[0].totalQuantity == 6 && bids[0].orderCount == 1);
}

template <typename Engine>
void test_depth_aggregates_levels_best_first() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 9900, 5);
    limit(book, 2, Side::Buy, 10000, 7);
    limit(book, 3, Side::Buy, 10000, 3);
    limit(book, 4, Side::Sell, 10200, 4);
    limit(book, 5, Side::Sell, 10100, 6);
    auto bids = book.bidLevels(10);
    auto asks = book.askLevels(10);
    CHECK(bids.size() == 2 && asks.size() == 2);
    if (bids.size() == 2 && asks.size() == 2) {
        CHECK(bids[0].price == 10000 && bids[0].totalQuantity == 10 && bids[0].orderCount == 2);
        CHECK(bids[1].price == 9900 && bids[1].totalQuantity == 5);
        CHECK(asks[0].price == 10100 && asks[1].price == 10200);
    }
    CHECK(book.spread() == 100);
    CHECK(book.bidLevels(1).size() == 1);
}

// Blind spot: only bidLevels(1) was ever truncated.
template <typename Engine>
void test_ask_levels_truncate_to_depth() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10200, 1);
    limit(book, 2, Side::Sell, 10000, 2);
    limit(book, 3, Side::Sell, 10100, 3);
    CHECK(book.askLevels(0).empty());
    auto one = book.askLevels(1);
    CHECK(one.size() == 1 && one[0].price == 10000 && one[0].totalQuantity == 2);
    auto two = book.askLevels(2);
    CHECK(two.size() == 2 && two[0].price == 10000 && two[1].price == 10100);
    CHECK(book.askLevels(3).size() == 3 && book.askLevels(4).size() == 3);
    auto all = book.askLevels(std::numeric_limits<size_t>::max());
    CHECK(all.size() == 3 && all[2].price == 10200 && all[2].totalQuantity == 1);
    CHECK(book.bidLevels(0).empty());
}

// BF4: the bid-side mirror of the above.
template <typename Engine>
void test_bid_levels_truncate_to_depth() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 9800, 1);
    limit(book, 2, Side::Buy, 10000, 2);
    limit(book, 3, Side::Buy, 9900, 3);
    CHECK(book.bidLevels(0).empty());
    auto one = book.bidLevels(1);
    CHECK(one.size() == 1 && one[0].price == 10000 && one[0].totalQuantity == 2);
    auto two = book.bidLevels(2);
    CHECK(two.size() == 2 && two[0].price == 10000 && two[1].price == 9900);
    auto all = book.bidLevels(std::numeric_limits<size_t>::max());
    CHECK(all.size() == 3 && all[2].price == 9800 && all[2].totalQuantity == 1);
    CHECK(book.askLevels(std::numeric_limits<size_t>::max()).empty());
}

template <typename Engine>
void test_cancel_order() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    CHECK(book.cancelOrder(1));
    CHECK(!book.cancelOrder(1)); // already canceled
    CHECK(!book.cancelOrder(999)); // never existed
    CHECK(!book.bestBid().has_value());
    CHECK(book.orderCount() == 0);
    CHECK(invariantsHold(book));
}

template <typename Engine>
void test_cancel_keeps_rest_of_queue_in_order() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    limit(book, 2, Side::Sell, 10000, 5);
    limit(book, 3, Side::Sell, 10000, 5);
    CHECK(book.cancelOrder(2)); // remove from the middle of the queue
    auto trades = limit(book, 4, Side::Buy, 10000, 10);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].restingOrderId == 1 && trades[1].restingOrderId == 3);
    }
}

// Blind spot: id 0 and ids at/above FastOrderBook's maxOrderId.
template <typename Engine>
void test_cancel_and_reduce_unusual_ids() {
    auto book = makeBook<Engine>();
    CHECK(!book.cancelOrder(0));
    CHECK(!book.reduceOrder(0, 1));
    CHECK(!book.cancelOrder(kFastMaxOrderId));
    CHECK(!book.reduceOrder(kFastMaxOrderId, 1));
    CHECK(!book.cancelOrder(std::numeric_limits<OrderId>::max()));
    CHECK(!book.reduceOrder(std::numeric_limits<OrderId>::max(), 1));
    // id 0 is an ordinary id
    limit(book, 0, Side::Buy, 10000, 10);
    CHECK(book.reduceOrder(0, 3));
    CHECK(book.findOrder(0) && book.findOrder(0)->quantity == 3);
    CHECK(book.cancelOrder(0));
    CHECK(book.orderCount() == 0);
    CHECK(invariantsHold(book));
}

template <typename Engine>
void test_market_order_sweeps_and_never_rests() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    limit(book, 2, Side::Sell, 10100, 5);
    auto trades = market(book, 3, Side::Buy, 100); // more than available
    CHECK(trades.size() == 2);
    CHECK(totalQty(trades) == 10);
    CHECK(!book.bestAsk().has_value());
    CHECK(book.orderCount() == 0); // unfilled market remainder never rests
    CHECK(!book.bestBid().has_value());
}

template <typename Engine>
void test_market_order_on_empty_book() {
    auto book = makeBook<Engine>();
    CHECK(market(book, 1, Side::Sell, 10).empty());
    CHECK(book.orderCount() == 0);
}

// Blind spot: a market order reusing a resting id must be rejected with the
// book untouched (it must not trade against its namesake or anything else).
template <typename Engine>
void test_market_order_with_resting_id_is_rejected() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    limit(book, 2, Side::Sell, 10100, 10);
    const auto before = l3(book);
    CHECK(throwsInvalidArgument([&] { (void)book.addMarketOrder(2, Side::Buy, 5); }));
    CHECK(throwsInvalidArgument([&] { (void)book.addMarketOrder(1, Side::Sell, 5); }));
    CHECK(sameOrders(l3(book), before));
    CHECK(invariantsHold(book));
}

template <typename Engine>
void test_reduce_order() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    CHECK(book.reduceOrder(1, 4));
    CHECK(!book.reduceOrder(1, 4));  // not strictly smaller
    CHECK(!book.reduceOrder(1, 40)); // increase not allowed
    CHECK(!book.reduceOrder(1, 0));  // use cancel instead
    CHECK(!book.reduceOrder(42, 1)); // unknown id
    auto bids = book.bidLevels(1);
    CHECK(bids.size() == 1 && bids[0].totalQuantity == 4);
    auto trades = limit(book, 2, Side::Sell, 10000, 100);
    CHECK(trades.size() == 1 && trades[0].quantity == 4);
}

template <typename Engine>
void test_reduce_keeps_time_priority() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 10);
    limit(book, 2, Side::Sell, 10000, 10);
    CHECK(book.reduceOrder(1, 3));
    auto trades = limit(book, 3, Side::Buy, 10000, 3);
    CHECK(trades.size() == 1 && trades[0].restingOrderId == 1); // still first in line
}

// Blind spot: reducing an order that already traded, and reducing to 1.
template <typename Engine>
void test_reduce_partially_filled_order() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 10);
    limit(book, 2, Side::Sell, 10000, 10);
    limit(book, 3, Side::Buy, 10000, 4); // order 1 now has 6 left
    CHECK(!book.reduceOrder(1, 6));      // equal to the remaining quantity
    CHECK(!book.reduceOrder(1, 8));      // below the original 10, above the remaining 6
    CHECK(book.reduceOrder(1, 5));
    CHECK(book.askLevels(1)[0].totalQuantity == 15);
    CHECK(book.reduceOrder(1, 1));
    CHECK(book.askLevels(1)[0].totalQuantity == 11);
    CHECK(!book.reduceOrder(1, 1));
    CHECK(book.findOrder(1) && book.findOrder(1)->quantity == 1);
    CHECK(invariantsHold(book));
    auto trades = limit(book, 4, Side::Buy, 10000, 2);
    CHECK(trades.size() == 2 && trades[0].restingOrderId == 1 && trades[0].quantity == 1
          && trades[1].restingOrderId == 2 && trades[1].quantity == 1);
}

// Blind spot: Trade::sequence was never checked by any test.
template <typename Engine>
void test_trade_sequences_strictly_increase() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 1);
    limit(book, 2, Side::Sell, 10000, 1);
    limit(book, 3, Side::Sell, 10100, 1);
    auto first = limit(book, 4, Side::Buy, 10100, 3);
    CHECK(first.size() == 3);
    for (size_t i = 0; i < first.size(); ++i) {
        CHECK(first[i].sequence > 0);
        if (i > 0) CHECK(first[i].sequence > first[i - 1].sequence);
    }
    limit(book, 5, Side::Buy, 9000, 2);
    auto second = market(book, 6, Side::Sell, 2);
    CHECK(second.size() == 1 && !first.empty() && second[0].sequence > first.back().sequence);
    // A rested order's sequence sits between the trades around it.
    limit(book, 7, Side::Sell, 10000, 1);
    auto third = limit(book, 8, Side::Buy, 10000, 1);
    auto resting7 = book.findOrder(7);
    CHECK(!resting7.has_value()); // fully filled
    CHECK(third.size() == 1 && !second.empty() && third[0].sequence > second[0].sequence);
}

// ---- time in force (each scenario runs for both aggressor sides) -----------

template <typename Engine>
void test_fill_and_kill_drops_remainder(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), 10000, 5);
    auto trades = limit(book, 2, s, 10000, 20, TimeInForce::FillAndKill);
    CHECK(trades.size() == 1 && trades[0].quantity == 5);
    CHECK(book.orderCount() == 0);
    CHECK(!book.bestBid().has_value() && !book.bestAsk().has_value());
}

template <typename Engine>
void test_fill_and_kill_zero_liquidity(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), mirror(s, 10100), 5); // beyond the limit
    auto trades = limit(book, 2, s, 10000, 10, TimeInForce::FillAndKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 1);
}

template <typename Engine>
void test_fill_or_kill_rejects_if_insufficient(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), 10000, 5);
    const auto before = l3(book);
    auto trades = limit(book, 2, s, 10000, 10, TimeInForce::FillOrKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 1); // resting order untouched
    CHECK(sameOrders(l3(book), before));
    auto levels = s == Side::Buy ? book.askLevels(1) : book.bidLevels(1);
    CHECK(levels.size() == 1 && levels[0].totalQuantity == 5);
}

// For s == Sell this is the "bids 10000x5 and 9900x50, FOK sell 10000x10"
// case: the 9900 bids are below the seller's limit and must not count.
template <typename Engine>
void test_fill_or_kill_ignores_liquidity_beyond_limit(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), 10000, 5);
    limit(book, 2, opposite(s), mirror(s, 10100), 50); // plenty, but beyond the limit
    auto trades = limit(book, 3, s, 10000, 10, TimeInForce::FillOrKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 2);
    auto best = s == Side::Buy ? book.askLevels(1) : book.bidLevels(1);
    CHECK(best.size() == 1 && best[0].price == 10000 && best[0].totalQuantity == 5);
}

template <typename Engine>
void test_fill_or_kill_fills_across_multiple_levels(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), mirror(s, 10000), 5);
    limit(book, 2, opposite(s), mirror(s, 10010), 5);
    limit(book, 3, opposite(s), mirror(s, 10020), 5);
    auto trades = limit(book, 4, s, mirror(s, 10020), 15, TimeInForce::FillOrKill);
    CHECK(trades.size() == 3);
    CHECK(totalQty(trades) == 15);
    CHECK(book.orderCount() == 0);
}

// Exactly the available liquidity (spread over 3 levels, several orders) is
// accepted; one more than that is rejected with the L3 view unchanged.
template <typename Engine>
void test_fill_or_kill_exact_liquidity_boundary(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, opposite(s), mirror(s, 10000), 3);
    limit(book, 2, opposite(s), mirror(s, 10000), 4);
    limit(book, 3, opposite(s), mirror(s, 10010), 5);
    limit(book, 4, opposite(s), mirror(s, 10020), 6);
    limit(book, 5, opposite(s), mirror(s, 10030), 100); // beyond the limit
    const auto before = l3(book);
    auto rejected = limit(book, 6, s, mirror(s, 10020), 19, TimeInForce::FillOrKill);
    CHECK(rejected.empty());
    CHECK(sameOrders(l3(book), before));
    auto filled = limit(book, 7, s, mirror(s, 10020), 18, TimeInForce::FillOrKill);
    CHECK(filled.size() == 4 && totalQty(filled) == 18);
    CHECK(book.orderCount() == 1 && book.findOrder(5).has_value());
}

template <typename Engine>
void test_good_for_day_pruned_by_advance_only_gfd(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, s, 10000, 10, TimeInForce::GoodForDay);
    limit(book, 2, s, mirror(s, 9950), 5); // plain GTC, must survive
    CHECK(book.currentDay() == 0);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.currentDay() == 1);
    CHECK(!book.cancelOrder(1));
    CHECK(book.cancelOrder(2));
}

template <typename Engine>
void test_good_for_day_already_gone_is_harmless(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, s, 10000, 10, TimeInForce::GoodForDay);
    CHECK(book.cancelOrder(1));
    CHECK(book.advanceToNextDay() == 0);
}

template <typename Engine>
void test_good_for_day_survives_partial_fill_then_gets_pruned(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, s, 10000, 10, TimeInForce::GoodForDay);
    auto trades = limit(book, 2, opposite(s), 10000, 4);
    CHECK(trades.size() == 1 && trades[0].quantity == 4);
    CHECK(book.orderCount() == 1);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.orderCount() == 0);
    CHECK(invariantsHold(book));
}

// Bug: a stale GoodForDay entry (order already filled) whose id was later
// reused by a GTC order caused advanceToNextDay() to cancel the GTC order.
template <typename Engine>
void test_good_for_day_does_not_prune_reused_id(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 7, s, 10000, 10, TimeInForce::GoodForDay);
    limit(book, 8, opposite(s), 10000, 10); // fully fills GFD #7
    limit(book, 7, s, mirror(s, 9500), 3);  // new GTC order reusing id 7
    CHECK(book.advanceToNextDay() == 0);
    CHECK(book.orderCount() == 1);
    CHECK((s == Side::Buy ? book.bestBid() : book.bestAsk()) == mirror(s, 9500));
}

template <typename Engine>
void test_good_for_day_reused_id_that_is_also_gfd_is_pruned_once(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 7, s, 10000, 10, TimeInForce::GoodForDay);
    CHECK(book.cancelOrder(7));
    limit(book, 7, s, mirror(s, 9500), 3, TimeInForce::GoodForDay);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.orderCount() == 0);
}

template <typename Engine>
void test_advance_day_twice() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    limit(book, 2, Side::Sell, 10100, 10, TimeInForce::GoodForDay);
    limit(book, 3, Side::Sell, 10200, 10);
    CHECK(book.advanceToNextDay() == 2);
    CHECK(book.advanceToNextDay() == 0);
    CHECK(book.currentDay() == 2);
    CHECK(book.orderCount() == 1 && book.findOrder(3).has_value());
    CHECK(invariantsHold(book));
}

// ---- regression tests for bugs fixed in v1 ---------------------------------

// Bug: OrderBook accepted a second order with an id that was still resting,
// overwriting its index entry and leaving the first order stranded in the
// book (matchable but impossible to cancel).
template <typename Engine>
void test_duplicate_resting_id_is_rejected() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    CHECK(throwsInvalidArgument([&] { (void)book.addLimitOrder(1, Side::Buy, 9000, 5); }));
    CHECK(throwsInvalidArgument([&] { (void)book.addMarketOrder(1, Side::Sell, 5); }));
    CHECK(book.orderCount() == 1); // book untouched by the rejected orders
    CHECK(book.bidLevels(10).size() == 1);
    CHECK(book.cancelOrder(1));
    CHECK(book.orderCount() == 0);
    CHECK(!book.bestBid().has_value()); // no ghost order left behind
}

template <typename Engine>
void test_id_can_be_reused_after_fill_or_cancel() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    limit(book, 2, Side::Buy, 10000, 5); // fully fills #1
    limit(book, 1, Side::Sell, 10100, 3); // id 1 is free again
    CHECK(book.bestAsk() == 10100);
    CHECK(book.cancelOrder(1));
    limit(book, 1, Side::Buy, 9000, 3); // and again after a cancel
    CHECK(book.bestBid() == 9000);
}

// Bug: zero-quantity orders were silently accepted as no-ops.
template <typename Engine>
void test_zero_quantity_is_rejected() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    CHECK(throwsInvalidArgument([&] { (void)book.addLimitOrder(2, Side::Buy, 10000, 0); }));
    CHECK(throwsInvalidArgument(
        [&] { (void)book.addLimitOrder(3, Side::Buy, 10000, 0, TimeInForce::FillOrKill); }));
    CHECK(throwsInvalidArgument([&] { (void)book.addMarketOrder(4, Side::Buy, 0); }));
    CHECK(book.orderCount() == 1);
}

// Bug: FastOrderBook::bidLevels/askLevels reserved `depth` elements up
// front, so a large caller-supplied depth threw/crashed (the CLI's
// "book 99999999999999" terminated the program).
template <typename Engine>
void test_huge_depth_request_is_safe() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    limit(book, 2, Side::Sell, 10100, 10);
    bool ok = true;
    try {
        CHECK(book.bidLevels(static_cast<size_t>(1) << 60).size() == 1);
        CHECK(book.askLevels(static_cast<size_t>(-1)).size() == 1);
    } catch (...) {
        ok = false;
    }
    CHECK(ok);
}

// ---- per-order (L3) view ---------------------------------------------------

template <typename Engine>
void test_l3_queue_order_survives_fill_reduce_cancel_and_reuse() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 100, 10);
    limit(book, 2, Side::Buy, 100, 10);
    limit(book, 3, Side::Buy, 100, 10);
    const auto original1 = book.findOrder(1);
    CHECK(original1 && original1->sequence > 0 && original1->type == OrderType::Limit
          && original1->tif == TimeInForce::GoodTillCancel && original1->side == Side::Buy && original1->price == 100);

    // A partial fill shrinks id 1 in place: same position, same sequence.
    auto trades = limit(book, 4, Side::Sell, 100, 4);
    CHECK(trades.size() == 1 && trades[0].restingOrderId == 1);
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{1, 2, 3}));
    auto after1 = book.findOrder(1);
    CHECK(after1 && original1 && after1->quantity == 6 && after1->sequence == original1->sequence);

    // reduceOrder keeps the queue position too.
    CHECK(book.reduceOrder(2, 7));
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{1, 2, 3}));
    CHECK(book.findOrder(2) && book.findOrder(2)->quantity == 7);

    // cancel removes it from the view.
    const auto original2 = book.findOrder(2);
    CHECK(book.cancelOrder(2));
    CHECK(!book.findOrder(2).has_value());
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{1, 3}));

    // A full fill also removes it.
    limit(book, 5, Side::Sell, 100, 6);
    CHECK(!book.findOrder(1).has_value());
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{3}));

    // Reusing id 2: a fresh sequence, at the back of the queue.
    limit(book, 2, Side::Buy, 100, 1);
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{3, 2}));
    auto reused = book.findOrder(2);
    CHECK(reused && original2 && reused->sequence > original2->sequence && reused->quantity == 1);
    CHECK(ids(book, Side::Sell).empty());
}

template <typename Engine>
void test_l3_orders_best_price_first_on_both_sides() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10200, 1);
    limit(book, 2, Side::Sell, 10100, 1);
    limit(book, 3, Side::Sell, 10100, 1);
    limit(book, 4, Side::Buy, 9800, 1);
    limit(book, 5, Side::Buy, 9900, 1, TimeInForce::GoodForDay);
    limit(book, 6, Side::Buy, -1, 1); // negative prices are ordinary prices
    CHECK((ids(book, Side::Sell) == std::vector<OrderId>{2, 3, 1}));
    CHECK((ids(book, Side::Buy) == std::vector<OrderId>{5, 4, 6}));
    auto firstTwo = book.orders(Side::Sell, 2);
    CHECK(firstTwo.size() == 2 && firstTwo[0].id == 2 && firstTwo[1].id == 3);
    CHECK(book.orders(Side::Buy, 0).empty());
    auto allBids = book.orders(Side::Buy);
    CHECK(allBids.size() == 3 && allBids[0].tif == TimeInForce::GoodForDay && allBids[2].price == -1);
    CHECK(!book.findOrder(999).has_value());
    CHECK(!book.findOrder(std::numeric_limits<OrderId>::max()).has_value());
}

// ---- per-level quantity overflow (BF6) -----------------------------------
// A GTC/GFD order is rejected with std::overflow_error, book untouched and no
// sequence consumed, when the SAME-side total already resting at its price
// plus its quantity would exceed 2^64-1. Identical in both engines.

template <typename Engine>
void test_level_total_overflow_is_rejected() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, kTwo63);
    CHECK(throwsOverflow([&] { (void)book.addLimitOrder(2, Side::Sell, 10000, kTwo63); }));
    CHECK(book.orderCount() == 1);
    auto asks = book.askLevels(1);
    CHECK(asks.size() == 1 && asks[0].totalQuantity == kTwo63 && asks[0].orderCount == 1);
    CHECK(invariantsHold(book));
    // Precedence: a resting id is invalid_argument even when it would also overflow.
    CHECK(throwsInvalidArgument([&] { (void)book.addLimitOrder(1, Side::Sell, 10000, kTwo63); }));
    // No sequence was consumed: order 3 gets sequence 2 and its trade sequence 3.
    auto trades = limit(book, 3, Side::Buy, 10000, 1);
    CHECK(trades.size() == 1 && trades[0].sequence == 3);
    // The rejected id was never used, so it is free.
    limit(book, 2, Side::Sell, 10001, kTwo63);
    CHECK(book.orderCount() == 2);
}

template <typename Engine>
void test_level_total_exactly_max_is_accepted() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, kTwo63);
    limit(book, 2, Side::Sell, 10000, kTwo63 - 1);
    auto asks = book.askLevels(std::numeric_limits<size_t>::max());
    CHECK(asks.size() == 1 && asks[0].totalQuantity == kQtyMax && asks[0].orderCount == 2);
    auto fok = limit(book, 3, Side::Buy, 10000, 5, TimeInForce::FillOrKill);
    CHECK(fok.size() == 1 && fok[0].restingOrderId == 1 && fok[0].quantity == 5);
    auto fak = limit(book, 4, Side::Buy, 10000, 5, TimeInForce::FillAndKill);
    CHECK(fak.size() == 1 && fak[0].restingOrderId == 1 && fak[0].quantity == 5);
    asks = book.askLevels(1);
    CHECK(asks.size() == 1 && asks[0].totalQuantity == kQtyMax - 10);
}

template <typename Engine>
void test_fok_for_a_full_level_fills_completely() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, kTwo63);
    limit(book, 2, Side::Sell, 10000, kTwo63 - 1);
    auto trades = limit(book, 3, Side::Buy, 10000, kQtyMax, TimeInForce::FillOrKill);
    CHECK(trades.size() == 2);
    if (trades.size() == 2) {
        CHECK(trades[0].restingOrderId == 1 && trades[0].quantity == kTwo63);
        CHECK(trades[1].restingOrderId == 2 && trades[1].quantity == kTwo63 - 1);
    }
    CHECK(book.orderCount() == 0);
}

template <typename Engine>
void test_non_resting_orders_are_never_overflow_rejected() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, kTwo63);
    limit(book, 2, Side::Sell, 10000, kTwo63 - 1); // the ask level is full: 2^64-1
    // Same side, same price, maximal quantity: none of these can rest.
    CHECK(throwsNothing([&] { CHECK(toVec(book.addLimitOrder(3, Side::Sell, 10000, kQtyMax, TimeInForce::FillAndKill)).empty()); }));
    CHECK(throwsNothing([&] { CHECK(toVec(book.addLimitOrder(4, Side::Sell, 10000, kQtyMax, TimeInForce::FillOrKill)).empty()); }));
    CHECK(throwsNothing([&] { CHECK(toVec(book.addMarketOrder(5, Side::Sell, kQtyMax)).empty()); }));
    CHECK(book.orderCount() == 2 && invariantsHold(book));
    std::vector<Trade> sweep;
    CHECK(throwsNothing([&] { sweep = toVec(book.addMarketOrder(6, Side::Buy, kQtyMax)); }));
    CHECK(sweep.size() == 2 && totalQty(sweep) == kQtyMax && book.orderCount() == 0);
}

template <typename Engine>
void test_overflow_rule_ignores_the_opposite_side() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, kTwo63);
    // The level holds 2^63 of asks; they are not the buyer's own side.
    auto trades = limit(book, 2, Side::Buy, 10000, kTwo63);
    CHECK(trades.size() == 1 && trades[0].quantity == kTwo63 && book.orderCount() == 0);
    // A full ask level, then a maximal buy at that price: it takes everything.
    limit(book, 3, Side::Sell, 10000, kTwo63);
    limit(book, 4, Side::Sell, 10000, kTwo63 - 1);
    auto all = limit(book, 5, Side::Buy, 10000, kQtyMax);
    CHECK(all.size() == 2 && book.orderCount() == 0);
    // A maximal buy that crosses a small ask rests its remainder at that price.
    limit(book, 6, Side::Sell, 10000, 10);
    auto part = limit(book, 7, Side::Buy, 10000, kQtyMax);
    CHECK(part.size() == 1 && part[0].quantity == 10);
    auto bids = book.bidLevels(1);
    CHECK(bids.size() == 1 && bids[0].price == 10000 && bids[0].totalQuantity == kQtyMax - 10);
}

template <typename Engine>
void test_overflow_rule_applies_to_good_for_day(Side s) {
    auto book = makeBook<Engine>();
    limit(book, 1, s, 10000, kTwo63, TimeInForce::GoodForDay);
    CHECK(throwsOverflow([&] { (void)book.addLimitOrder(2, s, 10000, kTwo63, TimeInForce::GoodForDay); }));
    CHECK(throwsOverflow([&] { (void)book.addLimitOrder(2, s, 10000, kTwo63, TimeInForce::GoodTillCancel); }));
    limit(book, 2, s, 10000, kTwo63 - 1, TimeInForce::GoodForDay); // exactly 2^64-1 is fine
    CHECK(book.orderCount() == 2 && invariantsHold(book));
    CHECK(book.advanceToNextDay() == 2);
    CHECK(book.orderCount() == 0);
}

template <typename Engine>
void runAll(const char* name) {
    currentEngine = name;
    test_resting_order_when_no_cross<Engine>();
    test_partial_fill_and_price_priority<Engine>();
    test_time_priority_within_price_level<Engine>();
    test_sell_side_matches_highest_bid_first<Engine>();
    test_trade_executes_at_resting_price<Engine>();
    test_unfilled_remainder_rests_at_limit_price<Engine>();
    test_depth_aggregates_levels_best_first<Engine>();
    test_ask_levels_truncate_to_depth<Engine>();
    test_bid_levels_truncate_to_depth<Engine>();
    test_cancel_order<Engine>();
    test_cancel_keeps_rest_of_queue_in_order<Engine>();
    test_cancel_and_reduce_unusual_ids<Engine>();
    test_market_order_sweeps_and_never_rests<Engine>();
    test_market_order_on_empty_book<Engine>();
    test_market_order_with_resting_id_is_rejected<Engine>();
    test_reduce_order<Engine>();
    test_reduce_keeps_time_priority<Engine>();
    test_reduce_partially_filled_order<Engine>();
    test_trade_sequences_strictly_increase<Engine>();
    for (Side s : {Side::Buy, Side::Sell}) {
        test_fill_and_kill_drops_remainder<Engine>(s);
        test_fill_and_kill_zero_liquidity<Engine>(s);
        test_fill_or_kill_rejects_if_insufficient<Engine>(s);
        test_fill_or_kill_ignores_liquidity_beyond_limit<Engine>(s);
        test_fill_or_kill_fills_across_multiple_levels<Engine>(s);
        test_fill_or_kill_exact_liquidity_boundary<Engine>(s);
        test_good_for_day_pruned_by_advance_only_gfd<Engine>(s);
        test_good_for_day_already_gone_is_harmless<Engine>(s);
        test_good_for_day_survives_partial_fill_then_gets_pruned<Engine>(s);
        test_good_for_day_does_not_prune_reused_id<Engine>(s);
        test_good_for_day_reused_id_that_is_also_gfd_is_pruned_once<Engine>(s);
    }
    test_advance_day_twice<Engine>();
    test_duplicate_resting_id_is_rejected<Engine>();
    test_id_can_be_reused_after_fill_or_cancel<Engine>();
    test_zero_quantity_is_rejected<Engine>();
    test_huge_depth_request_is_safe<Engine>();
    test_l3_queue_order_survives_fill_reduce_cancel_and_reuse<Engine>();
    test_l3_orders_best_price_first_on_both_sides<Engine>();
    test_level_total_overflow_is_rejected<Engine>();
    test_level_total_exactly_max_is_accepted<Engine>();
    test_fok_for_a_full_level_fills_completely<Engine>();
    test_non_resting_orders_are_never_overflow_rejected<Engine>();
    test_overflow_rule_ignores_the_opposite_side<Engine>();
    for (Side s : {Side::Buy, Side::Sell}) test_overflow_rule_applies_to_good_for_day<Engine>(s);
}

// ---- FastOrderBook-only behaviour ----------------------------------------

void test_fast_published_touch_mirrors_best_prices() {
    FastOrderBook book("TEST", 0, 100000, 16, 100);
    CHECK(book.publishedBestBid() == FastOrderBook::kNoPrice);
    CHECK(book.publishedBestAsk() == FastOrderBook::kNoPrice);
    (void)book.addLimitOrder(1, Side::Buy, 10000, 10);
    (void)book.addLimitOrder(2, Side::Sell, 10100, 10);
    CHECK(book.publishedBestBid() == 10000);
    CHECK(book.publishedBestAsk() == 10100);
    CHECK(book.cancelOrder(2));
    CHECK(book.publishedBestAsk() == FastOrderBook::kNoPrice);
    (void)book.addLimitOrder(3, Side::Sell, 10100, 5);
    (void)book.addLimitOrder(4, Side::Sell, 10200, 5);
    (void)book.addMarketOrder(5, Side::Buy, 5);
    CHECK(book.publishedBestAsk() == 10200 && book.bestAsk() == 10200);
}

void test_fast_bounds_checking() {
    FastOrderBook book("TEST", 100, 1000, 16, 100);
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(1, Side::Buy, 1000, 1); })); // max is exclusive
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(1, Side::Buy, 99, 1); }));
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(100, Side::Buy, 500, 1); })); // id >= maxOrderId
    CHECK(throwsOutOfRange([&] { (void)book.addMarketOrder(100, Side::Buy, 1); }));
    CHECK(book.orderCount() == 0);
    (void)book.addLimitOrder(1, Side::Buy, 100, 1); // both edges of the ladder work
    (void)book.addLimitOrder(2, Side::Sell, 999, 1);
    CHECK(book.bestBid() == 100 && book.bestAsk() == 999);
    CHECK(!book.cancelOrder(5000)); // out-of-range id is just "unknown"
    CHECK(book.maxOrderId() == 100);
    CHECK(!book.findOrder(book.maxOrderId()).has_value());
    CHECK(!book.findOrder(std::numeric_limits<OrderId>::max()).has_value());
    CHECK(book.findOrder(1).has_value());
    CHECK(invariantsHold(book));
}

void test_fast_rejects_empty_price_range() {
    bool threw = false;
    try { FastOrderBook book("TEST", 100, 100); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

// minPrice != 0: a buy one tick below a resting sell must not match, and the
// trade price is the resting price (not an index).
void test_fast_nonzero_min_price_matching() {
    FastOrderBook book("T", 100, 1000, 16, 100);
    (void)book.addLimitOrder(1, Side::Sell, 500, 5);
    auto none = toVec(book.addLimitOrder(2, Side::Buy, 499, 5));
    CHECK(none.empty());
    CHECK(book.bestBid() == 499 && book.bestAsk() == 500);
    auto trades = toVec(book.addLimitOrder(3, Side::Buy, 500, 5));
    CHECK(trades.size() == 1 && trades[0].price == 500 && trades[0].restingOrderId == 1);
    CHECK(invariantsHold(book));
}

// Ladder [-64, 66): 130 levels, so the bitmaps span three 64-bit words.
// Orders sit on both ladder edges and on both sides of each word boundary.
void test_fast_ladder_edges_and_word_boundaries() {
    FastOrderBook book("EDGE", -64, 66, 4, 100);
    // index i has price -64 + i
    const Price p0 = -64, p63 = -1, p64 = 0, p127 = 63, p128 = 64, pLast = 65;
    (void)book.addLimitOrder(1, Side::Buy, p0, 1);
    (void)book.addLimitOrder(2, Side::Buy, p63, 2);
    (void)book.addLimitOrder(3, Side::Sell, p64, 3);
    (void)book.addLimitOrder(4, Side::Sell, p127, 4);
    (void)book.addLimitOrder(5, Side::Sell, p128, 5);
    (void)book.addLimitOrder(6, Side::Sell, pLast, 6);
    CHECK(invariantsHold(book));
    CHECK(book.bestBid() == p63 && book.bestAsk() == p64 && book.spread() == 1);
    auto asks = book.askLevels(10);
    CHECK(asks.size() == 4 && asks[0].price == p64 && asks[1].price == p127 && asks[2].price == p128
          && asks[3].price == pLast);
    auto bids = book.bidLevels(10);
    CHECK(bids.size() == 2 && bids[0].price == p63 && bids[1].price == p0);

    // Sweep the ask side across both word boundaries up to index 128.
    auto sweep = toVec(book.addLimitOrder(7, Side::Buy, p128, 3 + 4 + 5 + 1));
    CHECK(sweep.size() == 3 && sweep[0].price == p64 && sweep[1].price == p127 && sweep[2].price == p128);
    CHECK(book.bestBid() == p128 && book.bestAsk() == pLast); // remainder 1 rests at index 128
    CHECK(book.publishedBestBid() == p128 && book.publishedBestAsk() == pLast);
    CHECK(invariantsHold(book));

    // Sweep the bid side down across the boundaries to the bottom edge.
    auto down = toVec(book.addMarketOrder(8, Side::Sell, 1 + 2 + 1));
    CHECK(down.size() == 3 && down[0].price == p128 && down[1].price == p63 && down[2].price == p0);
    CHECK(!book.bestBid().has_value() && book.bestAsk() == pLast);
    CHECK(book.publishedBestBid() == FastOrderBook::kNoPrice);
    CHECK(invariantsHold(book));

    // A sell at the very bottom edge and a buy at the very top edge.
    (void)book.addLimitOrder(9, Side::Sell, p0, 1);
    CHECK(book.bestAsk() == p0);
    auto top = toVec(book.addLimitOrder(10, Side::Buy, pLast, 7));
    CHECK(top.size() == 2 && top[0].price == p0 && top[1].price == pLast);
    CHECK(book.orderCount() == 0);
    CHECK(invariantsHold(book));
}

// ---- BF1: the shared price domain --------------------------------------------

void test_fast_constructor_validation() {
    struct Case {
        Price lo, hi;
        size_t expectedOrders;
    };
    constexpr Price kI64Min = std::numeric_limits<Price>::min();
    constexpr Price kI64Max = std::numeric_limits<Price>::max();
    const Case cases[] = {
        {kI64Min, 0, 16},
        {-1, kI64Max, 16},
        {kI64Min, kI64Max, 16},
        {kI64Min, kI64Min + 100, 16}, // minPrice == kNoPrice
        {5, 5, 16},
        {6, 5, 16},
        {0, static_cast<Price>(FastOrderBook::kMaxLevels) + 1, 16},
        {0, 10, static_cast<size_t>(std::numeric_limits<int32_t>::max()) + 1},
        {kMinValidPrice - 1, kMinValidPrice + 10, 16},
        {kMaxValidPrice - 10, kMaxValidPrice + 2, 16},
    };
    for (const Case& c : cases) {
        const bool threw = throwsInvalidArgument([&] { (void)FastOrderBook("C", c.lo, c.hi, c.expectedOrders, 16); });
        CHECK(threw);
        if (!threw) std::cerr << "  ladder [" << c.lo << ", " << c.hi << ") expectedOrders " << c.expectedOrders << "\n";
    }
}

void test_fast_ladders_at_the_domain_edges() {
    FastOrderBook low("L", kMinValidPrice, kMinValidPrice + 100, 16, 100);
    (void)low.addLimitOrder(1, Side::Buy, kMinValidPrice, 5);
    CHECK(low.bestBid() == kMinValidPrice);
    CHECK(low.publishedBestBid() != FastOrderBook::kNoPrice);
    CHECK(low.publishedTouch().bid == kMinValidPrice && low.publishedTouch().ask == FastOrderBook::kNoPrice);
    (void)low.addLimitOrder(2, Side::Sell, kMinValidPrice + 99, 5);
    CHECK(low.spread() == 99);
    auto lowTrades = toVec(low.addLimitOrder(3, Side::Sell, kMinValidPrice, 2));
    CHECK(lowTrades.size() == 1 && lowTrades[0].price == kMinValidPrice && lowTrades[0].restingOrderId == 1);
    CHECK(throwsOutOfRange([&] { (void)low.addLimitOrder(4, Side::Buy, kMinValidPrice - 1, 1); }));
    CHECK(throwsOutOfRange([&] { (void)low.addLimitOrder(4, Side::Buy, std::numeric_limits<Price>::min(), 1); }));
    CHECK(invariantsHold(low));

    FastOrderBook high("H", kMaxValidPrice - 99, kMaxValidPrice + 1, 16, 100);
    (void)high.addLimitOrder(1, Side::Sell, kMaxValidPrice, 5);
    (void)high.addLimitOrder(2, Side::Buy, kMaxValidPrice - 99, 5);
    CHECK(high.bestAsk() == kMaxValidPrice && high.spread() == 99);
    CHECK((high.publishedTouch() == FastOrderBook::Touch{kMaxValidPrice - 99, kMaxValidPrice}));
    auto highTrades = toVec(high.addLimitOrder(3, Side::Buy, kMaxValidPrice, 2));
    CHECK(highTrades.size() == 1 && highTrades[0].price == kMaxValidPrice && highTrades[0].restingOrderId == 1);
    CHECK(throwsOutOfRange([&] { (void)high.addLimitOrder(4, Side::Sell, kMaxValidPrice + 1, 1); }));
    CHECK(throwsOutOfRange([&] { (void)high.addLimitOrder(4, Side::Sell, std::numeric_limits<Price>::max(), 1); }));
    CHECK(invariantsHold(high));
}

// ---- BF3: exact best index ----------------------------------------------------

// The only two levels of a side are the two ends of the ladder: emptying the
// best one must find the other, and emptying that one empties the side.
void test_fast_best_moves_across_the_whole_ladder() {
    FastOrderBook book("T", -500, 500, 16, 100); // indices 0..999
    const Price first = -500, last = 499;
    (void)book.addLimitOrder(1, Side::Buy, first, 1);
    (void)book.addLimitOrder(2, Side::Buy, last - 1, 1);
    CHECK(book.bestBid() == last - 1);
    CHECK(book.cancelOrder(2));
    CHECK(book.bestBid() == first && book.publishedTouch().bid == first && invariantsHold(book));
    CHECK(book.cancelOrder(1));
    CHECK(!book.bestBid().has_value() && book.publishedTouch().bid == FastOrderBook::kNoPrice);
    CHECK(book.bidLevels(std::numeric_limits<size_t>::max()).empty() && invariantsHold(book));

    (void)book.addLimitOrder(3, Side::Sell, last, 1);
    (void)book.addLimitOrder(4, Side::Sell, first, 1);
    CHECK(book.bestAsk() == first);
    CHECK(book.cancelOrder(4));
    CHECK(book.bestAsk() == last && book.publishedTouch().ask == last && invariantsHold(book));
    CHECK(book.cancelOrder(3));
    CHECK(!book.bestAsk().has_value() && book.publishedTouch().ask == FastOrderBook::kNoPrice);
    CHECK(invariantsHold(book));

    // The same through matching: a market order empties the best level.
    (void)book.addLimitOrder(5, Side::Buy, last, 1);
    (void)book.addLimitOrder(6, Side::Buy, first, 1);
    auto t = toVec(book.addMarketOrder(7, Side::Sell, 1));
    CHECK(t.size() == 1 && t[0].restingOrderId == 5);
    CHECK(book.bestBid() == first && book.bidLevels(5).size() == 1 && invariantsHold(book));
}

// ---- BF5: pool growth from a tiny reservation -----------------------------------

void test_fast_pool_growth() {
    FastOrderBook book("P", 0, 20000, /*expectedOrders=*/1, /*maxOrderId=*/20001);
    bool ok = true;
    auto checkEvery = [&](int i) {
        if (i % 1000 == 0 && !invariantsHold(book)) ok = false;
    };
    for (int i = 1; i <= 10000; ++i) {
        (void)book.addLimitOrder(static_cast<OrderId>(i), Side::Buy, i % 5000, 1);
        checkEvery(i);
    }
    CHECK(book.orderCount() == 10000);
    for (int i = 1; i <= 10000; i += 2) {
        if (!book.cancelOrder(static_cast<OrderId>(i))) ok = false;
        checkEvery(i + 1);
    }
    CHECK(book.orderCount() == 5000);
    for (int i = 1; i <= 10000; i += 2) { // reuse the canceled ids, on the other side
        (void)book.addLimitOrder(static_cast<OrderId>(i), Side::Sell, 10000 + i % 5000, 1);
        checkEvery(i + 1);
    }
    CHECK(book.orderCount() == 10000 && invariantsHold(book));
    auto sells = toVec(book.addMarketOrder(20000, Side::Sell, 1'000'000));
    CHECK(sells.size() == 5000 && invariantsHold(book));
    auto buys = toVec(book.addMarketOrder(20000, Side::Buy, 1'000'000));
    CHECK(buys.size() == 5000 && book.orderCount() == 0 && invariantsHold(book));
    CHECK(ok);
}

// ---- BF7: the published touch after every kind of call ---------------------------

void test_fast_published_touch_after_every_kind_of_call() {
    using Touch = FastOrderBook::Touch;
    const Price none = FastOrderBook::kNoPrice;
    FastOrderBook book("T", 0, 100000, 16, 100);
    auto touchIs = [&](Price bid, Price ask) {
        const Touch t = book.publishedTouch();
        return t == Touch{bid, ask} && book.publishedBestBid() == bid && book.publishedBestAsk() == ask
               && book.bestBid().value_or(none) == bid && book.bestAsk().value_or(none) == ask;
    };
    CHECK(touchIs(none, none));
    (void)book.addLimitOrder(1, Side::Buy, 10000, 10);
    (void)book.addLimitOrder(2, Side::Buy, 9900, 10);
    (void)book.addLimitOrder(3, Side::Sell, 10100, 10);
    (void)book.addLimitOrder(4, Side::Sell, 10200, 10);
    CHECK(touchIs(10000, 10100));
    (void)book.addMarketOrder(5, Side::Buy, 10); // takes ask 3
    CHECK(touchIs(10000, 10200));
    (void)book.addLimitOrder(6, Side::Sell, 9950, 15, TimeInForce::FillAndKill); // takes bid 1, stops at 9900
    CHECK(touchIs(9900, 10200));
    (void)book.addLimitOrder(7, Side::Buy, 10200, 1000, TimeInForce::FillOrKill); // killed
    CHECK(touchIs(9900, 10200));
    CHECK(book.reduceOrder(4, 5));
    CHECK(touchIs(9900, 10200));
    (void)book.addLimitOrder(8, Side::Sell, 10150, 1, TimeInForce::GoodForDay);
    CHECK(touchIs(9900, 10150));
    CHECK(book.advanceToNextDay() == 1);
    CHECK(touchIs(9900, 10200));
    (void)book.addMarketOrder(9, Side::Sell, 1000); // sweeps the bids
    CHECK(touchIs(none, 10200));
    CHECK(invariantsHold(book));
}

// ---- reference-engine-only behaviour ------------------------------------------

// BF1: OrderBook rejects prices outside [kMinValidPrice, kMaxValidPrice]
// first, with the same exception type FastOrderBook uses for its ladder.
void test_reference_price_domain() {
    OrderBook book("D");
    (void)book.addLimitOrder(1, Side::Buy, 100, 5);
    for (Price p : {kMaxValidPrice + 1, kMinValidPrice - 1, std::numeric_limits<Price>::min(),
                    std::numeric_limits<Price>::max()}) {
        CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(2, Side::Sell, p, 5); }));
        CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(1, Side::Sell, p, 0); })); // price is checked first
    }
    CHECK(book.orderCount() == 1 && invariantsHold(book));

    // A rejected call consumes no sequence number.
    OrderBook a("A"), b("B");
    (void)a.addLimitOrder(1, Side::Sell, 100, 5);
    (void)b.addLimitOrder(1, Side::Sell, 100, 5);
    CHECK(throwsOutOfRange([&] { (void)a.addLimitOrder(2, Side::Buy, kMaxValidPrice + 1, 5); }));
    auto ta = a.addLimitOrder(3, Side::Buy, 100, 5);
    auto tb = b.addLimitOrder(3, Side::Buy, 100, 5);
    CHECK(ta.size() == 1 && tb.size() == 1 && ta[0].sequence == tb[0].sequence);

    // Both domain edges are accepted, and the widest possible spread is exact.
    OrderBook e("E");
    (void)e.addLimitOrder(1, Side::Buy, kMinValidPrice, 1);
    (void)e.addLimitOrder(2, Side::Sell, kMaxValidPrice, 1);
    CHECK(e.spread() == 2 * kMaxValidPrice);
    CHECK(invariantsHold(e));
}

// BF2: a moved-to OrderBook is fully usable (its location iterators still
// point into its own lists).
void fillForMove(OrderBook& a) {
    (void)a.addLimitOrder(1, Side::Buy, 100, 10);
    (void)a.addLimitOrder(2, Side::Buy, 100, 20);
    (void)a.addLimitOrder(3, Side::Sell, 105, 5, TimeInForce::GoodForDay);
}

void exerciseMovedBook(OrderBook& b) {
    CHECK(b.reduceOrder(1, 3));
    CHECK(b.cancelOrder(2));
    auto trades = b.addLimitOrder(4, Side::Sell, 100, 2);
    CHECK(trades.size() == 1 && trades[0].restingOrderId == 1 && trades[0].quantity == 2);
    CHECK(b.advanceToNextDay() == 1);
    CHECK(invariantsHold(b));
    auto orders = l3(b);
    CHECK(orders.size() == 1 && orders[0].id == 1 && orders[0].quantity == 1 && orders[0].price == 100);
    CHECK(b.orderCount() == 1 && !b.bestAsk().has_value());
}

// ---- CLI helpers (apps/cli_format.h) ----------------------------------------

void test_cli_format_ticks() {
    using cli::formatTicks;
    // BF10: exact integer formatting, never through a double.
    CHECK(formatTicks(0) == "0.00");
    CHECK(formatTicks(5) == "0.05");
    CHECK(formatTicks(10) == "0.10");
    CHECK(formatTicks(-1) == "-0.01");
    CHECK(formatTicks(-100) == "-1.00");
    CHECK(formatTicks(123456) == "1234.56");
    CHECK(formatTicks(9007199254740993) == "90071992547409.93"); // 2^53 + 1: a double would print ...92
    CHECK(formatTicks(kMaxValidPrice) == "46116860184273879.03");
    CHECK(formatTicks(kMinValidPrice) == "-46116860184273879.03");
    CHECK(formatTicks(std::numeric_limits<Price>::min()) == "-92233720368547758.08");
    CHECK(formatTicks(std::numeric_limits<Price>::max()) == "92233720368547758.07");
    CHECK(cli::padLeft("ab", 4) == "  ab" && cli::padLeft("abcdef", 4) == "abcdef" && cli::padLeft("", 2) == "  ");
}

void test_cli_parsers() {
    using cli::parseCount;
    using cli::parseId;
    using cli::parsePrice;
    using cli::parseQuantity;
    using cli::parseTif;

    // BF9: ids are plain digits; no sign, junk, trailing text or overflow.
    CHECK(parseId("0") == OrderId{0});
    CHECK(parseId("42") == OrderId{42});
    CHECK(parseId("007") == OrderId{7});
    CHECK(parseId("18446744073709551615") == std::numeric_limits<OrderId>::max());
    CHECK(!parseId("18446744073709551616"));
    CHECK(!parseId("99999999999999999999"));
    CHECK(!parseId(""));
    CHECK(!parseId("-1"));
    CHECK(!parseId("-18446744073709551615"));
    CHECK(!parseId("+1"));
    CHECK(!parseId("2xyz"));
    CHECK(!parseId("1.2"));
    CHECK(!parseId(" 1"));
    CHECK(!parseId("1 "));
    CHECK(!parseId("0x10"));
    CHECK(parseQuantity("0") == Quantity{0});
    CHECK(parseQuantity("18446744073709551615") == std::numeric_limits<Quantity>::max());
    CHECK(!parseQuantity("-5") && !parseQuantity("5e3") && !parseQuantity("18446744073709551616"));

    CHECK(parseCount("1") == size_t{1});
    CHECK(parseCount("25") == size_t{25});
    CHECK(!parseCount("0") && !parseCount("-1") && !parseCount("5x") && !parseCount(""));

    CHECK(parsePrice("100") == Price{10000});
    CHECK(parsePrice("100.") == Price{10000});
    CHECK(parsePrice("100.5") == Price{10050});
    CHECK(parsePrice("100.05") == Price{10005});
    CHECK(parsePrice("0") == Price{0});
    CHECK(parsePrice("0.01") == Price{1});
    CHECK(parsePrice("90071992547409.93") == Price{9007199254740993});
    CHECK(parsePrice("92233720368547758.07") == std::numeric_limits<Price>::max());
    CHECK(!parsePrice("92233720368547758.08"));
    CHECK(!parsePrice("100000000000000000000"));
    CHECK(!parsePrice("100.123")); // finer than a tick
    CHECK(!parsePrice(".5") && !parsePrice("") && !parsePrice("-1.00") && !parsePrice("1.2.3"));
    CHECK(!parsePrice("1e5") && !parsePrice("abc") && !parsePrice("1.x") && !parsePrice("1,00"));

    CHECK(parseTif("") == TimeInForce::GoodTillCancel);
    CHECK(parseTif("GTC") == TimeInForce::GoodTillCancel);
    CHECK(parseTif("ioc") == TimeInForce::FillAndKill && parseTif("Fak") == TimeInForce::FillAndKill);
    CHECK(parseTif("fok") == TimeInForce::FillOrKill && parseTif("gfd") == TimeInForce::GoodForDay);
    CHECK(!parseTif("day"));
}


void test_reference_move() {
    OrderBook a("A");
    fillForMove(a);
    OrderBook b(std::move(a));
    exerciseMovedBook(b);

    OrderBook src("SRC");
    fillForMove(src);
    OrderBook dst("DST");
    (void)dst.addLimitOrder(7, Side::Buy, 90, 1);
    (void)dst.addLimitOrder(8, Side::Sell, 120, 1);
    dst = std::move(src);
    CHECK(dst.symbol() == "SRC" && !dst.findOrder(7).has_value());
    exerciseMovedBook(dst);
}

} // namespace

// ---- invariant checker: corrupt private state, expect the right complaint ----

namespace orderbook {

struct InvariantTestAccess {
    static auto& bids(OrderBook& b) { return b.bids_; }
    static auto& asks(OrderBook& b) { return b.asks_; }
    static auto& locations(OrderBook& b) { return b.orderLocations_; }
    static auto& goodForDay(OrderBook& b) { return b.goodForDayOrders_; }

    static auto& levels(FastOrderBook& b) { return b.levels_; }
    static auto& bidBits(FastOrderBook& b) { return b.bidOccupied_; }
    static auto& askBits(FastOrderBook& b) { return b.askOccupied_; }
    static auto& pool(FastOrderBook& b) { return b.pool_; }
    static int32_t& freeHead(FastOrderBook& b) { return b.freeHead_; }
    static auto& idToSlot(FastOrderBook& b) { return b.idToSlot_; }
    static size_t& activeOrders(FastOrderBook& b) { return b.activeOrders_; }
    static auto& goodForDay(FastOrderBook& b) { return b.goodForDayOrders_; }
    static size_t& bestBidIdx(FastOrderBook& b) { return b.bestBidIdx_; }
    static size_t& bestAskIdx(FastOrderBook& b) { return b.bestAskIdx_; }
    static size_t& bidLevelCount(FastOrderBook& b) { return b.bidLevelCount_; }
    static size_t index(const FastOrderBook& b, Price p) { return b.index(p); }
    static void publish(FastOrderBook& b, Price bid, Price ask) {
        b.published_.bid.store(bid);
        b.published_.ask.store(ask);
    }
    static void publishSequence(FastOrderBook& b, uint64_t seq) { b.published_.seq.store(seq); }

    // Puts an order into the book without matching, keeping every structure
    // consistent -- so the only thing wrong afterwards is what the order
    // itself implies (e.g. a crossed book).
    static void forceRest(OrderBook& b, const Order& o) {
        auto& level = o.side == Side::Buy ? b.bids_[o.price] : b.asks_[o.price];
        level.orders.push_back(o);
        level.total += o.quantity;
        auto& loc = b.orderLocations_[o.id];
        loc.side = o.side;
        loc.price = o.price;
        loc.it = std::prev(level.orders.end());
    }
    static void forceRest(FastOrderBook& b, const Order& o) {
        b.reserveForSubmission(true, false);
        const int32_t slot = b.allocNode(o);
        b.pushBack(b.index(o.price), slot, o.side == Side::Buy);
        b.idToSlot_[o.id] = slot;
        b.activeOrders_ += 1;
        b.publishTouch();
    }
};

} // namespace orderbook

namespace {

using Access = orderbook::InvariantTestAccess;

// Runs checkInvariants(full) and returns the message, or "" if it passed.
template <typename Engine>
std::string invariantMessage(const Engine& b, bool full = true) {
    try {
        b.checkInvariants(full);
    } catch (const std::logic_error& e) {
        return e.what();
    }
    return "";
}

bool mentions(const std::string& message, const char* tag) { return message.find(tag) != std::string::npos; }

#define CHECK_VIOLATION(book, tag)                                                            \
    do {                                                                                      \
        const std::string message_ = invariantMessage(book);                                  \
        CHECK(mentions(message_, tag));                                                       \
        if (!mentions(message_, tag)) std::cerr << "  got: '" << message_ << "'\n";           \
    } while (0)

// Builds a small valid book, checks it passes, then hands it to `corrupt`.
template <typename Fn>
void withRefBook(Fn&& corrupt) {
    OrderBook b("INV");
    (void)b.addLimitOrder(1, Side::Buy, 100, 10);
    (void)b.addLimitOrder(2, Side::Buy, 100, 20);
    (void)b.addLimitOrder(3, Side::Buy, 99, 30, TimeInForce::GoodForDay);
    (void)b.addLimitOrder(4, Side::Sell, 105, 40);
    CHECK(invariantMessage(b).empty());
    corrupt(b);
}

void test_reference_invariants() {
    currentEngine = "OrderBook invariants";
    withRefBook([](OrderBook& b) {
        Access::bids(b)[50]; // an empty level
        CHECK_VIOLATION(b, "R1:");
    });
    withRefBook([](OrderBook& b) {
        Access::bids(b).begin()->second.orders.front().quantity = 0;
        CHECK_VIOLATION(b, "R2:");
    });
    withRefBook([](OrderBook& b) {
        Access::asks(b).begin()->second.orders.front().side = Side::Buy;
        CHECK_VIOLATION(b, "R2:");
    });
    withRefBook([](OrderBook& b) {
        auto& queue = Access::bids(b).begin()->second.orders; // ids 1, 2 at 100
        queue.front().sequence = queue.back().sequence + 1;
        CHECK_VIOLATION(b, "R3:");
    });
    withRefBook([](OrderBook& b) {
        Access::locations(b)[2].price = 101;
        CHECK_VIOLATION(b, "R4:");
    });
    withRefBook([](OrderBook& b) {
        Access::locations(b)[2].it = Access::locations(b)[1].it;
        CHECK_VIOLATION(b, "R4:");
    });
    withRefBook([](OrderBook& b) {
        Access::locations(b)[77] = Access::locations(b)[1]; // a ghost entry
        CHECK_VIOLATION(b, "R5:");
    });
    withRefBook([](OrderBook& b) {
        Access::forceRest(b, Order{9, Side::Sell, OrderType::Limit, TimeInForce::GoodTillCancel, 100, 1, 1000});
        CHECK_VIOLATION(b, "R6:");
    });
    withRefBook([](OrderBook& b) {
        Access::goodForDay(b).clear();
        CHECK_VIOLATION(b, "R7:");
    });
    withRefBook([](OrderBook& b) {
        Access::bids(b).begin()->second.total += 1; // a skewed cached level total
        CHECK_VIOLATION(b, "R8:");
    });
    withRefBook([](OrderBook& b) {
        Access::asks(b).begin()->second.total = 0;
        CHECK_VIOLATION(b, "R8:");
    });
}

// [-64, 66): 130 levels, so the last bitmap word has padding bits.
template <typename Fn>
void withFastBook(Fn&& corrupt) {
    FastOrderBook b("INV", -64, 66, 4, 100);
    (void)b.addLimitOrder(1, Side::Buy, 0, 10);  // index 64
    (void)b.addLimitOrder(2, Side::Buy, 0, 20);
    (void)b.addLimitOrder(3, Side::Buy, 0, 30);
    (void)b.addLimitOrder(4, Side::Buy, -10, 5, TimeInForce::GoodForDay); // index 54
    (void)b.addLimitOrder(5, Side::Sell, 10, 40); // index 74
    (void)b.addLimitOrder(6, Side::Sell, 20, 1);
    (void)b.addLimitOrder(7, Side::Buy, -20, 1);
    CHECK(b.cancelOrder(7)); // leaves one slot on the free list
    CHECK(invariantMessage(b).empty());
    corrupt(b);
}

void test_fast_invariants() {
    currentEngine = "FastOrderBook invariants";
    const auto idx = [](const FastOrderBook& b, Price p) { return Access::index(b, p); };

    withFastBook([](FastOrderBook& b) {
        Access::bidBits(b).back() |= uint64_t{1} << 5; // index 133 >= 130 levels
        CHECK_VIOLATION(b, "F1:");
    });
    withFastBook([&](FastOrderBook& b) {
        const size_t i = idx(b, 0);
        Access::askBits(b)[i / 64] |= uint64_t{1} << (i % 64);
        CHECK_VIOLATION(b, "F2:");
    });
    withFastBook([&](FastOrderBook& b) {
        Access::levels(b)[idx(b, 0)].totalQty += 1;
        CHECK_VIOLATION(b, "F3: totalQty");
    });
    withFastBook([&](FastOrderBook& b) {
        auto& lvl = Access::levels(b)[idx(b, 0)];
        Access::pool(b)[static_cast<size_t>(Access::pool(b)[static_cast<size_t>(lvl.head)].next)].prev = -1;
        CHECK_VIOLATION(b, "F3: prev link");
    });
    withFastBook([&](FastOrderBook& b) {
        // Unlink the middle node of three without fixing the count.
        auto& pool = Access::pool(b);
        auto& lvl = Access::levels(b)[idx(b, 0)];
        const int32_t head = lvl.head;
        const int32_t middle = pool[static_cast<size_t>(head)].next;
        const int32_t last = pool[static_cast<size_t>(middle)].next;
        pool[static_cast<size_t>(head)].next = last;
        pool[static_cast<size_t>(last)].prev = head;
        CHECK_VIOLATION(b, "F3: orderCount");
    });
    withFastBook([&](FastOrderBook& b) {
        Access::levels(b)[idx(b, 0)].tail = Access::levels(b)[idx(b, 0)].head;
        CHECK_VIOLATION(b, "F3: tail");
    });
    withFastBook([](FastOrderBook& b) {
        Access::idToSlot(b)[2] = Access::idToSlot(b)[1];
        CHECK_VIOLATION(b, "F3: idToSlot_");
    });
    withFastBook([](FastOrderBook& b) {
        Access::activeOrders(b) += 1;
        CHECK_VIOLATION(b, "F4:");
    });
    withFastBook([](FastOrderBook& b) {
        Access::idToSlot(b)[50] = Access::freeHead(b); // id points at a dead slot
        CHECK_VIOLATION(b, "F4:");
    });
    withFastBook([](FastOrderBook& b) {
        Access::pool(b).push_back(Access::pool(b).back()); // a slot nobody owns
        CHECK_VIOLATION(b, "F5: pool leak");
    });
    withFastBook([](FastOrderBook& b) {
        auto& pool = Access::pool(b);
        pool[static_cast<size_t>(Access::freeHead(b))].next = Access::idToSlot(b)[1];
        CHECK_VIOLATION(b, "F5: free list holds live slot");
    });
    withFastBook([](FastOrderBook& b) {
        Access::freeHead(b) = Access::idToSlot(b)[2];
        CHECK_VIOLATION(b, "F5: free list holds live slot");
    });
    withFastBook([](FastOrderBook& b) {
        auto& pool = Access::pool(b);
        pool[static_cast<size_t>(Access::freeHead(b))].next = Access::freeHead(b); // a cycle
        CHECK_VIOLATION(b, "F5:");
    });
    withFastBook([](FastOrderBook& b) {
        Access::pool(b)[static_cast<size_t>(Access::freeHead(b))].levelIndex = 3;
        CHECK_VIOLATION(b, "F5: free slot");
    });
    withFastBook([](FastOrderBook& b) {
        Access::freeHead(b) = -1; // the free slot leaks
        CHECK_VIOLATION(b, "F5: pool leak");
    });
    withFastBook([&](FastOrderBook& b) {
        Access::bestBidIdx(b) = idx(b, -5); // below the real best bid at 0
        CHECK_VIOLATION(b, "F6: bid");
    });
    withFastBook([&](FastOrderBook& b) {
        Access::bestAskIdx(b) = static_cast<size_t>(-1); // "empty", but asks rest
        CHECK_VIOLATION(b, "F6: ask");
    });
    withFastBook([](FastOrderBook& b) {
        Access::bidLevelCount(b) += 1;
        CHECK_VIOLATION(b, "F6: bid");
    });
    withFastBook([](FastOrderBook& b) {
        Access::publish(b, 1, 10); // best bid is 0
        CHECK_VIOLATION(b, "F7:");
    });
    withFastBook([](FastOrderBook& b) {
        Access::publishSequence(b, 7); // left mid-update
        CHECK_VIOLATION(b, "F7: published touch left mid-update");
    });
    withFastBook([](FastOrderBook& b) {
        Access::forceRest(b, Order{9, Side::Sell, OrderType::Limit, TimeInForce::GoodTillCancel, -1, 1, 1000});
        CHECK_VIOLATION(b, "F8:");
    });
    withFastBook([](FastOrderBook& b) {
        Access::goodForDay(b).clear();
        CHECK_VIOLATION(b, "F9:");
    });
    withFastBook([&](FastOrderBook& b) {
        Access::levels(b)[idx(b, 30)].totalQty = 7; // unoccupied level
        CHECK(invariantMessage(b, false).empty()); // only the full scan looks there
        CHECK_VIOLATION(b, "F10:");
    });
}

} // namespace

int main() {
    runAll<OrderBook>("OrderBook");
    runAll<FastOrderBook>("FastOrderBook");

    currentEngine = "FastOrderBook";
    test_fast_published_touch_mirrors_best_prices();
    test_fast_bounds_checking();
    test_fast_rejects_empty_price_range();
    test_fast_nonzero_min_price_matching();
    test_fast_ladder_edges_and_word_boundaries();
    test_fast_constructor_validation();
    test_fast_ladders_at_the_domain_edges();
    test_fast_best_moves_across_the_whole_ladder();
    test_fast_pool_growth();
    test_fast_published_touch_after_every_kind_of_call();

    currentEngine = "OrderBook";
    test_reference_price_domain();
    test_reference_move();

    currentEngine = "cli_format";
    test_cli_format_ticks();
    test_cli_parsers();

    test_reference_invariants();
    test_fast_invariants();

    if (failures == 0) {
        std::cout << "unit tests: all " << checks << " checks passed\n";
        return 0;
    }
    std::cout << "unit tests: " << failures << " of " << checks << " checks FAILED\n";
    return 1;
}
