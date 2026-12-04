#include "orderbook/fast_order_book.h"

#include <algorithm>
#include <bit>       // std::countr_zero, std::countl_zero
#include <stdexcept>
#include <string>
#include <utility>   // std::move

namespace orderbook {

static_assert(std::atomic<Price>::is_always_lock_free,
              "FastOrderBook's published touch price assumes lock-free 64-bit atomics");

FastOrderBook::FastOrderBook(std::string symbol, Price minPrice, Price maxPrice,
                              size_t expectedOrders, size_t maxOrderId)
    : minPrice_(minPrice)
    , maxPrice_(maxPrice)
    , numLevels_(maxPrice > minPrice ? static_cast<size_t>(maxPrice - minPrice) : 0)
    , symbol_(std::move(symbol))
{
    if (maxPrice <= minPrice) {
        throw std::invalid_argument("FastOrderBook: maxPrice must exceed minPrice");
    }

    levels_.resize(numLevels_);
    bidOccupied_.assign((numLevels_ + 63) / 64, 0);
    askOccupied_.assign((numLevels_ + 63) / 64, 0);

    pool_.reserve(expectedOrders);
    freeList_.reserve(expectedOrders / 4);
    idToSlot_.assign(maxOrderId, -1);

    tradeScratch_.reserve(16);
}

// ---- bit helpers -----------------------------------------------------

void FastOrderBook::setBit(std::vector<uint64_t>& bits, size_t idx) {
    bits[idx / 64] |= (uint64_t{1} << (idx % 64));
}

void FastOrderBook::clearBit(std::vector<uint64_t>& bits, size_t idx) {
    bits[idx / 64] &= ~(uint64_t{1} << (idx % 64));
}

bool FastOrderBook::testBit(const std::vector<uint64_t>& bits, size_t idx) {
    return ((bits[idx / 64] >> (idx % 64)) & 1ULL) != 0;
}

// Lowest set bit at index >= startIdx. Masks off the low bits of the first
// word so a single std::countr_zero finds it if it's in that word; otherwise
// walks whole 64-bit words (not individual levels) until a non-zero one turns
// up. Used for "best ask" (best ask = lowest occupied price).
std::optional<size_t> FastOrderBook::lowestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const {
    if (startIdx >= numLevels_) return std::nullopt;
    size_t word = startIdx / 64;
    size_t bit  = startIdx % 64;

    uint64_t w = bits[word] & (~uint64_t{0} << bit);
    if (w != 0) {
        size_t found = word * 64 + static_cast<size_t>(std::countr_zero(w));
        return found < numLevels_ ? std::optional<size_t>(found) : std::nullopt;
    }
    for (size_t i = word + 1; i < bits.size(); ++i) {
        if (bits[i] != 0) {
            size_t found = i * 64 + static_cast<size_t>(std::countr_zero(bits[i]));
            return found < numLevels_ ? std::optional<size_t>(found) : std::nullopt;
        }
    }
    return std::nullopt;
}

// Highest set bit at index <= startIdx. Symmetric to the above but scans
// downward using std::countl_zero. Used for "best bid" (best bid = highest
// occupied price).
std::optional<size_t> FastOrderBook::highestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const {
    if (startIdx >= numLevels_ || bits.empty()) return std::nullopt;
    size_t word = startIdx / 64;
    size_t bit  = startIdx % 64;

    uint64_t mask = (bit == 63) ? ~uint64_t{0} : ((uint64_t{1} << (bit + 1)) - 1);
    uint64_t w = bits[word] & mask;
    if (w != 0) {
        int highBit = 63 - std::countl_zero(w);
        return word * 64 + static_cast<size_t>(highBit);
    }
    for (size_t i = word; i-- > 0;) {
        if (bits[i] != 0) {
            int highBit = 63 - std::countl_zero(bits[i]);
            return i * 64 + static_cast<size_t>(highBit);
        }
    }
    return std::nullopt;
}

std::optional<size_t> FastOrderBook::bestBidIndex() const {
    if (!bidHint_) {
        bidHint_ = highestSetBitFrom(bidOccupied_, numLevels_ - 1);
        return bidHint_;
    }
    if (testBit(bidOccupied_, *bidHint_)) return bidHint_;

    // Stale hint: that level just emptied. Nothing can appear ABOVE a valid
    // hint without eagerly updating it first (see pushBack), so the new
    // best -- if any -- is strictly below the old one, and in practice
    // almost always the very next occupied level. Scan from there, not
    // from the far edge of the whole configured range.
    bidHint_ = (*bidHint_ == 0) ? std::nullopt : highestSetBitFrom(bidOccupied_, *bidHint_ - 1);
    return bidHint_;
}

std::optional<size_t> FastOrderBook::bestAskIndex() const {
    if (!askHint_) {
        askHint_ = lowestSetBitFrom(askOccupied_, 0);
        return askHint_;
    }
    if (testBit(askOccupied_, *askHint_)) return askHint_;

    // Symmetric to bestBidIndex: scan upward from just past the stale hint.
    askHint_ = (*askHint_ + 1 >= numLevels_) ? std::nullopt : lowestSetBitFrom(askOccupied_, *askHint_ + 1);
    return askHint_;
}

// ---- pool / intrusive list --------------------------------------------

int32_t FastOrderBook::allocNode(const Order& o) {
    int32_t slot;
    if (!freeList_.empty()) {
        slot = freeList_.back();
        freeList_.pop_back();
    } else {
        slot = static_cast<int32_t>(pool_.size());
        pool_.push_back(Node{});
    }
    pool_[static_cast<size_t>(slot)].order = o;
    pool_[static_cast<size_t>(slot)].prev = -1;
    pool_[static_cast<size_t>(slot)].next = -1;
    pool_[static_cast<size_t>(slot)].levelIndex = -1;
    return slot;
}

void FastOrderBook::freeNode(int32_t slot) {
    freeList_.push_back(slot);
}

void FastOrderBook::pushBack(size_t levelIdx, int32_t slot, std::vector<uint64_t>& occupied, bool isBid) {
    PriceLevel& lvl = levels_[levelIdx];
    Node& node = pool_[static_cast<size_t>(slot)];

    node.levelIndex = static_cast<int32_t>(levelIdx);
    node.prev = lvl.tail;
    node.next = -1;

    if (lvl.tail == -1) {
        lvl.head = slot;
        setBit(occupied, levelIdx);
    } else {
        pool_[static_cast<size_t>(lvl.tail)].next = slot;
    }
    lvl.tail = slot;
    lvl.orderCount += 1;
    lvl.totalQty += node.order.quantity;

    if (isBid) {
        if (!bidHint_ || levelIdx > *bidHint_) bidHint_ = levelIdx;
    } else {
        if (!askHint_ || levelIdx < *askHint_) askHint_ = levelIdx;
    }
}

// Pure pointer surgery + orderCount bookkeeping + bit-clear-when-empty.
// Deliberately does NOT touch totalQty: the matching loop and cancelOrder
// need that adjusted at different times relative to this call (mid-fill vs.
// all-at-once), so each caller adjusts it explicitly instead of this
// function guessing which context it's in.
void FastOrderBook::unlinkNode(int32_t slot, std::vector<uint64_t>& occupied) {
    Node& node = pool_[static_cast<size_t>(slot)];
    size_t levelIdx = static_cast<size_t>(node.levelIndex);
    PriceLevel& lvl = levels_[levelIdx];

    if (node.prev != -1) pool_[static_cast<size_t>(node.prev)].next = node.next;
    else lvl.head = node.next;

    if (node.next != -1) pool_[static_cast<size_t>(node.next)].prev = node.prev;
    else lvl.tail = node.prev;

    lvl.orderCount -= 1;
    if (lvl.orderCount == 0) {
        clearBit(occupied, levelIdx);
        lvl.head = lvl.tail = -1;
    }
}

// ---- matching -----------------------------------------------------------

void FastOrderBook::matchBuy(Order& incoming) {
    while (incoming.quantity > 0) {
        auto idx = bestAskIndex();
        if (!idx) break;

        Price levelPrice = minPrice_ + static_cast<Price>(*idx);
        if (incoming.type == OrderType::Limit && levelPrice > incoming.price) break;

        PriceLevel& lvl = levels_[*idx];
        while (incoming.quantity > 0 && lvl.head != -1) {
            int32_t frontSlot = lvl.head;
            Node& resting = pool_[static_cast<size_t>(frontSlot)];
            Quantity tradedQty = std::min(incoming.quantity, resting.order.quantity);

            tradeScratch_.push_back(Trade{resting.order.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

            incoming.quantity -= tradedQty;
            resting.order.quantity -= tradedQty;
            lvl.totalQty -= tradedQty;

            if (resting.order.quantity == 0) {
                idToSlot_[resting.order.id] = -1;
                unlinkNode(frontSlot, askOccupied_);
                freeNode(frontSlot);
                activeOrders_ -= 1;
            }
        }
    }
}

void FastOrderBook::matchSell(Order& incoming) {
    while (incoming.quantity > 0) {
        auto idx = bestBidIndex();
        if (!idx) break;

        Price levelPrice = minPrice_ + static_cast<Price>(*idx);
        if (incoming.type == OrderType::Limit && levelPrice < incoming.price) break;

        PriceLevel& lvl = levels_[*idx];
        while (incoming.quantity > 0 && lvl.head != -1) {
            int32_t frontSlot = lvl.head;
            Node& resting = pool_[static_cast<size_t>(frontSlot)];
            Quantity tradedQty = std::min(incoming.quantity, resting.order.quantity);

            tradeScratch_.push_back(Trade{resting.order.id, incoming.id, levelPrice, tradedQty, ++nextSequence_});

            incoming.quantity -= tradedQty;
            resting.order.quantity -= tradedQty;
            lvl.totalQty -= tradedQty;

            if (resting.order.quantity == 0) {
                idToSlot_[resting.order.id] = -1;
                unlinkNode(frontSlot, bidOccupied_);
                freeNode(frontSlot);
                activeOrders_ -= 1;
            }
        }
    }
}

void FastOrderBook::publishTouch() {
    auto bidIdx = bestBidIndex();
    auto askIdx = bestAskIndex();
    Price bid = bidIdx ? minPrice_ + static_cast<Price>(*bidIdx) : kNoPrice;
    Price ask = askIdx ? minPrice_ + static_cast<Price>(*askIdx) : kNoPrice;
    published_.bid.store(bid, std::memory_order_release);
    published_.ask.store(ask, std::memory_order_release);
}

// Same idea as OrderBook::canFullyFill, but reads lvl.totalQty directly --
// already maintained incrementally on every insert/match/cancel -- instead
// of summing a list, so this is O(1) per level rather than O(orders at that
// level).
bool FastOrderBook::canFullyFill(Side side, Price price, Quantity quantity) const {
    if (side == Side::Buy) {
        auto idx = bestAskIndex();
        while (idx) {
            Price levelPrice = minPrice_ + static_cast<Price>(*idx);
            if (levelPrice > price) break;
            Quantity levelQty = levels_[*idx].totalQty;
            if (levelQty >= quantity) return true;
            quantity -= levelQty;
            idx = lowestSetBitFrom(askOccupied_, *idx + 1);
        }
    } else {
        auto idx = bestBidIndex();
        while (idx) {
            Price levelPrice = minPrice_ + static_cast<Price>(*idx);
            if (levelPrice < price) break;
            Quantity levelQty = levels_[*idx].totalQty;
            if (levelQty >= quantity) return true;
            quantity -= levelQty;
            idx = (*idx == 0) ? std::nullopt : highestSetBitFrom(bidOccupied_, *idx - 1);
        }
    }
    return false;
}

// ---- public API -----------------------------------------------------------

void FastOrderBook::validateNewOrder(OrderId id, Quantity quantity, const char* where) const {
    if (id >= idToSlot_.size()) {
        throw std::out_of_range(std::string(where) + ": order id exceeds configured maxOrderId");
    }
    if (quantity == 0) {
        throw std::invalid_argument(std::string(where) + ": order quantity must be greater than zero");
    }
    if (idToSlot_[id] != -1) {
        throw std::invalid_argument(std::string(where) + ": order id already resting");
    }
}

std::span<const Trade> FastOrderBook::addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                                      TimeInForce tif) {
    if (price < minPrice_ || price >= maxPrice_) {
        throw std::out_of_range("FastOrderBook::addLimitOrder: price outside configured ladder range");
    }
    validateNewOrder(id, quantity, "FastOrderBook::addLimitOrder");

    tradeScratch_.clear();

    if (tif == TimeInForce::FillOrKill && !canFullyFill(side, price, quantity)) {
        return tradeScratch_; // rejected outright -- book untouched, no partial fill
    }

    Order order{id, side, OrderType::Limit, tif, price, quantity, ++nextSequence_};
    if (side == Side::Buy) matchBuy(order); else matchSell(order);

    const bool shouldRest = (tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay)
                             && (order.quantity > 0);
    if (shouldRest) {
        int32_t slot = allocNode(order);
        size_t levelIdx = index(price);
        if (side == Side::Buy) pushBack(levelIdx, slot, bidOccupied_, true);
        else pushBack(levelIdx, slot, askOccupied_, false);
        idToSlot_[id] = slot;
        activeOrders_ += 1;
        if (tif == TimeInForce::GoodForDay) {
            goodForDayOrders_.push_back(GoodForDayEntry{id, order.sequence});
        }
    }

    publishTouch();
    return tradeScratch_;
}

std::span<const Trade> FastOrderBook::addMarketOrder(OrderId id, Side side, Quantity quantity) {
    validateNewOrder(id, quantity, "FastOrderBook::addMarketOrder");

    tradeScratch_.clear();

    Order order{id, side, OrderType::Market, TimeInForce::FillAndKill, 0, quantity, ++nextSequence_};
    if (side == Side::Buy) matchBuy(order); else matchSell(order);
    // unfilled remainder is simply dropped -- market orders never rest

    publishTouch();
    return tradeScratch_;
}

bool FastOrderBook::cancelOrder(OrderId id) {
    if (id >= idToSlot_.size()) return false;

    int32_t slot = idToSlot_[id];
    if (slot < 0) [[unlikely]] {
        return false; // most cancels target a real, still-resting order
    }

    Node& node = pool_[static_cast<size_t>(slot)];
    Side side = node.order.side;
    size_t levelIdx = static_cast<size_t>(node.levelIndex);

    levels_[levelIdx].totalQty -= node.order.quantity; // unlinkNode intentionally doesn't do this

    if (side == Side::Buy) unlinkNode(slot, bidOccupied_);
    else unlinkNode(slot, askOccupied_);

    idToSlot_[id] = -1;
    freeNode(slot);
    activeOrders_ -= 1;

    publishTouch();
    return true;
}

bool FastOrderBook::reduceOrder(OrderId id, Quantity newQuantity) {
    if (id >= idToSlot_.size()) return false;
    int32_t slot = idToSlot_[id];
    if (slot < 0) return false;

    Node& node = pool_[static_cast<size_t>(slot)];
    if (newQuantity == 0 || newQuantity >= node.order.quantity) return false;

    Quantity delta = node.order.quantity - newQuantity;
    node.order.quantity = newQuantity;
    levels_[static_cast<size_t>(node.levelIndex)].totalQty -= delta;
    return true;
}

size_t FastOrderBook::advanceToNextDay() {
    size_t pruned = 0;
    for (const GoodForDayEntry& entry : goodForDayOrders_) {
        // Skip entries whose order already filled/canceled, including the
        // case where the id has since been reused by a newer order.
        int32_t slot = idToSlot_[entry.id];
        if (slot < 0 || pool_[static_cast<size_t>(slot)].order.sequence != entry.sequence) {
            continue;
        }
        (void)cancelOrder(entry.id);
        ++pruned;
    }
    goodForDayOrders_.clear();
    ++currentDay_;
    return pruned; // cancelOrder already called publishTouch() for each successful prune
}

std::optional<Price> FastOrderBook::bestBid() const {
    auto idx = bestBidIndex();
    if (!idx) return std::nullopt;
    return minPrice_ + static_cast<Price>(*idx);
}

std::optional<Price> FastOrderBook::bestAsk() const {
    auto idx = bestAskIndex();
    if (!idx) return std::nullopt;
    return minPrice_ + static_cast<Price>(*idx);
}

std::optional<Price> FastOrderBook::spread() const {
    auto b = bestBid();
    auto a = bestAsk();
    if (!b || !a) return std::nullopt;
    return *a - *b;
}

std::vector<BookLevel> FastOrderBook::bidLevels(size_t depth) const {
    std::vector<BookLevel> result;
    result.reserve(std::min(depth, numLevels_)); // depth is caller-supplied; never trust it as an allocation size
    auto idx = bestBidIndex();
    while (idx && result.size() < depth) {
        const PriceLevel& lvl = levels_[*idx];
        result.push_back(BookLevel{minPrice_ + static_cast<Price>(*idx), lvl.totalQty, lvl.orderCount});
        if (*idx == 0) break;
        idx = highestSetBitFrom(bidOccupied_, *idx - 1);
    }
    return result;
}

std::vector<BookLevel> FastOrderBook::askLevels(size_t depth) const {
    std::vector<BookLevel> result;
    result.reserve(std::min(depth, numLevels_)); // depth is caller-supplied; never trust it as an allocation size
    auto idx = bestAskIndex();
    while (idx && result.size() < depth) {
        const PriceLevel& lvl = levels_[*idx];
        result.push_back(BookLevel{minPrice_ + static_cast<Price>(*idx), lvl.totalQty, lvl.orderCount});
        idx = lowestSetBitFrom(askOccupied_, *idx + 1);
    }
    return result;
}

} // namespace orderbook
