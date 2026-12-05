#pragma once

// FastOrderBook -- same matching semantics as OrderBook (order_book.h), but
// built for throughput/latency instead of clarity. It trades one thing for
// speed: prices must fall in a bounded, pre-declared range [minPrice, maxPrice)
// and order ids must be dense integers below a pre-declared bound. In exchange:
//
//   * "find/insert this price level"     std::map: O(log n) tree walk,
//                                         heap-scattered nodes
//                                         FastOrderBook: O(1) array index
//
//   * "allocate/free an order"           std::list: malloc/free per node
//                                         FastOrderBook: pop/push a free-list
//                                         index into a pre-reserved pool --
//                                         zero allocator calls in steady state
//
//   * "find the best bid/ask"            std::map: O(1) already (map::begin()
//                                         is O(1) per the standard)
//                                         FastOrderBook: O(1) verified hint,
//                                         falling back to a word-at-a-time
//                                         bitmap scan (std::countr_zero /
//                                         std::countl_zero) on a miss
//
// So the honest win isn't "best bid/ask lookup" -- both are already O(1)
// there. The win is insert/cancel/match throughput: no heap allocation, no
// tree rebalancing, and a contiguous, cache-friendly memory layout instead of
// pointer-chasing through scattered tree/list nodes. See the .cpp for the
// implementation notes.
//
// Concurrency: this class is NOT thread-safe. It is meant to be owned and
// mutated by exactly one thread (the common real-world design: one matching
// thread per symbol, so there's never a lock to take). The one exception is
// publishedBestBid()/publishedBestAsk(), which any thread may call
// concurrently with the owning thread's mutation, lock-free, because the
// published touch price lives in its own cache-line-padded atomics with
// acquire/release ordering. Nothing else on this class gets that guarantee.

#include "orderbook/order_book.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace orderbook {

class FastOrderBook {
public:
    static constexpr Price kNoPrice = std::numeric_limits<Price>::min();

    // expectedOrders sizes the initial pool reservation (grows past it if
    // needed); maxOrderId bounds the direct-indexed id lookup table -- ids
    // must be < maxOrderId. Both exist so all the big allocations happen
    // once, up front, in the constructor, not scattered through the hot path.
    FastOrderBook(std::string symbol, Price minPrice, Price maxPrice,
                  size_t expectedOrders = 4096, size_t maxOrderId = 1'000'000);

    // Returns a view into an internal scratch buffer that this call clears
    // and refills -- valid until the next call into this object. This is
    // what makes it allocation-free in steady state: a std::vector<Trade>
    // returned by value would need a fresh heap buffer (or at best NRVO
    // eliding the copy, but not the allocation) on every single call.
    // Treat it the way you'd treat an iterator: don't hold it past the next
    // mutating call.
    // Same semantics as OrderBook::addLimitOrder -- see order_book.h for the
    // tif contract and validation (std::invalid_argument for a zero quantity
    // or an id that is already resting). Additionally throws
    // std::out_of_range if price is outside [minPrice, maxPrice) or
    // id >= maxOrderId. FillOrKill's feasibility check reads levels_[i].totalQty
    // directly (already cached per level), so it's O(1) per level instead of
    // walking each level's order list the way the reference engine has to.
    [[nodiscard]] std::span<const Trade> addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                                         TimeInForce tif = TimeInForce::GoodTillCancel);
    [[nodiscard]] std::span<const Trade> addMarketOrder(OrderId id, Side side, Quantity quantity);

    [[nodiscard]] bool cancelOrder(OrderId id);
    [[nodiscard]] bool reduceOrder(OrderId id, Quantity newQuantity);

    // Cancels every still-resting GoodForDay order and advances the day
    // counter. No clock lives inside this class -- the owning thread calls
    // this whenever it decides a day has ended. Returns how many orders
    // were pruned.
    size_t advanceToNextDay();
    size_t currentDay() const { return currentDay_; }

    std::optional<Price> bestBid() const;
    std::optional<Price> bestAsk() const;
    std::optional<Price> spread() const;

    std::vector<BookLevel> bidLevels(size_t depth) const;
    std::vector<BookLevel> askLevels(size_t depth) const;

    size_t orderCount() const { return activeOrders_; }
    const std::string& symbol() const { return symbol_; }
    Price minPrice() const { return minPrice_; }
    Price maxPrice() const { return maxPrice_; }

    // Thread-safe (see class comment). kNoPrice means "no resting orders on
    // that side" -- check against it before treating the result as a price.
    Price publishedBestBid() const { return published_.bid.load(std::memory_order_acquire); }
    Price publishedBestAsk() const { return published_.ask.load(std::memory_order_acquire); }

    // ---- read-only per-order (L3) view ------------------------------------
    // Same contract as the OrderBook functions of the same names.

    // Ids are valid in [0, maxOrderId()).
    size_t maxOrderId() const noexcept { return idToSlot_.size(); }

    // nullopt if the id is not resting, including any id >= maxOrderId().
    // Never throws.
    std::optional<Order> findOrder(OrderId id) const noexcept;

    // Best price first, FIFO within a level. f must not mutate the book
    // (undefined behaviour, like iterator invalidation).
    template <typename F>
    void forEachOrder(Side side, F&& f) const {
        if (side == Side::Buy) {
            for (auto idx = bestBidIndex(); idx;
                 idx = (*idx == 0) ? std::nullopt : highestSetBitFrom(bidOccupied_, *idx - 1)) {
                for (int32_t s = levels_[*idx].head; s != -1; s = pool_[static_cast<size_t>(s)].next) {
                    f(pool_[static_cast<size_t>(s)].order);
                }
            }
        } else {
            for (auto idx = bestAskIndex(); idx; idx = lowestSetBitFrom(askOccupied_, *idx + 1)) {
                for (int32_t s = levels_[*idx].head; s != -1; s = pool_[static_cast<size_t>(s)].next) {
                    f(pool_[static_cast<size_t>(s)].order);
                }
            }
        }
    }

    std::vector<Order> orders(Side side, size_t maxOrders = std::numeric_limits<size_t>::max()) const;

    // Verifies every internal invariant ("F1".."F10") and throws
    // std::logic_error naming the first violated one and its location
    // (level / slot / id). O(levels/64 + pool + maxOrderId) by default;
    // fullLevelScan additionally checks that every unoccupied level is clean,
    // which is O(levels). Does not modify the best-price hints, so it cannot
    // hide a stale one. Always compiled; when ORDERBOOK_CHECK_INVARIANTS is
    // defined while building the library, every mutating public method calls
    // checkInvariants(false) before returning.
    void checkInvariants(bool fullLevelScan = false) const;

private:
    // Test-only backdoor, see OrderBook.
    friend struct InvariantTestAccess;

    struct PriceLevel {
        Quantity totalQty  = 0;
        uint32_t orderCount = 0;
        int32_t  head = -1; // pool index, FIFO front
        int32_t  tail = -1; // pool index, FIFO back
    };

    // Intrusive list node: prev/next are pool INDICES, not pointers. That's
    // deliberate, not just a style choice -- pool_ is a std::vector that can
    // reallocate (grow) as more orders arrive. A pointer into it would dangle
    // the moment that happens. An index into it stays valid forever, because
    // it's relative to the vector, not to any particular buffer address.
    struct Node {
        Order   order{};
        int32_t prev = -1;
        int32_t next = -1;
        int32_t levelIndex = -1;
    };

    // Cache-line-isolated so a reader thread polling the published touch
    // price never invalidates a cache line the matching thread is actively
    // writing (and vice versa). The padding is what actually earns the
    // isolation -- alignas alone only fixes where this struct *starts*;
    // without the padding, whatever member follows it in the class could
    // still land on the same 64-byte line.
    struct alignas(64) PublishedTouch {
        std::atomic<Price> bid{kNoPrice};
        std::atomic<Price> ask{kNoPrice};
        char reserved[64 - 2 * sizeof(std::atomic<Price>)]{};
    };

    Price       minPrice_;
    Price       maxPrice_;
    size_t      numLevels_;
    std::string symbol_;

    std::vector<PriceLevel> levels_;      // size numLevels_, index = price - minPrice_
    std::vector<uint64_t>   bidOccupied_; // 1 bit per level: does it have resting bids?
    std::vector<uint64_t>   askOccupied_; // 1 bit per level: does it have resting asks?

    std::vector<Node>    pool_;     // order arena; grows via push_back only, never shrinks
    std::vector<int32_t> freeList_; // recycled pool slots (stack, LIFO)
    std::vector<int32_t> idToSlot_; // OrderId -> pool slot, direct-indexed, -1 = none

    size_t   activeOrders_ = 0;
    Sequence nextSequence_ = 0;
    size_t   currentDay_ = 0;

    // Same bounded-staleness, sequence-checked tracking as OrderBook -- see
    // its comment on the equivalent member.
    struct GoodForDayEntry {
        OrderId  id;
        Sequence sequence;
    };
    std::vector<GoodForDayEntry> goodForDayOrders_;

    // Best-effort cached "last known best" index per side. Verified with a
    // single bit test before use; only falls back to a full bitmap scan when
    // the hint has gone stale (its level emptied out since the last read).
    mutable std::optional<size_t> bidHint_;
    mutable std::optional<size_t> askHint_;

    PublishedTouch published_;

    std::vector<Trade> tradeScratch_; // reused across calls, see addLimitOrder doc

    size_t index(Price p) const { return static_cast<size_t>(p - minPrice_); }

    static void setBit(std::vector<uint64_t>& bits, size_t idx);
    static void clearBit(std::vector<uint64_t>& bits, size_t idx);
    static bool testBit(const std::vector<uint64_t>& bits, size_t idx);

    std::optional<size_t> lowestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const;
    std::optional<size_t> highestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const;

    std::optional<size_t> bestBidIndex() const;
    std::optional<size_t> bestAskIndex() const;

    int32_t allocNode(const Order& o);
    void    freeNode(int32_t slot);
    void    pushBack(size_t levelIdx, int32_t slot, std::vector<uint64_t>& occupied, bool isBid);
    void    unlinkNode(int32_t slot, std::vector<uint64_t>& occupied);

    void matchBuy(Order& incoming);
    void matchSell(Order& incoming);
    void publishTouch();

    bool canFullyFill(Side side, Price price, Quantity quantity) const;
    void validateNewOrder(OrderId id, Quantity quantity, const char* where) const;
};

} // namespace orderbook
