#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace orderbook {

enum class Side { Buy, Sell };
enum class OrderType { Limit, Market };

// Whether/how long a LIMIT order is allowed to rest if it doesn't fill
// immediately. Kept as its own dimension rather than folded into OrderType:
// "what price constraint does this order have" (Limit vs Market) and "what
// happens if it can't fill right away" (GoodTillCancel vs FillAndKill vs
// FillOrKill) are independent questions. A Market order is inherently
// FillAndKill-like already (never rests), so it doesn't need this field.
enum class TimeInForce {
    GoodTillCancel,  // rest indefinitely until filled or canceled (the existing/default behavior)
    FillAndKill,     // aka IOC: fill whatever's immediately available, drop the rest, never rest
    FillOrKill,      // aka FOK: fill completely right now, or not at all -- no partial fills
    GoodForDay,      // rests like GoodTillCancel, but is pruned by advanceToNextDay()

    // GoodForDay is deliberately NOT tied to a wall clock or a background
    // thread inside this class. The engine has no idea what time it is and
    // never spawns anything -- advanceToNextDay() is a plain method that
    // whatever owns this book calls when it decides a day has ended (a
    // scheduler, a backtest driver, a cron trigger, whatever). That keeps
    // the single-owning-thread, lock-free design intact: there's no
    // condition variable to lose a wakeup on and no mutex for a re-entrant
    // cancel to deadlock on, because there's no thread here to race with.
};

using OrderId  = uint64_t;
using Price    = int64_t;   // integer ticks (e.g. cents) -- never use float/double for money
using Quantity = uint64_t;
using Sequence = uint64_t;

struct Order {
    OrderId      id;
    Side         side;
    OrderType    type;
    TimeInForce  tif;     // meaningful for Limit orders; Market orders behave as FillAndKill regardless
    Price        price;     // unused for Market orders
    Quantity     quantity;  // remaining (unfilled) quantity
    Sequence     sequence;  // arrival order, used for FIFO priority within a price level
};

struct Trade {
    OrderId  restingOrderId;   // order that was already sitting in the book
    OrderId  incomingOrderId;  // order that arrived and crossed the spread
    Price    price;            // trades execute at the resting order's price
    Quantity quantity;
    Sequence sequence;
};

struct BookLevel {
    Price    price;
    Quantity totalQuantity;
    size_t   orderCount;
};

class OrderBook {
public:
    explicit OrderBook(std::string symbol);

    // Adds a limit order. It matches immediately against the opposite side
    // wherever prices cross. What happens to any unfilled remainder depends
    // on tif: GoodTillCancel (default) rests it, FillAndKill drops it, and
    // FillOrKill either fills the whole thing right now or touches the book
    // not at all (checked up front, before any matching happens).
    //
    // Throws std::invalid_argument (book untouched) if quantity is 0 or if
    // an order with this id is currently resting. An id may be reused once
    // its previous order has fully filled or been canceled.
    std::vector<Trade> addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                      TimeInForce tif = TimeInForce::GoodTillCancel);

    // Adds a market order. It matches immediately at whatever prices are
    // available; any unfilled remainder is discarded rather than resting.
    // Same validation (and exceptions) as addLimitOrder.
    std::vector<Trade> addMarketOrder(OrderId id, Side side, Quantity quantity);

    // Cancels a resting order. Returns false if the id is unknown.
    bool cancelOrder(OrderId id);

    // Shrinks a resting order's quantity in place, preserving its time
    // priority. Returns false if the id is unknown or newQuantity doesn't
    // strictly decrease it (use cancelOrder to remove an order entirely).
    bool reduceOrder(OrderId id, Quantity newQuantity);

    // Cancels every still-resting GoodForDay order and advances the day
    // counter. Call this whenever the owning thread decides "today" has
    // ended -- there's no clock in here, so nothing happens unless this is
    // called. Returns how many orders were pruned.
    size_t advanceToNextDay();
    size_t currentDay() const { return currentDay_; }

    std::optional<Price> bestBid() const;
    std::optional<Price> bestAsk() const;
    std::optional<Price> spread() const;

    // Aggregated depth, best price first, at most `depth` levels per side.
    std::vector<BookLevel> bidLevels(size_t depth) const;
    std::vector<BookLevel> askLevels(size_t depth) const;

    size_t orderCount() const { return orderLocations_.size(); }
    const std::string& symbol() const { return symbol_; }

    // ---- read-only per-order (L3) view ------------------------------------

    // A copy of the resting order with this id (type is always Limit and
    // quantity is the remaining quantity), or nullopt if no order with this
    // id is resting.
    std::optional<Order> findOrder(OrderId id) const noexcept;

    // Calls f(const Order&) for every resting order on one side, best price
    // first and FIFO (arrival order) within a price level -- exactly the
    // order in which an incoming order would match them. f must not mutate
    // the book: doing so is undefined behaviour, just like using an iterator
    // after the container it points into has been modified.
    template <typename F>
    void forEachOrder(Side side, F&& f) const {
        if (side == Side::Buy) {
            for (const auto& level : bids_) for (const Order& o : level.second) f(o);
        } else {
            for (const auto& level : asks_) for (const Order& o : level.second) f(o);
        }
    }

    // Convenience wrapper over the same traversal: copies at most maxOrders
    // orders of one side, in forEachOrder's order.
    std::vector<Order> orders(Side side, size_t maxOrders = std::numeric_limits<size_t>::max()) const;

    // Verifies every internal invariant of the book and throws
    // std::logic_error naming the first violated one ("R1".."R7") and where
    // it was found. O(orders); fullLevelScan is accepted for symmetry with
    // FastOrderBook and has no extra effect here. Always compiled; when
    // ORDERBOOK_CHECK_INVARIANTS is defined while building the library,
    // every mutating public method also calls it before returning.
    void checkInvariants(bool fullLevelScan = false) const;

private:
    // Test-only backdoor used to corrupt private state on purpose and check
    // that checkInvariants() notices. Declared here, defined only in tests.
    friend struct InvariantTestAccess;

    struct OrderLocation {
        Side side;
        Price price;
        std::list<Order>::iterator it;
    };

    // Bids sorted highest price first; asks sorted lowest price first.
    // Within a level, std::list preserves FIFO arrival order.
    std::map<Price, std::list<Order>, std::greater<Price>> bids_;
    std::map<Price, std::list<Order>, std::less<Price>>    asks_;
    std::unordered_map<OrderId, OrderLocation> orderLocations_;

    std::string symbol_;
    Sequence    nextSequence_ = 0;
    size_t      currentDay_ = 0;

    // GoodForDay orders entered since the last day-end. May contain stale
    // entries for orders that were already filled/canceled before day-end.
    // Each entry carries the order's sequence number, so a stale entry can
    // never cancel a *different* order that later reused the same id --
    // advanceToNextDay() only cancels when both id and sequence still match.
    // Bounded by one day's worth of GFD orders: fully drained on every call.
    struct GoodForDayEntry {
        OrderId  id;
        Sequence sequence;
    };
    std::vector<GoodForDayEntry> goodForDayOrders_;

    void validateNewOrder(OrderId id, Quantity quantity) const;

    std::vector<Trade> match(Order& incoming);

    // Sums crossable resting liquidity on the opposite side, in price order,
    // stopping the instant it's proven enough exists (or proven it doesn't
    // once price no longer qualifies) -- never scans past what's needed.
    bool canFullyFill(Side side, Price price, Quantity quantity) const;
};

} // namespace orderbook
