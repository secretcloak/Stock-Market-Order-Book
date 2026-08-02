#include "order_book.h"

#include <algorithm>   // std::min
#include <iomanip>     // std::setw, std::setprecision, std::fixed
#include <iterator>    // std::prev
#include <ostream>     // std::ostream
#include <utility>     // std::move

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

std::vector<Trade> OrderBook::addLimitOrder(OrderId id, Side side, Price price, Quantity quantity, TimeInForce tif) {
    if (tif == TimeInForce::FillOrKill && !canFullyFill(side, price, quantity)) {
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
            goodForDayOrders_.push_back(id);
        }
    }

    return trades;
}

std::vector<Trade> OrderBook::addMarketOrder(OrderId id, Side side, Quantity quantity) {
    Order order{id, side, OrderType::Market, TimeInForce::FillAndKill, 0, quantity, ++nextSequence_};
    return match(order); // unmatched remainder is dropped, never rests
}

bool OrderBook::cancelOrder(OrderId id) {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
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
    return true;
}

bool OrderBook::reduceOrder(OrderId id, Quantity newQuantity) {
    auto locIt = orderLocations_.find(id);
    if (locIt == orderLocations_.end()) {
        return false;
    }

    Order& order = *locIt->second.it;
    if (newQuantity == 0 || newQuantity >= order.quantity) {
        return false;
    }

    order.quantity = newQuantity;
    return true;
}

size_t OrderBook::advanceToNextDay() {
    size_t pruned = 0;
    for (OrderId id : goodForDayOrders_) {
        if (cancelOrder(id)) { // no-op (returns false) if already filled/canceled earlier
            ++pruned;
        }
    }
    goodForDayOrders_.clear();
    ++currentDay_;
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

void OrderBook::print(std::ostream& os, size_t depth) const {
    auto asks = askLevels(depth);
    auto bids = bidLevels(depth);

    os << "\n===== " << symbol_ << " =====\n";
    os << std::right
       << std::setw(10) << "BID QTY"
       << std::setw(12) << "PRICE"
       << std::setw(10) << "ASK QTY" << "\n";

    for (auto it = asks.rbegin(); it != asks.rend(); ++it) {
        os << std::setw(10) << ""
           << std::setw(12) << std::fixed << std::setprecision(2) << (it->price / 100.0)
           << std::setw(10) << it->totalQuantity << "\n";
    }

    if (auto s = spread()) {
        os << "--- spread " << std::fixed << std::setprecision(2) << (*s / 100.0) << " ---\n";
    } else {
        os << "-------------------------\n";
    }

    for (const auto& lvl : bids) {
        os << std::setw(10) << lvl.totalQuantity
           << std::setw(12) << std::fixed << std::setprecision(2) << (lvl.price / 100.0)
           << std::setw(10) << "" << "\n";
    }
}

} // namespace orderbook
