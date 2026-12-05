#include "orderbook/order_book.h"

#include <algorithm>   // std::min, std::max, std::sort, std::binary_search
#include <new>         // std::bad_alloc
#include <stdexcept>   // std::invalid_argument, std::out_of_range, std::overflow_error, std::logic_error
#include <string>      // std::to_string
#include <utility>     // std::move, std::pair

// With ORDERBOOK_CHECK_INVARIANTS defined, every mutating public method
// re-verifies the whole book before it returns (debug/fuzz builds only). A
// std::bad_alloc inside the check itself only means the check could not run,
// so it is swallowed rather than changing the operation's outcome; a
// violation (std::logic_error) propagates -- and terminates the program when
// it happens inside one of the noexcept methods.
#ifdef ORDERBOOK_CHECK_INVARIANTS
#define ORDERBOOK_VERIFY_INVARIANTS()                    \
    do {                                                 \
        try {                                            \
            checkInvariants(false);                      \
        } catch (const std::bad_alloc&) {                \
        }                                                \
    } while (0)
#else
#define ORDERBOOK_VERIFY_INVARIANTS() ((void)0)
#endif

namespace orderbook {

OrderBook::OrderBook(std::string symbol) : symbol_(std::move(symbol)) {}

std::vector<Trade> OrderBook::match(Order& incoming) {
    std::vector<Trade> trades;

    if (incoming.side == Side::Buy) {
        while (incoming.quantity > 0 && !asks_.empty()) {
            auto levelIt = asks_.begin();
            const Price levelPrice = levelIt->first;
            if (incoming.type == OrderType::Limit && levelPrice > incoming.price) {
                break; // best ask is above what the buyer will pay
            }

            auto& queue = levelIt->second.orders;
            while (incoming.quantity > 0 && !queue.empty()) {
                Order& resting = queue.front();
                const Quantity tradedQty = std::min(incoming.quantity, resting.quantity);

                // push_back first: if it throws, nothing below has happened yet.
                trades.push_back(Trade{resting.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

                incoming.quantity -= tradedQty;
                resting.quantity  -= tradedQty;
                levelIt->second.total -= tradedQty;

                if (resting.quantity == 0) {
                    orderLocations_.erase(resting.id);
                    queue.pop_front();
                }
            }

            if (queue.empty()) {
                asks_.erase(levelIt);
            }
        }
    } else {
        while (incoming.quantity > 0 && !bids_.empty()) {
            auto levelIt = bids_.begin();
            const Price levelPrice = levelIt->first;
            if (incoming.type == OrderType::Limit && levelPrice < incoming.price) {
                break; // best bid is below what the seller will accept
            }

            auto& queue = levelIt->second.orders;
            while (incoming.quantity > 0 && !queue.empty()) {
                Order& resting = queue.front();
                const Quantity tradedQty = std::min(incoming.quantity, resting.quantity);

                // push_back first: if it throws, nothing below has happened yet.
                trades.push_back(Trade{resting.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

                incoming.quantity -= tradedQty;
                resting.quantity  -= tradedQty;
                levelIt->second.total -= tradedQty;

                if (resting.quantity == 0) {
                    orderLocations_.erase(resting.id);
                    queue.pop_front();
                }
            }

            if (queue.empty()) {
                bids_.erase(levelIt);
            }
        }
    }

    return trades;
}

void OrderBook::validateNewOrder(OrderId id, Quantity quantity) const {
    if (quantity == 0) {
        throw std::invalid_argument("OrderBook: order quantity must be greater than zero");
    }
    if (orderLocations_.count(id) != 0) {
        // Accepting it would overwrite the id -> location entry and leave the
        // original order stranded in the book: still matchable, never cancelable.
        throw std::invalid_argument("OrderBook: order id already resting");
    }
}

Quantity OrderBook::ownSideLevelTotal(Side side, Price price) const {
    if (side == Side::Buy) {
        auto it = bids_.find(price);
        return it == bids_.end() ? 0 : it->second.total;
    }
    auto it = asks_.find(price);
    return it == asks_.end() ? 0 : it->second.total;
}

void OrderBook::restOrder(const Order& order) {
    // (a) The only allocation of the new order's node happens here, before
    //     anything in the book changes.
    std::list<Order> node;
    node.push_back(order);
    const auto it = node.begin(); // stays valid (and points into the level) after the splice below

    // (b) The id entry. If this throws, nothing has changed.
    auto [locIt, inserted] = orderLocations_.try_emplace(order.id, OrderLocation{order.side, order.price, it});
    (void)inserted; // validateNewOrder guaranteed the id was not resting

    // (c) The level. If creating it throws, undo (b) so no entry points at an
    //     order that is not in the book.
    Level* level = nullptr;
    try {
        level = order.side == Side::Buy ? &bids_.try_emplace(order.price).first->second
                                        : &asks_.try_emplace(order.price).first->second;
    } catch (...) {
        orderLocations_.erase(locIt);
        throw;
    }

    // (d) splice never throws or allocates.
    level->orders.splice(level->orders.end(), node);
    level->total += order.quantity;
}

std::vector<Trade> OrderBook::addLimitOrder(OrderId id, Side side, Price price, Quantity quantity, TimeInForce tif) {
    if (price < kMinValidPrice || price > kMaxValidPrice) {
        throw std::out_of_range("OrderBook::addLimitOrder: price outside supported domain");
    }
    validateNewOrder(id, quantity);

    const bool mayRest = tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay;
    // Matching only ever consumes the opposite side, so the own-side total at
    // this price is the same before and after matching: checking up front,
    // with the full quantity, is exact for the level the remainder would join.
    if (mayRest && ownSideLevelTotal(side, price) > std::numeric_limits<Quantity>::max() - quantity) {
        throw std::overflow_error("OrderBook::addLimitOrder: resting quantity at this price would overflow");
    }

    if (tif == TimeInForce::FillOrKill && !canFullyFill(side, price, quantity)) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return {}; // rejected outright -- book is untouched, no partial fill
    }

    // Grow the GoodForDay registry geometrically before anything changes, so
    // registering the order after it rests cannot throw and leave a GFD order
    // in the book that advanceToNextDay() would never prune.
    if (tif == TimeInForce::GoodForDay && goodForDayOrders_.size() == goodForDayOrders_.capacity()) {
        goodForDayOrders_.reserve(std::max<size_t>(16, 2 * goodForDayOrders_.capacity()));
    }

    Order order{id, side, OrderType::Limit, tif, price, quantity, ++nextSequence_};
    auto trades = match(order);

    if (mayRest && order.quantity > 0) {
        restOrder(order);
        if (tif == TimeInForce::GoodForDay) {
            goodForDayOrders_.push_back(GoodForDayEntry{id, order.sequence}); // capacity reserved above
        }
    }

    ORDERBOOK_VERIFY_INVARIANTS();
    return trades;
}

std::vector<Trade> OrderBook::addMarketOrder(OrderId id, Side side, Quantity quantity) {
    validateNewOrder(id, quantity);
    Order order{id, side, OrderType::Market, TimeInForce::FillAndKill, 0, quantity, ++nextSequence_};
    auto trades = match(order); // unmatched remainder is dropped, never rests
    ORDERBOOK_VERIFY_INVARIANTS();
    return trades;
}

bool OrderBook::cancelOrder(OrderId id) noexcept {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    const OrderLocation loc = locIt->second;
    if (loc.side == Side::Buy) {
        auto levelIt = bids_.find(loc.price);
        levelIt->second.total -= loc.it->quantity;
        levelIt->second.orders.erase(loc.it);
        if (levelIt->second.orders.empty()) {
            bids_.erase(levelIt);
        }
    } else {
        auto levelIt = asks_.find(loc.price);
        levelIt->second.total -= loc.it->quantity;
        levelIt->second.orders.erase(loc.it);
        if (levelIt->second.orders.empty()) {
            asks_.erase(levelIt);
        }
    }

    orderLocations_.erase(locIt);
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

bool OrderBook::reduceOrder(OrderId id, Quantity newQuantity) noexcept {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    const OrderLocation& loc = locIt->second;
    Order& order = *loc.it;
    if (newQuantity == 0 || newQuantity >= order.quantity) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    const Quantity delta = order.quantity - newQuantity;
    if (loc.side == Side::Buy) bids_.find(loc.price)->second.total -= delta;
    else asks_.find(loc.price)->second.total -= delta;
    order.quantity = newQuantity;
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

size_t OrderBook::advanceToNextDay() noexcept {
    size_t pruned = 0;
    for (const GoodForDayEntry& entry : goodForDayOrders_) {
        // Skip entries whose order already filled/canceled, including the
        // case where the id has since been reused by a newer order.
        auto locIt = orderLocations_.find(entry.id);
        if (locIt == orderLocations_.end() || locIt->second.it->sequence != entry.sequence) {
            continue;
        }
        cancelOrder(entry.id);
        ++pruned;
    }
    goodForDayOrders_.clear();
    ++currentDay_;
    ORDERBOOK_VERIFY_INVARIANTS();
    return pruned;
}

std::optional<Price> OrderBook::bestBid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<Price> OrderBook::bestAsk() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

std::optional<Price> OrderBook::spread() const {
    auto bid = bestBid();
    auto ask = bestAsk();
    if (!bid || !ask) return std::nullopt;
    // Both prices lie in [kMinValidPrice, kMaxValidPrice] = +/-(2^62-1), so the
    // difference is at most 2^63 - 2 and cannot overflow.
    return *ask - *bid;
}

std::vector<BookLevel> OrderBook::bidLevels(size_t depth) const {
    std::vector<BookLevel> levels;
    for (const auto& [price, level] : bids_) {
        if (levels.size() >= depth) break;
        levels.push_back(BookLevel{price, level.total, level.orders.size()});
    }
    return levels;
}

std::vector<BookLevel> OrderBook::askLevels(size_t depth) const {
    std::vector<BookLevel> levels;
    for (const auto& [price, level] : asks_) {
        if (levels.size() >= depth) break;
        levels.push_back(BookLevel{price, level.total, level.orders.size()});
    }
    return levels;
}

bool OrderBook::canFullyFill(Side side, Price price, Quantity quantity) const {
    // asks_/bids_ are already sorted best-first, so this can break the
    // instant price no longer qualifies -- no need to scan every level and
    // filter, the way an unordered container would force.
    if (side == Side::Buy) {
        for (const auto& [levelPrice, level] : asks_) {
            if (levelPrice > price) break;
            const Quantity levelQty = level.total; // exact: level totals never wrap
            if (levelQty >= quantity) return true;
            quantity -= levelQty;
        }
    } else {
        for (const auto& [levelPrice, level] : bids_) {
            if (levelPrice < price) break;
            const Quantity levelQty = level.total; // exact: level totals never wrap
            if (levelQty >= quantity) return true;
            quantity -= levelQty;
        }
    }
    return false;
}

// ---- read-only per-order (L3) view -----------------------------------------

std::optional<Order> OrderBook::findOrder(OrderId id) const noexcept {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) return std::nullopt;
    return *locIt->second.it;
}

std::vector<Order> OrderBook::orders(Side side, size_t maxOrders) const {
    std::vector<Order> result;
    auto collect = [&](const auto& sideMap) {
        for (const auto& level : sideMap) {
            for (const Order& o : level.second.orders) {
                if (result.size() >= maxOrders) return;
                result.push_back(o);
            }
        }
    };
    if (side == Side::Buy) collect(bids_); else collect(asks_);
    return result;
}

// ---- invariant checker ------------------------------------------------------

namespace {

[[noreturn]] void invariantFailure(const std::string& what) {
    throw std::logic_error("OrderBook::checkInvariants: " + what);
}

const char* sideName(Side s) { return s == Side::Buy ? "bid" : "ask"; }

} // namespace

void OrderBook::checkInvariants(bool /*fullLevelScan*/) const {
    size_t ordersInLevels = 0;

    auto checkSide = [&](const auto& sideMap, Side side) {
        for (const auto& [price, level] : sideMap) {
            const auto& queue = level.orders;
            auto where = [&] { return std::string(sideName(side)) + " level " + std::to_string(price); };
            if (queue.empty()) invariantFailure("R1: empty " + where() + " left in the map");
            if (price < kMinValidPrice || price > kMaxValidPrice) {
                invariantFailure("R2: " + where() + " is outside the supported price domain");
            }

            bool first = true;
            Sequence lastSequence = 0;
            Quantity sum = 0;
            bool sumOverflowed = false;
            for (auto it = queue.begin(); it != queue.end(); ++it) {
                const Order& o = *it;
                auto at = [&] { return " (order " + std::to_string(o.id) + " at " + where() + ")"; };
                if (o.side != side) invariantFailure("R2: order side does not match its map" + at());
                if (o.price != price) invariantFailure("R2: order price " + std::to_string(o.price) + " != level key" + at());
                if (o.quantity == 0) invariantFailure("R2: resting order with zero quantity" + at());
                if (o.type != OrderType::Limit) invariantFailure("R2: resting order is not a limit order" + at());
                if (!first && o.sequence <= lastSequence) {
                    invariantFailure("R3: sequence " + std::to_string(o.sequence) + " not above previous "
                                     + std::to_string(lastSequence) + at());
                }
                first = false;
                lastSequence = o.sequence;

                auto locIt = orderLocations_.find(o.id);
                if (locIt == orderLocations_.end()) invariantFailure("R4: order missing from orderLocations_" + at());
                const OrderLocation& loc = locIt->second;
                if (loc.side != side || loc.price != price || loc.it != it) {
                    invariantFailure("R4: orderLocations_ entry does not point at the order" + at());
                }
                if (sum > std::numeric_limits<Quantity>::max() - o.quantity) sumOverflowed = true;
                sum += o.quantity;
                ++ordersInLevels;
            }
            if (sumOverflowed || level.total != sum) {
                invariantFailure("R8: cached total " + std::to_string(level.total) + " != exact sum of order quantities"
                                 + (sumOverflowed ? std::string(" (sum exceeds 2^64-1)") : " " + std::to_string(sum))
                                 + " at " + where());
            }
        }
    };
    checkSide(bids_, Side::Buy);
    checkSide(asks_, Side::Sell);

    if (ordersInLevels != orderLocations_.size()) {
        invariantFailure("R5: " + std::to_string(ordersInLevels) + " orders in levels but orderLocations_ has "
                         + std::to_string(orderLocations_.size()) + " entries");
    }

    if (!bids_.empty() && !asks_.empty() && bids_.begin()->first >= asks_.begin()->first) {
        invariantFailure("R6: crossed book, best bid " + std::to_string(bids_.begin()->first) + " >= best ask "
                         + std::to_string(asks_.begin()->first));
    }

    // R7: every resting GoodForDay order must be registered for pruning with
    // its own sequence (a stale entry for a reused id does not count).
    std::vector<std::pair<OrderId, Sequence>> registered;
    registered.reserve(goodForDayOrders_.size());
    for (const GoodForDayEntry& e : goodForDayOrders_) registered.emplace_back(e.id, e.sequence);
    std::sort(registered.begin(), registered.end());
    for (const auto& [id, loc] : orderLocations_) {
        const Order& o = *loc.it;
        if (o.tif == TimeInForce::GoodForDay
            && !std::binary_search(registered.begin(), registered.end(), std::make_pair(id, o.sequence))) {
            invariantFailure("R7: resting GoodForDay order " + std::to_string(id) + " (sequence "
                             + std::to_string(o.sequence) + ") is not registered for advanceToNextDay");
        }
    }
}

} // namespace orderbook
