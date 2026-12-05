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
//                                         FastOrderBook: O(1) read of an exact
//                                         best index per side, kept up to date
//                                         eagerly; when the best level empties,
//                                         a word-at-a-time bitmap scan
//                                         (std::countr_zero / std::countl_zero)
//                                         finds the next one, and an empty side
//                                         is known from a level count without
//                                         any scan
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
// the published touch: publishedTouch(), publishedBestBid() and
// publishedBestAsk() may be called by any thread concurrently with the owning
// thread's mutation, lock-free. publishedTouch() returns a consistent
// {bid, ask} pair -- one the book was really in after some call -- through a
// seqlock in its own cache line. publishedBestBid()/publishedBestAsk() are
// single atomic loads: each is fresh on its own, but two separate calls are
// not consistent with each other (the book may change in between), so use
// publishedTouch() whenever you need both sides. Nothing else on this class
// may be called concurrently.
//
// Copy/move: FastOrderBook is neither copyable nor movable (the published
// touch's atomics make it immovable). Hold it by reference, or allocate it
// once (e.g. std::unique_ptr) if it has to be handed around.
//
// Exception guarantees: cancelOrder, reduceOrder and advanceToNextDay never
// throw (and never allocate). addLimitOrder/addMarketOrder/modifyOrder give
// the strong guarantee: if they throw -- a validation error, or
// std::bad_alloc / std::length_error while growing the order pool or a
// scratch buffer -- the book is exactly as it was, including the next
// sequence number and lastExecution(). All growth happens before the call
// changes anything.
//
// Both engines satisfy the OrderEngine concept (engine.h).

#include "orderbook/order_book.h"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace orderbook {

// MSVC /W4 reports C4324 ("structure was padded due to alignment specifier")
// for the cache-line-aligned published touch below; that padding is the point.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class FastOrderBook {
public:
    // Marks an empty side in the published touch. Never a valid price:
    // kNoPrice (INT64_MIN) < kMinValidPrice.
    static constexpr Price kNoPrice = std::numeric_limits<Price>::min();
    static_assert(kNoPrice < kMinValidPrice, "kNoPrice must lie outside the price domain");

    // Most price levels / pool slots: both are indexed with int32_t.
    static constexpr size_t kMaxLevels = static_cast<size_t>(std::numeric_limits<int32_t>::max());
    static constexpr size_t kMaxPoolSlots = static_cast<size_t>(std::numeric_limits<int32_t>::max());

    // The ladder is [minPrice, maxPrice). expectedOrders sizes the initial
    // pool reservation (it grows past it if needed, which copies the arena:
    // size it for the expected peak if latency matters); maxOrderId bounds
    // the direct-indexed id lookup table -- ids must be < maxOrderId. Both
    // exist so all the big allocations happen once, up front, in the
    // constructor, not scattered through the hot path.
    //
    // Throws std::invalid_argument, before allocating anything, if
    //   * maxPrice <= minPrice (empty ladder);
    //   * minPrice < kMinValidPrice or maxPrice > kMaxValidPrice + 1 (the
    //     ladder leaves the shared price domain; this also rejects
    //     minPrice == kNoPrice);
    //   * maxPrice - minPrice > kMaxLevels (price range too wide);
    //   * expectedOrders > kMaxPoolSlots.
    FastOrderBook(std::string symbol, Price minPrice, Price maxPrice,
                  size_t expectedOrders = 4096, size_t maxOrderId = 1'000'000);

    FastOrderBook(const FastOrderBook&) = delete;
    FastOrderBook& operator=(const FastOrderBook&) = delete;
    FastOrderBook(FastOrderBook&&) = delete;
    FastOrderBook& operator=(FastOrderBook&&) = delete;
    ~FastOrderBook() = default;

    // Returns a view into an internal scratch buffer that this call clears
    // and refills -- valid until the next call into this object. This is
    // what makes it allocation-free in steady state: a std::vector<Trade>
    // returned by value would need a fresh heap buffer (or at best NRVO
    // eliding the copy, but not the allocation) on every single call.
    // Treat it the way you'd treat an iterator: don't hold it past the next
    // mutating call.
    // Same semantics as OrderBook::addLimitOrder -- see order_book.h for the
    // tif contract and validation. Errors, in this order, each leaving the
    // book untouched and consuming no sequence number:
    //   std::out_of_range       price outside [minPrice, maxPrice), then
    //                           id >= maxOrderId
    //   std::invalid_argument   quantity 0, or the id is already resting
    //   std::overflow_error     GoodTillCancel/GoodForDay order whose
    //                           same-side level total plus quantity would
    //                           exceed 2^64-1 (the same rule as OrderBook)
    //   std::length_error       the order could rest but the pool already
    //                           holds kMaxPoolSlots orders
    // FillOrKill's feasibility check reads levels_[i].totalQty directly
    // (cached per level), so it's O(1) per level.
    [[nodiscard]] std::span<const Trade> addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                                         TimeInForce tif = TimeInForce::GoodTillCancel) {
        return addLimitOrder(id, side, price, quantity, OrderOptions{tif, false});
    }
    // Post-only through OrderOptions; same rules as OrderBook (a post-only
    // FillAndKill/FillOrKill is std::invalid_argument, checked before
    // std::overflow_error; a crossing post-only order is RejectedPostOnly).
    [[nodiscard]] std::span<const Trade> addLimitOrder(OrderId id, Side side, Price price, Quantity quantity,
                                                         OrderOptions options);
    [[nodiscard]] std::span<const Trade> addMarketOrder(OrderId id, Side side, Quantity quantity);

    // Cancel-replace; same contract as OrderBook::modifyOrder, except that
    // newPrice must lie in [minPrice, maxPrice) (std::out_of_range) and an id
    // >= maxOrderId() is simply not resting (std::nullopt). The order keeps
    // its pool slot, so a modify never grows the pool. The span is valid
    // until the next call, like addLimitOrder's.
    [[nodiscard]] std::optional<std::span<const Trade>> modifyOrder(OrderId id, Price newPrice, Quantity newQuantity);

    [[nodiscard]] bool cancelOrder(OrderId id) noexcept;
    [[nodiscard]] bool reduceOrder(OrderId id, Quantity newQuantity) noexcept;

    // Same contract as OrderBook::lastExecution.
    const ExecutionReport& lastExecution() const noexcept { return lastExecution_; }

    // Cancels every still-resting GoodForDay order and advances the day
    // counter. No clock lives inside this class -- the owning thread calls
    // this whenever it decides a day has ended. Returns how many orders
    // were pruned.
    size_t advanceToNextDay() noexcept;
    size_t currentDay() const noexcept { return currentDay_; }

    // Pure O(1) reads of the exact best index.
    std::optional<Price> bestBid() const noexcept;
    std::optional<Price> bestAsk() const noexcept;
    // ask - bid; cannot overflow, both prices lie in the shared price domain.
    std::optional<Price> spread() const noexcept;

    // At most min(depth, occupied levels) entries; allocates exactly that
    // many (nothing for depth == 0) and stops after the last occupied level.
    std::vector<BookLevel> bidLevels(size_t depth) const;
    std::vector<BookLevel> askLevels(size_t depth) const;

    size_t orderCount() const noexcept { return activeOrders_; }
    const std::string& symbol() const noexcept { return symbol_; }
    Price minPrice() const noexcept { return minPrice_; }
    Price maxPrice() const noexcept { return maxPrice_; }

    // ---- published touch: callable from any thread (see class comment) ------
    // kNoPrice means "no resting orders on that side" -- check against it
    // before treating a value as a price.
    struct Touch {
        Price bid;
        Price ask;
        friend bool operator==(const Touch&, const Touch&) = default;
    };

    // A consistent {bid, ask} pair: both values come from the same
    // publication, i.e. a state the book was really in after some call.
    // Lock-free for the writer; a reader retries while a publication is in
    // progress (a few instructions).
    Touch publishedTouch() const noexcept {
        for (;;) {
            const uint64_t s1 = published_.seq.load(std::memory_order_acquire);
            if ((s1 & 1) != 0) continue; // writer mid-update
            const Price bid = published_.bid.load(std::memory_order_relaxed);
            const Price ask = published_.ask.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (published_.seq.load(std::memory_order_relaxed) == s1) return Touch{bid, ask};
        }
    }

    // Each is individually fresh, but two separate calls are NOT consistent
    // with each other; use publishedTouch() when you need both sides.
    Price publishedBestBid() const noexcept { return published_.bid.load(std::memory_order_acquire); }
    Price publishedBestAsk() const noexcept { return published_.ask.load(std::memory_order_acquire); }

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
        const bool isBid = side == Side::Buy;
        size_t idx = isBid ? bestBidIdx_ : bestAskIdx_;
        for (size_t remaining = isBid ? bidLevelCount_ : askLevelCount_; remaining > 0; --remaining) {
            for (int32_t s = levels_[idx].head; s != -1; s = pool_[static_cast<size_t>(s)].next) {
                f(pool_[static_cast<size_t>(s)].order);
            }
            if (remaining > 1) idx = nextLevel(idx, isBid);
        }
    }

    std::vector<Order> orders(Side side, size_t maxOrders = std::numeric_limits<size_t>::max()) const;

    // Verifies every internal invariant ("F1".."F10") and throws
    // std::logic_error naming the first violated one and its location
    // (level / slot / id). O(levels/64 + pool + maxOrderId) by default;
    // fullLevelScan additionally checks that every unoccupied level is clean,
    // which is O(levels). It recomputes the best levels from the raw bitmaps
    // and compares them with the maintained ones. Always compiled; when
    // ORDERBOOK_CHECK_INVARIANTS is defined while building the library, every
    // mutating public method calls checkInvariants(false) before returning.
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
    static_assert(sizeof(Node) == 64, "a pool node must stay one 64-byte cache line");

    // The published touch, a seqlock: seq is odd while the writer is
    // updating bid/ask and even otherwise, so a reader that sees the same
    // even seq before and after reading both prices got a consistent pair.
    // Every access is atomic, so there is no data race (TSan-clean).
    //
    // Cache-line-isolated so a reader thread polling it never invalidates a
    // cache line the matching thread is actively writing (and vice versa).
    // The padding is what actually earns the isolation -- alignas alone only
    // fixes where this struct *starts*; without the padding, whatever member
    // follows it in the class could still land on the same 64-byte line.
    struct alignas(64) PublishedTouch {
        std::atomic<uint64_t> seq{0};
        std::atomic<Price> bid{kNoPrice};
        std::atomic<Price> ask{kNoPrice};
        char pad[64 - sizeof(std::atomic<uint64_t>) - 2 * sizeof(std::atomic<Price>)]{};
    };
    static_assert(sizeof(PublishedTouch) == 64, "PublishedTouch must fill exactly one cache line");

    Price       minPrice_;
    Price       maxPrice_;
    size_t      numLevels_;
    std::string symbol_;

    std::vector<PriceLevel> levels_;      // size numLevels_, index = price - minPrice_
    std::vector<uint64_t>   bidOccupied_; // 1 bit per level: does it have resting bids?
    std::vector<uint64_t>   askOccupied_; // 1 bit per level: does it have resting asks?

    std::vector<Node>    pool_;     // order arena; grows via push_back only, never shrinks
    std::vector<int32_t> idToSlot_; // OrderId -> pool slot, direct-indexed, -1 = none

    // Recycled pool slots: an intrusive LIFO stack threaded through
    // Node::next (free nodes have levelIndex == -1). Freeing a slot never
    // allocates, which is what keeps cancel/reduce/advanceToNextDay noexcept.
    int32_t freeHead_ = -1;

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

    // Exact best level per side, plus the number of occupied levels per side.
    // Invariant (checked as F6): best == kNoIndex iff count == 0 iff that
    // side's bitmap is all zero; otherwise best is exactly the extreme set
    // bit (highest for bids, lowest for asks) and count == its popcount.
    // Only pushBack and unlinkNode set or clear occupancy bits, and they
    // keep these four members in step, so every query is a pure read.
    static constexpr size_t kNoIndex = std::numeric_limits<size_t>::max();
    size_t bestBidIdx_ = kNoIndex;
    size_t bestAskIdx_ = kNoIndex;
    size_t bidLevelCount_ = 0;
    size_t askLevelCount_ = 0;

    // Last values written to published_ (owned by the matching thread), so
    // a call that leaves the touch unchanged does not touch its cache line.
    Price lastPubBid_ = kNoPrice;
    Price lastPubAsk_ = kNoPrice;

    PublishedTouch published_;

    std::vector<Trade> tradeScratch_; // reused across calls, see addLimitOrder doc

    ExecutionReport lastExecution_{};

    size_t index(Price p) const { return static_cast<size_t>(p - minPrice_); }

    static void setBit(std::vector<uint64_t>& bits, size_t idx);
    static void clearBit(std::vector<uint64_t>& bits, size_t idx);
    static bool testBit(const std::vector<uint64_t>& bits, size_t idx);

    std::optional<size_t> lowestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const;
    std::optional<size_t> highestSetBitFrom(const std::vector<uint64_t>& bits, size_t startIdx) const;

    std::optional<size_t> bestBidIndex() const noexcept {
        return bestBidIdx_ == kNoIndex ? std::nullopt : std::optional<size_t>(bestBidIdx_);
    }
    std::optional<size_t> bestAskIndex() const noexcept {
        return bestAskIdx_ == kNoIndex ? std::nullopt : std::optional<size_t>(bestAskIdx_);
    }

    // The next worse occupied level after idx on one side. Precondition: one
    // exists (the caller counted levels).
    size_t nextLevel(size_t idx, bool isBid) const {
        return isBid ? *highestSetBitFrom(bidOccupied_, idx - 1) : *lowestSetBitFrom(askOccupied_, idx + 1);
    }

    // Grows every buffer the coming submission could need -- the trade
    // scratch (one call cannot produce more fills than there are resting
    // orders), the pool (if the order may rest and no slot is free) and the
    // GoodForDay registry -- before the call changes anything. After this,
    // matching, resting and publishing cannot allocate, which is what gives
    // addLimitOrder/addMarketOrder the strong guarantee. The checks run on
    // every submission, so they are inline; growing is rare and out of line.
    void reserveForSubmission(bool mayRest, bool isGoodForDay) {
        if (tradeScratch_.capacity() < activeOrders_
            || (mayRest && freeHead_ == -1 && pool_.size() == pool_.capacity())
            || (isGoodForDay && goodForDayOrders_.size() == goodForDayOrders_.capacity())) [[unlikely]] {
            growForSubmission(mayRest, isGoodForDay);
        }
    }
    void growForSubmission(bool mayRest, bool isGoodForDay);

    int32_t allocNode(const Order& o);
    void    freeNode(int32_t slot) noexcept;
    void    pushBack(size_t levelIdx, int32_t slot, bool isBid) noexcept;
    void    unlinkNode(int32_t slot, bool isBid) noexcept;
    void    levelEmptied(size_t levelIdx, bool isBid) noexcept; // unlinkNode's slow path

    void matchBuy(Order& incoming);
    void matchSell(Order& incoming);
    void publishTouch() noexcept;

    bool canFullyFill(Side side, Price price, Quantity quantity) const;
    bool wouldCross(Side side, size_t levelIdx) const noexcept;
    void validateNewOrder(OrderId id, Quantity quantity, const char* where) const;
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace orderbook
