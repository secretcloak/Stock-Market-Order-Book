#include "orderbook/order_book.h"

#include <algorithm>   // std::min, std::sort, std::binary_search
#include <iterator>    // std::prev
#include <stdexcept>   // std::invalid_argument, std::logic_error
#include <string>      // std::to_string
#include <utility>     // std::move, std::pair

// With ORDERBOOK_CHECK_INVARIANTS defined, every mutating public method
// re-verifies the whole book before it returns (debug/fuzz builds only).
#ifdef ORDERBOOK_CHECK_INVARIANTS
#define ORDERBOOK_VERIFY_INVARIANTS() checkInvariants(false)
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

            auto& queue = levelIt->second;
            while (incoming.quantity > 0 && !queue.empty()) {
                Order& resting = queue.front();
                const Quantity tradedQty = std::min(incoming.quantity, resting.quantity);

                trades.push_back(Trade{resting.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

                incoming.quantity -= tradedQty;
                resting.quantity  -= tradedQty;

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

            auto& queue = levelIt->second;
            while (incoming.quantity > 0 && !queue.empty()) {
                Order& resting = queue.front();
                const Quantity tradedQty = std::min(incoming.quantity, resting.quantity);

                trades.push_back(Trade{resting.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

                incoming.quantity -= tradedQty;
                resting.quantity  -= tradedQty;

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

std::vector<Trade> OrderBook::addLimitOrder(OrderId id, Side side, Price price, Quantity quantity, TimeInForce tif) {
    validateNewOrder(id, quantity);

    if (tif == TimeInForce::FillOrKill && !canFullyFill(side, price, quantity)) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return {}; // rejected outright -- book is untouched, no partial fill
    }

    Order order{id, side, OrderType::Limit, tif, price, quantity, ++nextSequence_};
    auto trades = match(order);

    const bool shouldRest = (tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay)
                             && (order.quantity > 0);
    if (shouldRest) {
        std::list<Order>::iterator it;
        if (side == Side::Buy) {
            auto& queue = bids_[price];
            queue.push_back(order);
            it = std::prev(queue.end());
        } else {
            auto& queue = asks_[price];
            queue.push_back(order);
            it = std::prev(queue.end());
        }
        orderLocations_[id] = OrderLocation{side, price, it};
        if (tif == TimeInForce::GoodForDay) {
            goodForDayOrders_.push_back(GoodForDayEntry{id, order.sequence});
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

bool OrderBook::cancelOrder(OrderId id) {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    const OrderLocation loc = locIt->second;
    if (loc.side == Side::Buy) {
        auto levelIt = bids_.find(loc.price);
        levelIt->second.erase(loc.it);
        if (levelIt->second.empty()) {
            bids_.erase(levelIt);
        }
    } else {
        auto levelIt = asks_.find(loc.price);
        levelIt->second.erase(loc.it);
        if (levelIt->second.empty()) {
            asks_.erase(levelIt);
        }
    }

    orderLocations_.erase(locIt);
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

bool OrderBook::reduceOrder(OrderId id, Quantity newQuantity) {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    Order& order = *locIt->second.it;
    if (newQuantity == 0 || newQuantity >= order.quantity) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    order.quantity = newQuantity;
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

size_t OrderBook::advanceToNextDay() {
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
    return *ask - *bid;
}

std::vector<BookLevel> OrderBook::bidLevels(size_t depth) const {
    std::vector<BookLevel> levels;
    for (const auto& [price, queue] : bids_) {
        if (levels.size() >= depth) break;
        Quantity total = 0;
        for (const auto& o : queue) total += o.quantity;
        levels.push_back(BookLevel{price, total, queue.size()});
    }
    return levels;
}

std::vector<BookLevel> OrderBook::askLevels(size_t depth) const {
    std::vector<BookLevel> levels;
    for (const auto& [price, queue] : asks_) {
        if (levels.size() >= depth) break;
        Quantity total = 0;
        for (const auto& o : queue) total += o.quantity;
        levels.push_back(BookLevel{price, total, queue.size()});
    }
    return levels;
}

bool OrderBook::canFullyFill(Side side, Price price, Quantity quantity) const {
    // asks_/bids_ are already sorted best-first, so this can break the
    // instant price no longer qualifies -- no need to scan every level and
    // filter, the way an unordered container would force.
    if (side == Side::Buy) {
        for (const auto& [levelPrice, queue] : asks_) {
            if (levelPrice > price) break;
            Quantity levelQty = 0;
            for (const auto& o : queue) levelQty += o.quantity;
            if (levelQty >= quantity) return true;
            quantity -= levelQty;
        }
    } else {
        for (const auto& [levelPrice, queue] : bids_) {
            if (levelPrice < price) break;
            Quantity levelQty = 0;
            for (const auto& o : queue) levelQty += o.quantity;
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
            for (const Order& o : level.second) {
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
        for (const auto& [price, queue] : sideMap) {
            auto where = [&] { return std::string(sideName(side)) + " level " + std::to_string(price); };
            if (queue.empty()) invariantFailure("R1: empty " + where() + " left in the map");

            bool first = true;
            Sequence lastSequence = 0;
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
                ++ordersInLevels;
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
