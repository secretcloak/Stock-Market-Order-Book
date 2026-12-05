#include "orderbook/fast_order_book.h"

#include <algorithm>
#include <bit>       // std::countr_zero, std::countl_zero, std::popcount
#include <new>       // std::bad_alloc
#include <stdexcept>
#include <string>
#include <utility>   // std::move, std::pair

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

// Keeps rarely taken slow paths out of the matching loop, so the hot callers
// stay small enough to be inlined.
#if defined(_MSC_VER)
#define ORDERBOOK_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define ORDERBOOK_NOINLINE __attribute__((noinline))
#else
#define ORDERBOOK_NOINLINE
#endif

namespace orderbook {

static_assert(std::atomic<Price>::is_always_lock_free,
              "FastOrderBook's published touch price assumes lock-free 64-bit atomics");

FastOrderBook::FastOrderBook(std::string symbol, Price minPrice, Price maxPrice,
                              size_t expectedOrders, size_t maxOrderId)
    : minPrice_(minPrice)
    , maxPrice_(maxPrice)
    , numLevels_(0)
    , symbol_(std::move(symbol))
{
    // Every check runs before anything is allocated, and none of them can
    // overflow: the width is computed in unsigned arithmetic.
    if (maxPrice <= minPrice) {
        throw std::invalid_argument("FastOrderBook: maxPrice must exceed minPrice");
    }
    if (minPrice < kMinValidPrice || maxPrice > kMaxValidPrice + 1) {
        throw std::invalid_argument("FastOrderBook: price range outside supported domain");
    }
    const uint64_t width = static_cast<uint64_t>(maxPrice) - static_cast<uint64_t>(minPrice);
    if (width > kMaxLevels) {
        throw std::invalid_argument("FastOrderBook: price range too wide (more than INT32_MAX levels)");
    }
    if (expectedOrders > kMaxPoolSlots) {
        throw std::invalid_argument("FastOrderBook: expectedOrders exceeds the pool limit (INT32_MAX)");
    }
    numLevels_ = static_cast<size_t>(width);

    levels_.resize(numLevels_);
    bidOccupied_.assign((numLevels_ + 63) / 64, 0);
    askOccupied_.assign((numLevels_ + 63) / 64, 0);

    pool_.reserve(expectedOrders);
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

// ---- pool / intrusive list --------------------------------------------

int32_t FastOrderBook::allocNode(const Order& o) {
    int32_t slot;
    if (freeHead_ != -1) {
        slot = freeHead_;
        freeHead_ = pool_[static_cast<size_t>(slot)].next;
    } else {
        // reserveForSubmission made room, so this push_back never reallocates.
        slot = static_cast<int32_t>(pool_.size());
        pool_.push_back(Node{});
    }
    Node& node = pool_[static_cast<size_t>(slot)];
    node.order = o;
    node.prev = -1;
    node.next = -1;
    node.levelIndex = -1;
    return slot;
}

void FastOrderBook::freeNode(int32_t slot) noexcept {
    Node& node = pool_[static_cast<size_t>(slot)];
    node.next = freeHead_;
    node.levelIndex = -1;
    freeHead_ = slot;
}

void FastOrderBook::pushBack(size_t levelIdx, int32_t slot, bool isBid) noexcept {
    PriceLevel& lvl = levels_[levelIdx];
    Node& node = pool_[static_cast<size_t>(slot)];

    node.levelIndex = static_cast<int32_t>(levelIdx);
    node.prev = lvl.tail;
    node.next = -1;

    if (lvl.tail == -1) {
        lvl.head = slot;
        // The level goes from empty to occupied.
        if (isBid) {
            setBit(bidOccupied_, levelIdx);
            ++bidLevelCount_;
        } else {
            setBit(askOccupied_, levelIdx);
            ++askLevelCount_;
        }
    } else {
        pool_[static_cast<size_t>(lvl.tail)].next = slot;
    }
    lvl.tail = slot;
    lvl.orderCount += 1;
    lvl.totalQty += node.order.quantity;

    if (isBid) {
        if (bestBidIdx_ == kNoIndex || levelIdx > bestBidIdx_) bestBidIdx_ = levelIdx;
    } else {
        if (bestAskIdx_ == kNoIndex || levelIdx < bestAskIdx_) bestAskIdx_ = levelIdx;
    }
}

// Pure pointer surgery + orderCount bookkeeping + bit-clear-when-empty, which
// also keeps the exact best index and the level count of that side in step.
// Deliberately does NOT touch totalQty: the matching loop and cancelOrder
// need that adjusted at different times relative to this call (mid-fill vs.
// all-at-once), so each caller adjusts it explicitly instead of this
// function guessing which context it's in. Runs once per fill, so it is kept
// small (inlinable); the level-emptied bookkeeping lives out of line.
inline void FastOrderBook::unlinkNode(int32_t slot, bool isBid) noexcept {
    Node& node = pool_[static_cast<size_t>(slot)];
    const size_t levelIdx = static_cast<size_t>(node.levelIndex);
    PriceLevel& lvl = levels_[levelIdx];

    if (node.prev != -1) pool_[static_cast<size_t>(node.prev)].next = node.next;
    else lvl.head = node.next;

    if (node.next != -1) pool_[static_cast<size_t>(node.next)].prev = node.prev;
    else lvl.tail = node.prev;

    lvl.orderCount -= 1;
    if (lvl.orderCount == 0) {
        lvl.head = lvl.tail = -1;
        levelEmptied(levelIdx, isBid);
    }
}

// A level just emptied. An empty side needs no scan at all; otherwise, if
// this was the best level, the next one is the nearest set bit on the worse
// side. It exists because count > 0 and this level was the extreme one, so
// the dereference is safe and idx - 1 cannot wrap.
ORDERBOOK_NOINLINE void FastOrderBook::levelEmptied(size_t levelIdx, bool isBid) noexcept {
    if (isBid) {
        clearBit(bidOccupied_, levelIdx);
        if (--bidLevelCount_ == 0) bestBidIdx_ = kNoIndex;
        else if (levelIdx == bestBidIdx_) bestBidIdx_ = *highestSetBitFrom(bidOccupied_, levelIdx - 1);
    } else {
        clearBit(askOccupied_, levelIdx);
        if (--askLevelCount_ == 0) bestAskIdx_ = kNoIndex;
        else if (levelIdx == bestAskIdx_) bestAskIdx_ = *lowestSetBitFrom(askOccupied_, levelIdx + 1);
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
                unlinkNode(frontSlot, false);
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
                unlinkNode(frontSlot, true);
                freeNode(frontSlot);
                activeOrders_ -= 1;
            }
        }
    }
}

// Seqlock writer: seq goes odd, both prices are stored, seq goes even again.
// The release fence orders the odd seq before the price stores, and the final
// release store orders the price stores before the even seq, which is what
// publishedTouch()'s acquire load / acquire fence pair relies on. Skipped
// entirely when the touch did not change (e.g. a cancel deep in the book).
void FastOrderBook::publishTouch() noexcept {
    const Price bid = bestBidIdx_ == kNoIndex ? kNoPrice : minPrice_ + static_cast<Price>(bestBidIdx_);
    const Price ask = bestAskIdx_ == kNoIndex ? kNoPrice : minPrice_ + static_cast<Price>(bestAskIdx_);
    if (bid == lastPubBid_ && ask == lastPubAsk_) return;

    const uint64_t s = published_.seq.load(std::memory_order_relaxed);
    published_.seq.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    published_.bid.store(bid, std::memory_order_relaxed);
    published_.ask.store(ask, std::memory_order_relaxed);
    published_.seq.store(s + 2, std::memory_order_release);

    lastPubBid_ = bid;
    lastPubAsk_ = ask;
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

// reserveForSubmission's slow path (see the header): each buffer is checked
// again and grown only if it needs to be.
ORDERBOOK_NOINLINE void FastOrderBook::growForSubmission(bool mayRest, bool isGoodForDay) {
    // (a) One call produces at most one trade per resting order.
    if (tradeScratch_.capacity() < activeOrders_) {
        tradeScratch_.reserve(std::max(activeOrders_, 2 * tradeScratch_.capacity()));
    }
    // (b) A slot for the remainder, if it may rest and none is free. Grow
    //     geometrically: reserve(size + 1) would make growth quadratic.
    if (mayRest && freeHead_ == -1 && pool_.size() == pool_.capacity()) {
        if (pool_.size() >= kMaxPoolSlots) {
            throw std::length_error("FastOrderBook: order pool exhausted");
        }
        pool_.reserve(std::min(kMaxPoolSlots, std::max<size_t>(16, 2 * pool_.capacity())));
    }
    // (c) A GoodForDay registry entry.
    if (isGoodForDay && goodForDayOrders_.size() == goodForDayOrders_.capacity()) {
        goodForDayOrders_.reserve(std::max<size_t>(16, 2 * goodForDayOrders_.capacity()));
    }
}

// Would a post-only order on `side` at level levelIdx trade on arrival?
bool FastOrderBook::wouldCross(Side side, size_t levelIdx) const noexcept {
    if (side == Side::Buy) return bestAskIdx_ != kNoIndex && bestAskIdx_ <= levelIdx;
    return bestBidIdx_ != kNoIndex && bestBidIdx_ >= levelIdx;
}

std::span<const Trade> FastOrderBook::addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                                      OrderOptions options) {
    const TimeInForce tif = options.tif;
    if (price < minPrice_ || price >= maxPrice_) {
        throw std::out_of_range("FastOrderBook::addLimitOrder: price outside configured ladder range");
    }
    validateNewOrder(id, quantity, "FastOrderBook::addLimitOrder");

    const bool mayRest = tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay;
    if (options.postOnly && !mayRest) [[unlikely]] {
        throw std::invalid_argument("FastOrderBook::addLimitOrder: post-only orders must be gtc or gfd");
    }
    const size_t levelIdx = index(price);
    if (mayRest) {
        // Only the SAME side counts: before matching, levels_[levelIdx] may
        // hold the opposite side's orders, which matching would consume.
        const bool ownOccupied = testBit(side == Side::Buy ? bidOccupied_ : askOccupied_, levelIdx);
        const Quantity ownTotal = ownOccupied ? levels_[levelIdx].totalQty : 0;
        if (ownTotal > std::numeric_limits<Quantity>::max() - quantity) {
            throw std::overflow_error("FastOrderBook::addLimitOrder: resting quantity at this price would overflow");
        }
    }

    reserveForSubmission(mayRest, tif == TimeInForce::GoodForDay);
    // Nothing below can throw: every buffer it touches was grown above.
    tradeScratch_.clear();

    if (tif == TimeInForce::FillOrKill && !canFullyFill(side, price, quantity)) {
        lastExecution_ = ExecutionReport{id, ExecutionStatus::Killed, 0, 0, quantity};
        ORDERBOOK_VERIFY_INVARIANTS();
        return tradeScratch_; // rejected outright -- book untouched, no partial fill
    }
    if (options.postOnly && wouldCross(side, levelIdx)) [[unlikely]] {
        lastExecution_ = ExecutionReport{id, ExecutionStatus::RejectedPostOnly, 0, 0, quantity};
        ORDERBOOK_VERIFY_INVARIANTS();
        return tradeScratch_; // would take liquidity -- book untouched, no sequence used
    }

    Order order{.id = id,
                .side = side,
                .type = OrderType::Limit,
                .tif = tif,
                .postOnly = options.postOnly,
                .price = price,
                .quantity = quantity,
                .sequence = ++nextSequence_};
    if (side == Side::Buy) matchBuy(order); else matchSell(order);

    Quantity rested = 0;
    if (mayRest && order.quantity > 0) {
        rested = order.quantity;
        const int32_t slot = allocNode(order);
        pushBack(levelIdx, slot, side == Side::Buy);
        idToSlot_[id] = slot;
        activeOrders_ += 1;
        if (tif == TimeInForce::GoodForDay) {
            goodForDayOrders_.push_back(GoodForDayEntry{id, order.sequence});
        }
    }

    publishTouch();
    // Computed after matching from the original and remaining quantity:
    // nothing is recorded inside the match loops.
    lastExecution_ = makeExecutionReport(id, quantity, quantity - order.quantity, rested);
    ORDERBOOK_VERIFY_INVARIANTS();
    return tradeScratch_;
}

std::span<const Trade> FastOrderBook::addMarketOrder(OrderId id, Side side, Quantity quantity) {
    validateNewOrder(id, quantity, "FastOrderBook::addMarketOrder");

    reserveForSubmission(false, false);
    tradeScratch_.clear();

    Order order{.id = id,
                .side = side,
                .type = OrderType::Market,
                .tif = TimeInForce::FillAndKill,
                .postOnly = false,
                .price = 0,
                .quantity = quantity,
                .sequence = ++nextSequence_};
    if (side == Side::Buy) matchBuy(order); else matchSell(order);
    // unfilled remainder is simply dropped -- market orders never rest

    publishTouch();
    lastExecution_ = makeExecutionReport(id, quantity, quantity - order.quantity, 0);
    ORDERBOOK_VERIFY_INVARIANTS();
    return tradeScratch_;
}

std::optional<std::span<const Trade>> FastOrderBook::modifyOrder(OrderId id, Price newPrice, Quantity newQuantity) {
    if (newPrice < minPrice_ || newPrice >= maxPrice_) {
        throw std::out_of_range("FastOrderBook::modifyOrder: price outside configured ladder range");
    }
    if (newQuantity == 0) {
        throw std::invalid_argument("FastOrderBook::modifyOrder: new quantity must be greater than zero (use cancelOrder)");
    }
    const int32_t slot = id < idToSlot_.size() ? idToSlot_[id] : -1;
    if (slot < 0) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return std::nullopt;
    }

    Node& node = pool_[static_cast<size_t>(slot)];
    const Side side = node.order.side;
    const bool isBid = side == Side::Buy;
    const size_t oldIdx = static_cast<size_t>(node.levelIndex);
    const size_t newIdx = index(newPrice);

    // (5) Same price, not larger: in place, keeping sequence and queue position.
    if (newIdx == oldIdx && newQuantity <= node.order.quantity) {
        levels_[oldIdx].totalQty -= node.order.quantity - newQuantity;
        node.order.quantity = newQuantity;
        tradeScratch_.clear();
        lastExecution_ = makeExecutionReport(id, newQuantity, 0, newQuantity);
        ORDERBOOK_VERIFY_INVARIANTS();
        return std::span<const Trade>(tradeScratch_);
    }

    // (4) The order loses priority: the overflow rule at the level it would
    //     join (same side only), not counting the order itself.
    Quantity own = testBit(isBid ? bidOccupied_ : askOccupied_, newIdx) ? levels_[newIdx].totalQty : 0;
    if (newIdx == oldIdx) own -= node.order.quantity;
    if (own > std::numeric_limits<Quantity>::max() - newQuantity) {
        throw std::overflow_error("FastOrderBook::modifyOrder: resting quantity at this price would overflow");
    }

    // (6) Post-only: a modify that would cross changes nothing.
    if (node.order.postOnly && wouldCross(side, newIdx)) {
        tradeScratch_.clear();
        lastExecution_ = ExecutionReport{id, ExecutionStatus::RejectedPostOnly, 0, 0, newQuantity};
        ORDERBOOK_VERIFY_INVARIANTS();
        return std::span<const Trade>(tradeScratch_);
    }

    // The order keeps its pool slot, so only the trade scratch and the
    // GoodForDay registry may need to grow. After this nothing can throw.
    const bool isGoodForDay = node.order.tif == TimeInForce::GoodForDay;
    reserveForSubmission(false, isGoodForDay);
    tradeScratch_.clear();

    // Take it out of its level (the slot and the id mapping stay; nothing
    // reads them while matching), then match it as a new incoming order.
    levels_[oldIdx].totalQty -= node.order.quantity;
    unlinkNode(slot, isBid);

    Order order = node.order;
    order.price = newPrice;
    order.quantity = newQuantity;
    order.sequence = ++nextSequence_;
    if (isBid) matchBuy(order); else matchSell(order);

    // pool_ cannot have reallocated (nothing allocated), so `node` is still valid.
    if (order.quantity > 0) {
        node.order = order;
        pushBack(newIdx, slot, isBid);
        if (isGoodForDay) {
            // The old entry goes stale (its sequence no longer matches), so
            // the order is still pruned exactly once.
            goodForDayOrders_.push_back(GoodForDayEntry{id, order.sequence});
        }
    } else {
        idToSlot_[id] = -1;
        freeNode(slot);
        activeOrders_ -= 1;
    }

    publishTouch();
    lastExecution_ = makeExecutionReport(id, newQuantity, newQuantity - order.quantity, order.quantity);
    ORDERBOOK_VERIFY_INVARIANTS();
    return std::span<const Trade>(tradeScratch_);
}

bool FastOrderBook::cancelOrder(OrderId id) noexcept {
    if (id >= idToSlot_.size()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    int32_t slot = idToSlot_[id];
    if (slot < 0) [[unlikely]] {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false; // most cancels target a real, still-resting order
    }

    Node& node = pool_[static_cast<size_t>(slot)];
    const Side side = node.order.side;
    const size_t levelIdx = static_cast<size_t>(node.levelIndex);

    levels_[levelIdx].totalQty -= node.order.quantity; // unlinkNode intentionally doesn't do this
    unlinkNode(slot, side == Side::Buy);

    idToSlot_[id] = -1;
    freeNode(slot);
    activeOrders_ -= 1;

    publishTouch();
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

bool FastOrderBook::reduceOrder(OrderId id, Quantity newQuantity) noexcept {
    if (id >= idToSlot_.size()) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }
    int32_t slot = idToSlot_[id];
    if (slot < 0) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    Node& node = pool_[static_cast<size_t>(slot)];
    if (newQuantity == 0 || newQuantity >= node.order.quantity) {
        ORDERBOOK_VERIFY_INVARIANTS();
        return false;
    }

    Quantity delta = node.order.quantity - newQuantity;
    node.order.quantity = newQuantity;
    levels_[static_cast<size_t>(node.levelIndex)].totalQty -= delta;
    ORDERBOOK_VERIFY_INVARIANTS();
    return true;
}

size_t FastOrderBook::advanceToNextDay() noexcept {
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
    ORDERBOOK_VERIFY_INVARIANTS();
    return pruned; // cancelOrder already called publishTouch() for each successful prune
}

std::optional<Price> FastOrderBook::bestBid() const noexcept {
    auto idx = bestBidIndex();
    if (!idx) return std::nullopt;
    return minPrice_ + static_cast<Price>(*idx);
}

std::optional<Price> FastOrderBook::bestAsk() const noexcept {
    auto idx = bestAskIndex();
    if (!idx) return std::nullopt;
    return minPrice_ + static_cast<Price>(*idx);
}

std::optional<Price> FastOrderBook::spread() const noexcept {
    auto b = bestBid();
    auto a = bestAsk();
    if (!b || !a) return std::nullopt;
    return *a - *b;
}

std::vector<BookLevel> FastOrderBook::bidLevels(size_t depth) const {
    std::vector<BookLevel> result;
    const size_t n = std::min(depth, bidLevelCount_); // depth is caller-supplied; never trust it as an allocation size
    result.reserve(n);
    size_t idx = bestBidIdx_;
    while (result.size() < n) {
        const PriceLevel& lvl = levels_[idx];
        result.push_back(BookLevel{minPrice_ + static_cast<Price>(idx), lvl.totalQty, lvl.orderCount});
        if (result.size() < n) idx = nextLevel(idx, true);
    }
    return result;
}

std::vector<BookLevel> FastOrderBook::askLevels(size_t depth) const {
    std::vector<BookLevel> result;
    const size_t n = std::min(depth, askLevelCount_);
    result.reserve(n);
    size_t idx = bestAskIdx_;
    while (result.size() < n) {
        const PriceLevel& lvl = levels_[idx];
        result.push_back(BookLevel{minPrice_ + static_cast<Price>(idx), lvl.totalQty, lvl.orderCount});
        if (result.size() < n) idx = nextLevel(idx, false);
    }
    return result;
}

// ---- read-only per-order (L3) view -----------------------------------------

std::optional<Order> FastOrderBook::findOrder(OrderId id) const noexcept {
    if (id >= idToSlot_.size()) return std::nullopt;
    const int32_t slot = idToSlot_[id];
    if (slot < 0) return std::nullopt;
    return pool_[static_cast<size_t>(slot)].order;
}

std::vector<Order> FastOrderBook::orders(Side side, size_t maxOrders) const {
    std::vector<Order> result;
    const bool isBid = side == Side::Buy;
    size_t idx = isBid ? bestBidIdx_ : bestAskIdx_;
    for (size_t remaining = isBid ? bidLevelCount_ : askLevelCount_; remaining > 0 && result.size() < maxOrders;
         --remaining) {
        for (int32_t s = levels_[idx].head; s != -1 && result.size() < maxOrders;
             s = pool_[static_cast<size_t>(s)].next) {
            result.push_back(pool_[static_cast<size_t>(s)].order);
        }
        if (remaining > 1) idx = nextLevel(idx, isBid);
    }
    return result;
}

// ---- invariant checker ------------------------------------------------------
//
// Recomputes the best levels and level counts from the raw bitmaps instead of
// trusting bestBidIdx_/bestAskIdx_, so F6 can compare the two.

namespace {

[[noreturn]] void invariantFailure(const std::string& what) {
    throw std::logic_error("FastOrderBook::checkInvariants: " + what);
}

std::string levelName(size_t idx, Price price) {
    return "level " + std::to_string(idx) + " (price " + std::to_string(price) + ")";
}

} // namespace

void FastOrderBook::checkInvariants(bool fullLevelScan) const {
    const size_t words = (numLevels_ + 63) / 64;
    if (levels_.size() != numLevels_ || bidOccupied_.size() != words || askOccupied_.size() != words) {
        invariantFailure("F1: ladder/bitmap sizes do not match numLevels_ " + std::to_string(numLevels_));
    }

    // F1: no bit at or above numLevels_.
    if (numLevels_ % 64 != 0) {
        const uint64_t padding = ~uint64_t{0} << (numLevels_ % 64);
        if ((bidOccupied_.back() & padding) != 0 || (askOccupied_.back() & padding) != 0) {
            invariantFailure("F1: bitmap bit set at or above numLevels_ " + std::to_string(numLevels_)
                             + " (word " + std::to_string(words - 1) + ")");
        }
    }

    // F2: no level is occupied on both sides.
    for (size_t w = 0; w < words; ++w) {
        const uint64_t both = bidOccupied_[w] & askOccupied_[w];
        if (both != 0) {
            const size_t idx = w * 64 + static_cast<size_t>(std::countr_zero(both));
            invariantFailure("F2: " + levelName(idx, minPrice_ + static_cast<Price>(idx))
                             + " is marked occupied on both sides");
        }
    }

    // F3: walk every occupied level.
    std::vector<unsigned char> visited(pool_.size(), 0); // 0 = unseen, 1 = live, 2 = on the free list
    size_t reachable = 0;
    auto checkLevel = [&](size_t idx, Side side) {
        const PriceLevel& lvl = levels_[idx];
        const Price price = minPrice_ + static_cast<Price>(idx);
        auto where = [&] { return levelName(idx, price); };
        if (lvl.head == -1 || lvl.tail == -1 || lvl.orderCount == 0) {
            invariantFailure("F3: occupied " + where() + " has no orders (head " + std::to_string(lvl.head)
                             + ", tail " + std::to_string(lvl.tail) + ", count " + std::to_string(lvl.orderCount) + ")");
        }
        int32_t prev = -1;
        uint32_t count = 0;
        Quantity sum = 0;
        bool sumOverflowed = false;
        Sequence lastSequence = 0;
        for (int32_t s = lvl.head; s != -1; s = pool_[static_cast<size_t>(s)].next) {
            if (s < 0 || static_cast<size_t>(s) >= pool_.size()) {
                invariantFailure("F3: slot " + std::to_string(s) + " out of range at " + where());
            }
            const size_t slot = static_cast<size_t>(s);
            if (visited[slot] != 0) invariantFailure("F3: slot " + std::to_string(s) + " visited twice at " + where());
            visited[slot] = 1;

            const Node& node = pool_[slot];
            auto at = [&] {
                return " (slot " + std::to_string(s) + ", order " + std::to_string(node.order.id) + ", " + where() + ")";
            };
            if (node.prev != prev) invariantFailure("F3: prev link " + std::to_string(node.prev) + " != " + std::to_string(prev) + at());
            if (node.levelIndex != static_cast<int32_t>(idx)) {
                invariantFailure("F3: node levelIndex " + std::to_string(node.levelIndex) + " is wrong" + at());
            }
            if (node.order.side != side) invariantFailure("F3: order side does not match the bitmap" + at());
            if (node.order.price != price) invariantFailure("F3: order price " + std::to_string(node.order.price) + " != level price" + at());
            if (node.order.quantity == 0) invariantFailure("F3: resting order with zero quantity" + at());
            if (node.order.type != OrderType::Limit) invariantFailure("F3: resting order is not a limit order" + at());
            if (node.order.tif != TimeInForce::GoodTillCancel && node.order.tif != TimeInForce::GoodForDay) {
                invariantFailure("F3: resting order has a tif that never rests" + at());
            }
            if (count != 0 && node.order.sequence <= lastSequence) {
                invariantFailure("F3: sequence " + std::to_string(node.order.sequence) + " not above previous "
                                 + std::to_string(lastSequence) + at());
            }
            if (node.order.id >= idToSlot_.size() || idToSlot_[node.order.id] != s) {
                invariantFailure("F3: idToSlot_ does not point at the order" + at());
            }
            lastSequence = node.order.sequence;
            if (sum > std::numeric_limits<Quantity>::max() - node.order.quantity) sumOverflowed = true;
            sum += node.order.quantity;
            ++count;
            prev = s;
        }
        if (lvl.tail != prev) {
            invariantFailure("F3: tail " + std::to_string(lvl.tail) + " is not the last slot " + std::to_string(prev)
                             + " at " + where());
        }
        if (lvl.orderCount != count) {
            invariantFailure("F3: orderCount " + std::to_string(lvl.orderCount) + " != " + std::to_string(count)
                             + " orders walked at " + where());
        }
        if (sumOverflowed || lvl.totalQty != sum) {
            invariantFailure("F3: totalQty " + std::to_string(lvl.totalQty) + " != exact sum of order quantities"
                             + (sumOverflowed ? std::string(" (sum exceeds 2^64-1)") : " " + std::to_string(sum))
                             + " at " + where());
        }
        reachable += count;
    };
    for (size_t w = 0; w < words; ++w) {
        for (uint64_t bits = bidOccupied_[w]; bits != 0; bits &= bits - 1) {
            checkLevel(w * 64 + static_cast<size_t>(std::countr_zero(bits)), Side::Buy);
        }
        for (uint64_t bits = askOccupied_[w]; bits != 0; bits &= bits - 1) {
            checkLevel(w * 64 + static_cast<size_t>(std::countr_zero(bits)), Side::Sell);
        }
    }

    // F4: the id table, the live count and the reachable nodes agree.
    if (reachable != activeOrders_) {
        invariantFailure("F4: activeOrders_ " + std::to_string(activeOrders_) + " != " + std::to_string(reachable)
                         + " reachable orders");
    }
    size_t mapped = 0;
    for (size_t id = 0; id < idToSlot_.size(); ++id) {
        const int32_t s = idToSlot_[id];
        if (s == -1) continue;
        ++mapped;
        if (s < 0 || static_cast<size_t>(s) >= pool_.size() || visited[static_cast<size_t>(s)] != 1) {
            invariantFailure("F4: idToSlot_[" + std::to_string(id) + "] = " + std::to_string(s)
                             + " is not a reachable resting order");
        }
    }
    if (mapped != reachable) {
        invariantFailure("F4: idToSlot_ has " + std::to_string(mapped) + " entries but " + std::to_string(reachable)
                         + " orders are reachable");
    }

    // F5: the intrusive free list (freeHead_ -> next -> ...) holds only dead,
    // distinct slots, and nothing leaks. Marking each visited slot doubles as
    // the cycle guard: a cycle revisits a slot.
    size_t freeCount = 0;
    for (int32_t s = freeHead_; s != -1; s = pool_[static_cast<size_t>(s)].next) {
        if (s < 0 || static_cast<size_t>(s) >= pool_.size()) invariantFailure("F5: free slot " + std::to_string(s) + " out of range");
        unsigned char& mark = visited[static_cast<size_t>(s)];
        if (mark == 1) invariantFailure("F5: free list holds live slot " + std::to_string(s));
        if (mark == 2) invariantFailure("F5: free list holds slot " + std::to_string(s) + " twice (cycle)");
        mark = 2;
        if (pool_[static_cast<size_t>(s)].levelIndex != -1) {
            invariantFailure("F5: free slot " + std::to_string(s) + " still has levelIndex "
                             + std::to_string(pool_[static_cast<size_t>(s)].levelIndex));
        }
        ++freeCount;
    }
    if (freeCount + activeOrders_ != pool_.size()) {
        invariantFailure("F5: pool leak: " + std::to_string(freeCount) + " free + " + std::to_string(activeOrders_)
                         + " live != pool size " + std::to_string(pool_.size()));
    }

    // Exact best levels and level counts, straight from the bitmaps.
    std::optional<size_t> bestBidIdx, bestAskIdx;
    size_t bidLevelsSeen = 0, askLevelsSeen = 0;
    for (size_t w = 0; w < words; ++w) {
        bidLevelsSeen += static_cast<size_t>(std::popcount(bidOccupied_[w]));
        askLevelsSeen += static_cast<size_t>(std::popcount(askOccupied_[w]));
    }
    for (size_t w = words; w-- > 0;) {
        if (bidOccupied_[w] != 0) {
            bestBidIdx = w * 64 + static_cast<size_t>(63 - std::countl_zero(bidOccupied_[w]));
            break;
        }
    }
    for (size_t w = 0; w < words; ++w) {
        if (askOccupied_[w] != 0) {
            bestAskIdx = w * 64 + static_cast<size_t>(std::countr_zero(askOccupied_[w]));
            break;
        }
    }

    // F6: the maintained best indices and level counts are exact.
    auto indexName = [](size_t i) { return i == kNoIndex ? std::string("none") : std::to_string(i); };
    if (bestBidIdx_ != bestBidIdx.value_or(kNoIndex) || bidLevelCount_ != bidLevelsSeen) {
        invariantFailure("F6: bid best index " + indexName(bestBidIdx_) + " / level count " + std::to_string(bidLevelCount_)
                         + " != bitmap " + indexName(bestBidIdx.value_or(kNoIndex)) + " / " + std::to_string(bidLevelsSeen));
    }
    if (bestAskIdx_ != bestAskIdx.value_or(kNoIndex) || askLevelCount_ != askLevelsSeen) {
        invariantFailure("F6: ask best index " + indexName(bestAskIdx_) + " / level count " + std::to_string(askLevelCount_)
                         + " != bitmap " + indexName(bestAskIdx.value_or(kNoIndex)) + " / " + std::to_string(askLevelsSeen));
    }

    // F7: the published touch (and the writer's copy of it) mirrors the
    // exact best prices. The parity check comes first: publishedTouch() would
    // spin forever on a sequence left odd.
    if ((published_.seq.load(std::memory_order_relaxed) & 1) != 0) {
        invariantFailure("F7: published touch left mid-update (odd sequence)");
    }
    const Price bid = bestBidIdx ? minPrice_ + static_cast<Price>(*bestBidIdx) : kNoPrice;
    const Price ask = bestAskIdx ? minPrice_ + static_cast<Price>(*bestAskIdx) : kNoPrice;
    const Touch touch = publishedTouch();
    if (touch.bid != bid || touch.ask != ask || publishedBestBid() != bid || publishedBestAsk() != ask
        || lastPubBid_ != bid || lastPubAsk_ != ask) {
        invariantFailure("F7: published touch " + std::to_string(touch.bid) + "/" + std::to_string(touch.ask)
                         + " (writer copy " + std::to_string(lastPubBid_) + "/" + std::to_string(lastPubAsk_)
                         + ") != best prices " + std::to_string(bid) + "/" + std::to_string(ask));
    }

    // F8: not crossed.
    if (bestBidIdx && bestAskIdx && *bestBidIdx >= *bestAskIdx) {
        invariantFailure("F8: crossed book, best bid " + std::to_string(bid) + " >= best ask " + std::to_string(ask));
    }

    // F9: every resting GoodForDay order is registered with its own sequence.
    std::vector<std::pair<OrderId, Sequence>> registered;
    registered.reserve(goodForDayOrders_.size());
    for (const GoodForDayEntry& e : goodForDayOrders_) registered.emplace_back(e.id, e.sequence);
    std::sort(registered.begin(), registered.end());
    for (size_t slot = 0; slot < pool_.size(); ++slot) {
        if (visited[slot] != 1) continue;
        const Order& o = pool_[slot].order;
        if (o.tif == TimeInForce::GoodForDay
            && !std::binary_search(registered.begin(), registered.end(), std::make_pair(o.id, o.sequence))) {
            invariantFailure("F9: resting GoodForDay order " + std::to_string(o.id) + " (sequence "
                             + std::to_string(o.sequence) + ") is not registered for advanceToNextDay");
        }
    }

    // F10 (O(levels), opt-in): every unoccupied level is clean.
    if (fullLevelScan) {
        for (size_t idx = 0; idx < numLevels_; ++idx) {
            if (testBit(bidOccupied_, idx) || testBit(askOccupied_, idx)) continue;
            const PriceLevel& lvl = levels_[idx];
            if (lvl.orderCount != 0 || lvl.totalQty != 0 || lvl.head != -1 || lvl.tail != -1) {
                invariantFailure("F10: unoccupied " + levelName(idx, minPrice_ + static_cast<Price>(idx))
                                 + " is not clean (count " + std::to_string(lvl.orderCount) + ", qty "
                                 + std::to_string(lvl.totalQty) + ", head " + std::to_string(lvl.head) + ", tail "
                                 + std::to_string(lvl.tail) + ")");
            }
        }
    }
}

} // namespace orderbook
