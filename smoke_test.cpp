#include "fast_order_book.h"

#include <cassert>
#include <iostream>

using namespace orderbook;

int main() {
    // rests, no cross
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        auto t = book.addLimitOrder(1, Side::Buy, 10000, 50);
        assert(t.empty());
        assert(book.bestBid() == 10000);
        assert(!book.bestAsk().has_value());
    }

    // price priority: better-priced ask should fill first
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10100, 10);
        (void)book.addLimitOrder(2, Side::Sell, 10000, 10); // better price than #1
        auto t = book.addLimitOrder(3, Side::Buy, 10100, 15);
        assert(t.size() == 2);
        assert(t[0].restingOrderId == 2 && t[0].quantity == 10);
        assert(t[1].restingOrderId == 1 && t[1].quantity == 5);
    }

    // time priority within a level
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10200, 10); // first in
        (void)book.addLimitOrder(2, Side::Sell, 10200, 10); // second in
        auto t = book.addLimitOrder(3, Side::Buy, 10200, 12);
        assert(t.size() == 2);
        assert(t[0].restingOrderId == 1 && t[0].quantity == 10);
        assert(t[1].restingOrderId == 2 && t[1].quantity == 2);
    }

    // cancel
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 10000, 10);
        assert(book.cancelOrder(1));
        assert(!book.cancelOrder(1));
        assert(!book.bestBid().has_value());
    }

    // market order sweeps and never rests
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10000, 5);
        (void)book.addLimitOrder(2, Side::Sell, 10100, 5);
        auto t = book.addMarketOrder(3, Side::Buy, 100);
        Quantity filled = 0;
        for (auto& tr : t) filled += tr.quantity;
        assert(filled == 10);
        assert(!book.bestAsk().has_value());
        assert(book.orderCount() == 0);
    }

    // reduce
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 9900, 20);
        assert(book.reduceOrder(1, 5));
        assert(!book.reduceOrder(1, 5));  // not strictly smaller
        assert(!book.reduceOrder(1, 40)); // increase not allowed
        auto t = book.addLimitOrder(2, Side::Sell, 9900, 100);
        assert(t.size() == 1 && t[0].quantity == 5);
    }

    // published touch mirrors bestBid/bestAsk
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 10000, 10);
        (void)book.addLimitOrder(2, Side::Sell, 10100, 10);
        assert(book.publishedBestBid() == book.bestBid().value());
        assert(book.publishedBestAsk() == book.bestAsk().value());
    }

    // bounds checking
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        bool threw = false;
        try { (void)book.addLimitOrder(1, Side::Buy, 999999, 1); } catch (const std::out_of_range&) { threw = true; }
        assert(threw);

        threw = false;
        try { (void)book.addLimitOrder(500, Side::Buy, 10000, 1); } catch (const std::out_of_range&) { threw = true; }
        assert(threw);
    }

    // FillAndKill: fills what's available, drops the remainder, never rests
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10000, 5);
        auto t = book.addLimitOrder(2, Side::Buy, 10000, 20, TimeInForce::FillAndKill);
        assert(t.size() == 1 && t[0].quantity == 5);
        assert(book.orderCount() == 0);
        assert(!book.bestBid().has_value());
    }

    // FillAndKill against an empty book: nothing to fill, nothing rests
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        auto t = book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::FillAndKill);
        assert(t.empty());
        assert(book.orderCount() == 0);
    }

    // FillOrKill: insufficient liquidity -> rejected outright, book untouched
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10000, 5);
        auto t = book.addLimitOrder(2, Side::Buy, 10000, 10, TimeInForce::FillOrKill);
        assert(t.empty());
        assert(book.orderCount() == 1);
        assert(book.bestAsk() == 10000);
    }

    // FillOrKill: enough liquidity spread across multiple levels -> fully fills
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Sell, 10000, 5);
        (void)book.addLimitOrder(2, Side::Sell, 10010, 5);
        (void)book.addLimitOrder(3, Side::Sell, 10020, 5);
        auto t = book.addLimitOrder(4, Side::Buy, 10020, 15, TimeInForce::FillOrKill);
        assert(t.size() == 3);
        Quantity total = 0;
        for (auto& tr : t) total += tr.quantity;
        assert(total == 15);
        assert(book.orderCount() == 0);
    }

    // GoodForDay: pruned by advanceToNextDay, plain GTC order survives
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
        (void)book.addLimitOrder(2, Side::Buy, 9950, 5);
        assert(book.currentDay() == 0);

        size_t pruned = book.advanceToNextDay();
        assert(pruned == 1);
        assert(book.currentDay() == 1);
        assert(!book.cancelOrder(1));
        assert(book.cancelOrder(2));
    }

    // GoodForDay canceled manually before day-end: advance is a harmless no-op for it
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
        assert(book.cancelOrder(1));
        size_t pruned = book.advanceToNextDay();
        assert(pruned == 0);
    }

    // GoodForDay that partially fills still gets pruned for its remainder
    {
        FastOrderBook book("TEST", 0, 100000, 16, 100);
        (void)book.addLimitOrder(1, Side::Buy, 10000, 10, TimeInForce::GoodForDay);
        auto t = book.addLimitOrder(2, Side::Sell, 10000, 4);
        assert(t.size() == 1 && t[0].quantity == 4);
        assert(book.orderCount() == 1);
        size_t pruned = book.advanceToNextDay();
        assert(pruned == 1);
        assert(book.orderCount() == 0);
    }

    std::cout << "smoke test: all assertions passed\n";
    return 0;
}
