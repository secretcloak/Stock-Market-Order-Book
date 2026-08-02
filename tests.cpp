#include "order_book.h"

#include <iostream>

using namespace orderbook;

namespace {
int failures = 0;
}

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "FAILED: " << #cond << " (line " << __LINE__ << ")\n"; \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

void test_resting_order_when_no_cross() {
    OrderBook book("TEST");
    auto trades = book.addLimitOrder(1, Side::Buy, 10000, 100);
    CHECK(trades.empty());
    CHECK(book.bestBid().has_value() && *book.bestBid() == 10000);
    CHECK(!book.bestAsk().has_value());
}

void test_partial_fill_and_price_priority() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10100, 10);
    book.addLimitOrder(2, Side::Sell, 10000, 10); // better price, should fill first
    auto trades = book.addLimitOrder(3, Side::Buy, 10100, 15);
    CHECK(trades.size() == 2);
    CHECK(trades[0].restingOrderId == 2); // best price (100.00) matched first
    CHECK(trades[0].quantity == 10);
    CHECK(trades[1].restingOrderId == 1);
    CHECK(trades[1].quantity == 5);
    CHECK(book.bestAsk().has_value() && *book.bestAsk() == 10100);
}

void test_time_priority_within_price_level() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10000, 10); // arrives first
    book.addLimitOrder(2, Side::Sell, 10000, 10); // arrives second, same price
    auto trades = book.addLimitOrder(3, Side::Buy, 10000, 12);
    CHECK(trades.size() == 2);
    CHECK(trades[0].restingOrderId == 1);
    CHECK(trades[0].quantity == 10);
    CHECK(trades[1].restingOrderId == 2);
    CHECK(trades[1].quantity == 2);
}

void test_cancel_order() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Buy, 10000, 10);
    CHECK(book.cancelOrder(1));
    CHECK(!book.cancelOrder(1)); // already canceled
    CHECK(!book.bestBid().has_value());
}

void test_market_order_sweeps_and_never_rests() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10000, 5);
    book.addLimitOrder(2, Side::Sell, 10100, 5);
    auto trades = book.addMarketOrder(3, Side::Buy, 100); // more than available
    CHECK(trades.size() == 2);
    Quantity totalFilled = 0;
    for (auto& t : trades) totalFilled += t.quantity;
    CHECK(totalFilled == 10);
    CHECK(!book.bestAsk().has_value()); // book emptied
    CHECK(book.orderCount() == 0);      // market order does not rest even though unfilled
}

void test_reduce_order() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Buy, 10000, 10);
    CHECK(book.reduceOrder(1, 4));
    CHECK(!book.reduceOrder(1, 4));  // not strictly smaller -> rejected
    CHECK(!book.reduceOrder(1, 40)); // increase not allowed
    auto trades = book.addLimitOrder(2, Side::Sell, 10000, 100);
    CHECK(trades.size() == 1);
    CHECK(trades[0].quantity == 4); // confirms the reduced quantity took effect
}

void test_fill_and_kill_drops_remainder() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10000, 5); // only 5 available
    auto trades = book.addLimitOrder(2, Side::Buy, 10000, 20, TimeInForce::FillAndKill);
    CHECK(trades.size() == 1 && trades[0].quantity == 5); // fills what it can
    CHECK(book.orderCount() == 0);        // the other 15 is dropped, not resting
    CHECK(!book.bestBid().has_value());   // proof it never touched the book as a resting order
}

void test_fill_and_kill_zero_liquidity() {
    OrderBook book("TEST"); // completely empty book
    auto trades = book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::FillAndKill);
    CHECK(trades.empty());
    CHECK(book.orderCount() == 0);
}

void test_fill_or_kill_rejects_if_insufficient() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10000, 5); // only 5 available, order wants 10
    auto trades = book.addLimitOrder(2, Side::Buy, 10000, 10, TimeInForce::FillOrKill);
    CHECK(trades.empty());                // rejected outright -- no partial fill happened
    CHECK(book.orderCount() == 1);        // order #1 is untouched, still resting at full size
    CHECK(book.bestAsk() == 10000);
}

void test_fill_or_kill_fills_across_multiple_levels() {
    OrderBook book("TEST");
    book.addLimitOrder(1, Side::Sell, 10000, 5);
    book.addLimitOrder(2, Side::Sell, 10010, 5);
    book.addLimitOrder(3, Side::Sell, 10020, 5); // total 15 available across 3 levels
    auto trades = book.addLimitOrder(4, Side::Buy, 10020, 15, TimeInForce::FillOrKill);
    CHECK(trades.size() == 3);            // proves the feasibility check looks past one level
    Quantity total = 0;
    for (auto& t : trades) total += t.quantity;
    CHECK(total == 15);
    CHECK(book.orderCount() == 0);        // fully consumed, nothing left resting on either side
}

void test_good_for_day_pruned_by_advance_only_gfd() {
    OrderBook book("TEST");
    (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    (void)book.addLimitOrder(2, Side::Buy, 9950, 5); // plain GTC, must survive
    CHECK(book.currentDay() == 0);

    size_t pruned = book.advanceToNextDay();
    CHECK(pruned == 1);
    CHECK(book.currentDay() == 1);
    CHECK(!book.cancelOrder(1));          // gone
    CHECK(book.cancelOrder(2));           // still there (and now removed by this call)
}

void test_good_for_day_already_gone_is_harmless() {
    OrderBook book("TEST");
    (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    CHECK(book.cancelOrder(1));           // manually canceled before day-end
    size_t pruned = book.advanceToNextDay();
    CHECK(pruned == 0);                   // no double-counting, no crash on the stale id
}

void test_good_for_day_survives_partial_fill_then_gets_pruned() {
    OrderBook book("TEST");
    (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
    auto trades = book.addLimitOrder(2, Side::Sell, 10000, 4); // partial fill, leaves 6 resting
    CHECK(trades.size() == 1 && trades[0].quantity == 4);
    CHECK(book.orderCount() == 1);
    size_t pruned = book.advanceToNextDay();
    CHECK(pruned == 1);
    CHECK(book.orderCount() == 0);
}

int main() {
    test_resting_order_when_no_cross();
    test_partial_fill_and_price_priority();
    test_time_priority_within_price_level();
    test_cancel_order();
    test_market_order_sweeps_and_never_rests();
    test_reduce_order();
    test_fill_and_kill_drops_remainder();
    test_fill_and_kill_zero_liquidity();
    test_fill_or_kill_rejects_if_insufficient();
    test_fill_or_kill_fills_across_multiple_levels();
    test_good_for_day_pruned_by_advance_only_gfd();
    test_good_for_day_already_gone_is_harmless();
    test_good_for_day_survives_partial_fill_then_gets_pruned();

    if (failures == 0) {
        std::cout << "All tests passed.\n";
    } else {
        std::cout << failures << " check(s) failed.\n";
    }
    return failures == 0 ? 0 : 1;
}
