// Unit tests for both matching engines.
//
// Every behavioural scenario is written once, as a template over the engine
// type, and run against both OrderBook (reference) and FastOrderBook
// (optimized) -- the two are specified to behave identically, so there is no
// reason to maintain two copies of the same test. Engine-specific behaviour
// (FastOrderBook's bounds checks and published touch price) is tested
// separately at the bottom.
//
// CHECK is a plain function-style macro, not assert(): it keeps working in
// Release / -DNDEBUG builds instead of silently compiling away.

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace orderbook;

namespace {

int failures = 0;
int checks   = 0;
const char* currentEngine = "";

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        ++checks;                                                                         \
        if (!(cond)) {                                                                    \
            std::cerr << "FAILED [" << currentEngine << "] " << __func__ << ": " << #cond \
                      << " (line " << __LINE__ << ")\n";                                 \
            ++failures;                                                                   \
        }                                                                                 \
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

// Uniform construction + uniform trade result type for both engines.
template <typename Engine> Engine makeBook();
template <> OrderBook makeBook<OrderBook>() { return OrderBook("TEST"); }
template <> FastOrderBook makeBook<FastOrderBook>() {
    return FastOrderBook("TEST", /*minPrice=*/0, /*maxPrice=*/100000, /*expectedOrders=*/16, /*maxOrderId=*/1000);
}

std::vector<Trade> toVec(const std::vector<Trade>& t) { return t; }
std::vector<Trade> toVec(std::span<const Trade> t) { return {t.begin(), t.end()}; }

template <typename Engine>
std::vector<Trade> limit(Engine& b, OrderId id, Side side, Price price, Quantity qty,
                         TimeInForce tif = TimeInForce::GoodTillCancel) {
    return toVec(b.addLimitOrder(id, side, price, qty, tif));
}

template <typename Engine>
std::vector<Trade> market(Engine& b, OrderId id, Side side, Quantity qty) {
    return toVec(b.addMarketOrder(id, side, qty));
}

Quantity totalQty(const std::vector<Trade>& trades) {
    Quantity total = 0;
    for (const auto& t : trades) total += t.quantity;
    return total;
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

template <typename Engine>
void test_cancel_order() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10);
    CHECK(book.cancelOrder(1));
    CHECK(!book.cancelOrder(1)); // already canceled
    CHECK(!book.cancelOrder(999)); // never existed
    CHECK(!book.bestBid().has_value());
    CHECK(book.orderCount() == 0);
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

// ---- time in force --------------------------------------------------------

template <typename Engine>
void test_fill_and_kill_drops_remainder() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    auto trades = limit(book, 2, Side::Buy, 10000, 20, TimeInForce::FillAndKill);
    CHECK(trades.size() == 1 && trades[0].quantity == 5);
    CHECK(book.orderCount() == 0);
    CHECK(!book.bestBid().has_value());
}

template <typename Engine>
void test_fill_and_kill_zero_liquidity() {
    auto book = makeBook<Engine>();
    auto trades = limit(book, 1, Side::Buy, 10000, 10, TimeInForce::FillAndKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 0);
}

template <typename Engine>
void test_fill_or_kill_rejects_if_insufficient() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    auto trades = limit(book, 2, Side::Buy, 10000, 10, TimeInForce::FillOrKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 1); // resting order untouched
    CHECK(book.bestAsk() == 10000);
    auto asks = book.askLevels(1);
    CHECK(asks.size() == 1 && asks[0].totalQuantity == 5);
}

template <typename Engine>
void test_fill_or_kill_ignores_liquidity_beyond_limit() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    limit(book, 2, Side::Sell, 10100, 50); // plenty, but above the limit
    auto trades = limit(book, 3, Side::Buy, 10000, 10, TimeInForce::FillOrKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 2);
}

template <typename Engine>
void test_fill_or_kill_fills_across_multiple_levels() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Sell, 10000, 5);
    limit(book, 2, Side::Sell, 10010, 5);
    limit(book, 3, Side::Sell, 10020, 5);
    auto trades = limit(book, 4, Side::Buy, 10020, 15, TimeInForce::FillOrKill);
    CHECK(trades.size() == 3);
    CHECK(totalQty(trades) == 15);
    CHECK(book.orderCount() == 0);
}

template <typename Engine>
void test_good_for_day_pruned_by_advance_only_gfd() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    limit(book, 2, Side::Buy, 9950, 5); // plain GTC, must survive
    CHECK(book.currentDay() == 0);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.currentDay() == 1);
    CHECK(!book.cancelOrder(1));
    CHECK(book.cancelOrder(2));
}

template <typename Engine>
void test_good_for_day_already_gone_is_harmless() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    CHECK(book.cancelOrder(1));
    CHECK(book.advanceToNextDay() == 0);
}

template <typename Engine>
void test_good_for_day_survives_partial_fill_then_gets_pruned() {
    auto book = makeBook<Engine>();
    limit(book, 1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    auto trades = limit(book, 2, Side::Sell, 10000, 4);
    CHECK(trades.size() == 1 && trades[0].quantity == 4);
    CHECK(book.orderCount() == 1);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.orderCount() == 0);
}

// ---- regression tests for bugs fixed on this branch -----------------------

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

// Bug: a stale GoodForDay entry (order already filled) whose id was later
// reused by a GTC order caused advanceToNextDay() to cancel the GTC order.
template <typename Engine>
void test_good_for_day_does_not_prune_reused_id() {
    auto book = makeBook<Engine>();
    limit(book, 7, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    limit(book, 8, Side::Sell, 10000, 10); // fully fills GFD #7
    limit(book, 7, Side::Buy, 9500, 3);    // new GTC order reusing id 7
    CHECK(book.advanceToNextDay() == 0);
    CHECK(book.orderCount() == 1);
    CHECK(book.bestBid() == 9500);
}

template <typename Engine>
void test_good_for_day_reused_id_that_is_also_gfd_is_pruned_once() {
    auto book = makeBook<Engine>();
    limit(book, 7, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    CHECK(book.cancelOrder(7));
    limit(book, 7, Side::Buy, 9500, 3, TimeInForce::GoodForDay);
    CHECK(book.advanceToNextDay() == 1);
    CHECK(book.orderCount() == 0);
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
    test_cancel_order<Engine>();
    test_cancel_keeps_rest_of_queue_in_order<Engine>();
    test_market_order_sweeps_and_never_rests<Engine>();
    test_market_order_on_empty_book<Engine>();
    test_reduce_order<Engine>();
    test_reduce_keeps_time_priority<Engine>();
    test_fill_and_kill_drops_remainder<Engine>();
    test_fill_and_kill_zero_liquidity<Engine>();
    test_fill_or_kill_rejects_if_insufficient<Engine>();
    test_fill_or_kill_ignores_liquidity_beyond_limit<Engine>();
    test_fill_or_kill_fills_across_multiple_levels<Engine>();
    test_good_for_day_pruned_by_advance_only_gfd<Engine>();
    test_good_for_day_already_gone_is_harmless<Engine>();
    test_good_for_day_survives_partial_fill_then_gets_pruned<Engine>();
    test_duplicate_resting_id_is_rejected<Engine>();
    test_id_can_be_reused_after_fill_or_cancel<Engine>();
    test_zero_quantity_is_rejected<Engine>();
    test_good_for_day_does_not_prune_reused_id<Engine>();
    test_good_for_day_reused_id_that_is_also_gfd_is_pruned_once<Engine>();
    test_huge_depth_request_is_safe<Engine>();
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
}

void test_fast_bounds_checking() {
    FastOrderBook book("TEST", 100, 1000, 16, 100);
    auto throwsOutOfRange = [](auto&& fn) {
        try { fn(); } catch (const std::out_of_range&) { return true; } catch (...) { return false; }
        return false;
    };
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(1, Side::Buy, 1000, 1); })); // max is exclusive
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(1, Side::Buy, 99, 1); }));
    CHECK(throwsOutOfRange([&] { (void)book.addLimitOrder(100, Side::Buy, 500, 1); })); // id >= maxOrderId
    CHECK(throwsOutOfRange([&] { (void)book.addMarketOrder(100, Side::Buy, 1); }));
    CHECK(book.orderCount() == 0);
    (void)book.addLimitOrder(1, Side::Buy, 100, 1); // both edges of the ladder work
    (void)book.addLimitOrder(2, Side::Sell, 999, 1);
    CHECK(book.bestBid() == 100 && book.bestAsk() == 999);
    CHECK(!book.cancelOrder(5000)); // out-of-range id is just "unknown"
}

void test_fast_rejects_empty_price_range() {
    bool threw = false;
    try { FastOrderBook book("TEST", 100, 100); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

} // namespace

int main() {
    runAll<OrderBook>("OrderBook");
    runAll<FastOrderBook>("FastOrderBook");

    currentEngine = "FastOrderBook";
    test_fast_published_touch_mirrors_best_prices();
    test_fast_bounds_checking();
    test_fast_rejects_empty_price_range();

    if (failures == 0) {
        std::cout << "unit tests: all " << checks << " checks passed\n";
        return 0;
    }
    std::cout << "unit tests: " << failures << " of " << checks << " checks FAILED\n";
    return 1;
}
