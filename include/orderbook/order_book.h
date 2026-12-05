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

// The price domain shared by both engines: every price either engine accepts
// lies in [kMinValidPrice, kMaxValidPrice] (about +/-4.6e18 ticks). Keeping
// prices inside +/-(2^62-1) means ask - bid <= 2^63 - 2, so spread() can never
// overflow, and FastOrderBook::kNoPrice (INT64_MIN) can never be a real price.
inline constexpr Price kMaxValidPrice = (Price{1} << 62) - 1;
inline constexpr Price kMinValidPrice = -kMaxValidPrice;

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

// Copy/move: OrderBook is move-only. A copy would share nothing with its
// source but its std::list iterators (orderLocations_ points into the source's
// lists), so copying is deleted. Moving is fine: element iterators stay valid
// across a container move. The moves are not noexcept, because on some
// standard libraries (MSVC) moving a std::list / std::unordered_map allocates
// a new sentinel node for the moved-from object.
//
// Exception guarantees: cancelOrder, reduceOrder and advanceToNextDay never
// throw. addLimitOrder/addMarketOrder validate everything before touching the
// book, so every documented exception leaves the book untouched; if memory
// runs out during the call (std::bad_alloc) they give the basic guarantee: the
// book stays consistent (checkInvariants() passes) but the trades of the
// throwing call may have happened and are lost. FastOrderBook gives the strong
// guarantee instead -- see fast_order_book.h.
class OrderBook {
public:
    explicit OrderBook(std::string symbol);

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;
    OrderBook(OrderBook&&) = default;
    OrderBook& operator=(OrderBook&&) = default;
    ~OrderBook() = default;

    // Adds a limit order. It matches immediately against the opposite side
    // wherever prices cross. What happens to any unfilled remainder depends
    // on tif: GoodTillCancel (default) rests it, FillAndKill drops it, and
    // FillOrKill either fills the whole thing right now or touches the book
    // not at all (checked up front, before any matching happens).
    //
    // Errors, checked in this order; each leaves the book untouched and
    // consumes no sequence number:
    //   std::out_of_range       price outside [kMinValidPrice, kMaxValidPrice]
    //   std::invalid_argument   quantity is 0, or an order with this id is
    //                           currently resting (an id may be reused once
    //                           its previous order has filled or been canceled)
    //   std::overflow_error     tif is GoodTillCancel or GoodForDay and the
    //                           SAME-side orders already resting at this price
    //                           plus quantity would exceed 2^64-1, so the
    //                           level's total could not be represented. Only
    //                           the own side counts (matching consumes the
    //                           opposite side); FillAndKill, FillOrKill and
    //                           market orders never rest and are never
    //                           rejected by this rule.
    std::vector<Trade> addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                      TimeInForce tif = TimeInForce::GoodTillCancel);

    // Adds a market order. It matches immediately at whatever prices are
    // available; any unfilled remainder is discarded rather than resting.
    // Same id/quantity validation (std::invalid_argument) as addLimitOrder.
    std::vector<Trade> addMarketOrder(OrderId id, Side side, Quantity quantity);

    // Cancels a resting order. Returns false if the id is unknown.
    bool cancelOrder(OrderId id) noexcept;

    // Shrinks a resting order's quantity in place, preserving its time
    // priority. Returns false if the id is unknown or newQuantity doesn't
    // strictly decrease it (newQuantity == 0 also returns false: use
    // cancelOrder to remove an order entirely).
    bool reduceOrder(OrderId id, Quantity newQuantity) noexcept;

    // Cancels every still-resting GoodForDay order and advances the day
    // counter. Call this whenever the owning thread decides "today" has
    // ended -- there's no clock in here, so nothing happens unless this is
    // called. Returns how many orders were pruned.
    size_t advanceToNextDay() noexcept;
    size_t currentDay() const { return currentDay_; }

    std::optional<Price> bestBid() const;
    std::optional<Price> bestAsk() const;
    // ask - bid. Cannot overflow: both prices lie in the shared price domain.
    std::optional<Price> spread() const;

    // Aggregated depth, best price first, at most `depth` levels per side.
    // O(levels returned): each level caches its total quantity.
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
            for (const auto& level : bids_) for (const Order& o : level.second.orders) f(o);
        } else {
            for (const auto& level : asks_) for (const Order& o : level.second.orders) f(o);
        }
    }

    // Convenience wrapper over the same traversal: copies at most maxOrders
    // orders of one side, in forEachOrder's order.
    std::vector<Order> orders(Side side, size_t maxOrders = std::numeric_limits<size_t>::max()) const;

    // Verifies every internal invariant of the book and throws
    // std::logic_error naming the first violated one ("R1".."R8") and where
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

    // One price level: the FIFO queue plus the exact total of its orders'
    // remaining quantities. The total never wraps: addLimitOrder rejects an
    // order that would push it past 2^64-1 (std::overflow_error), so depth
    // queries and canFullyFill can read it in O(1) per level.
    struct Level {
        std::list<Order> orders;
        Quantity total = 0;
    };

    // Bids sorted highest price first; asks sorted lowest price first.
    // Within a level, std::list preserves FIFO arrival order.
    std::map<Price, Level, std::greater<Price>> bids_;
    std::map<Price, Level, std::less<Price>>    asks_;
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

    // Total of the SAME-side orders already resting at price (0 if none).
    Quantity ownSideLevelTotal(Side side, Price price) const;

    // Puts the unfilled remainder of an incoming order into the book. Ordered
    // so that a std::bad_alloc never leaves an empty level in a map or an
    // orderLocations_ entry without its order.
    void restOrder(const Order& order);

    std::vector<Trade> match(Order& incoming);

    // Sums crossable resting liquidity on the opposite side, in price order,
    // stopping the instant it's proven enough exists (or proven it doesn't
    // once price no longer qualifies) -- never scans past what's needed.
    bool canFullyFill(Side side, Price price, Quantity quantity) const;
};

} // namespace orderbook
