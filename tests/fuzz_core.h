#pragma once

// fuzz_core.h -- the engine of the differential harness (differential_test.cpp).
//
// Every operation is applied, in lockstep, to three implementations:
//
//   * OrderBook       the std::map reference engine
//   * FastOrderBook   the optimized engine
//   * Model           a deliberately naive, engine-independent oracle written
//                     here: two vectors of resting orders kept in priority
//                     order, matched by brute force, with overflow-checked
//                     (128-bit) liquidity sums. It shares no code with either
//                     engine, so it also catches bugs the two engines share.
//
// After every operation the harness compares, across all three: the result
// (trades including Trade::sequence, bool/count results, and the exception
// type), best bid/ask, spread, order count, current day, FastOrderBook's
// published touch (publishedTouch() and the single getters), L2 depth at a random depth and at SIZE_MAX (checked
// against exact sums), the full per-order L3 queues of both sides, findOrder()
// for every live id plus a few dead ones, and finally checkInvariants() on
// both engines (with the O(levels) full scan every 128 operations and at the
// end of each seed).
//
// Everything is driven by one 64-bit seed per run, through std::mt19937_64
// and plain modulo arithmetic (no std::*_distribution, whose output differs
// between standard libraries), so a failing seed replays identically on any
// compiler.

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fuzz {

using orderbook::BookLevel;
using orderbook::FastOrderBook;
using orderbook::Order;
using orderbook::OrderBook;
using orderbook::OrderId;
using orderbook::OrderType;
using orderbook::Price;
using orderbook::Quantity;
using orderbook::Sequence;
using orderbook::Side;
using orderbook::TimeInForce;
using orderbook::Trade;

inline constexpr Quantity kMaxQty = std::numeric_limits<Quantity>::max();
inline constexpr size_t   kAllLevels = std::numeric_limits<size_t>::max();

// The price domain both engines share. Prices outside it are only generated
// when the seed's ladder touches that edge of the domain, so "outside the
// ladder" and "outside the domain" coincide and both engines must reject
// them with std::out_of_range.
inline constexpr Price kDomainMax = orderbook::kMaxValidPrice;
inline constexpr Price kDomainMin = orderbook::kMinValidPrice;

// ---- small utilities ----------------------------------------------------------

inline uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

class Rng {
public:
    explicit Rng(uint64_t seed) : engine_(seed) {}
    uint64_t next() { return engine_(); }
    // Uniform in [0, n); n must be > 0. Modulo bias is irrelevant here.
    uint64_t below(uint64_t n) { return next() % n; }
    int pct() { return static_cast<int>(below(100)); }
    size_t index(size_t n) { return static_cast<size_t>(below(static_cast<uint64_t>(n))); }
    // Uniform in [lo, hi] (inclusive); hi - lo must fit comfortably in 63 bits.
    Price price(Price lo, Price hi) { return lo + static_cast<Price>(below(static_cast<uint64_t>(hi - lo) + 1)); }

private:
    std::mt19937_64 engine_;
};

// Exact non-negative 128-bit accumulator (portable; no __int128 on MSVC).
struct U128 {
    uint64_t hi = 0;
    uint64_t lo = 0;
    void add(uint64_t v) {
        const uint64_t sum = lo + v;
        if (sum < lo) ++hi;
        lo = sum;
    }
    bool atLeast(uint64_t v) const { return hi != 0 || lo >= v; }
    bool fits64() const { return hi == 0; }
};

struct Divergence : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#define FUZZ_REQUIRE(cond, msg)                                    \
    do {                                                           \
        if (!(cond)) {                                             \
            std::ostringstream fuzzRequireOss_;                    \
            fuzzRequireOss_ << msg;                                \
            throw ::fuzz::Divergence(fuzzRequireOss_.str());       \
        }                                                          \
    } while (0)

inline const char* sideName(Side s) { return s == Side::Buy ? "Buy" : "Sell"; }

inline const char* tifName(TimeInForce t) {
    switch (t) {
        case TimeInForce::GoodTillCancel: return "GTC";
        case TimeInForce::FillAndKill:    return "FAK";
        case TimeInForce::FillOrKill:     return "FOK";
        case TimeInForce::GoodForDay:     return "GFD";
    }
    return "?";
}

inline std::string optPrice(const std::optional<Price>& p) { return p ? std::to_string(*p) : std::string("none"); }

inline std::string describeOrder(const Order& o) {
    std::ostringstream s;
    s << "{id=" << o.id << " " << sideName(o.side) << " " << (o.type == OrderType::Limit ? "Limit" : "Market") << " "
      << tifName(o.tif) << " px=" << o.price << " qty=" << o.quantity << " seq=" << o.sequence << "}";
    return s.str();
}

inline std::string describeTrade(const Trade& t) {
    std::ostringstream s;
    s << "{resting=" << t.restingOrderId << " incoming=" << t.incomingOrderId << " px=" << t.price
      << " qty=" << t.quantity << " seq=" << t.sequence << "}";
    return s.str();
}

inline bool sameOrder(const Order& a, const Order& b) {
    return a.id == b.id && a.side == b.side && a.type == b.type && a.tif == b.tif && a.price == b.price
           && a.quantity == b.quantity && a.sequence == b.sequence;
}

inline bool sameTrade(const Trade& a, const Trade& b) {
    return a.restingOrderId == b.restingOrderId && a.incomingOrderId == b.incomingOrderId && a.price == b.price
           && a.quantity == b.quantity && a.sequence == b.sequence;
}

// ---- outcome of one submission ---------------------------------------------------

enum class Exc { None, InvalidArgument, OutOfRange, Overflow, Other };

inline const char* excName(Exc e) {
    switch (e) {
        case Exc::None:            return "none";
        case Exc::InvalidArgument: return "invalid_argument";
        case Exc::OutOfRange:      return "out_of_range";
        case Exc::Overflow:        return "overflow_error";
        case Exc::Other:           return "other exception";
    }
    return "?";
}

struct Outcome {
    Exc exc = Exc::None;
    std::string what;           // exception message, if any
    std::vector<Trade> trades;  // empty when an exception was thrown
};

template <typename Fn>
Outcome capture(Fn&& fn) {
    Outcome r;
    try {
        auto trades = fn();
        r.trades.assign(trades.begin(), trades.end());
    } catch (const std::invalid_argument& e) {
        r.exc = Exc::InvalidArgument;
        r.what = e.what();
    } catch (const std::out_of_range& e) {
        r.exc = Exc::OutOfRange;
        r.what = e.what();
    } catch (const std::overflow_error& e) {
        r.exc = Exc::Overflow;
        r.what = e.what();
    } catch (const std::exception& e) {
        r.exc = Exc::Other;
        r.what = e.what();
    }
    return r;
}

// ---- the oracle ---------------------------------------------------------------------

struct ModelOrder {
    Order    order;      // remaining quantity in order.quantity
    Quantity submitted;  // quantity the order arrived with
    Quantity filled;     // traded while resting or on arrival
    Quantity reduced;    // removed by reduceOrder
};

class Model {
public:
    // Applies a new order. Returns what a correct engine must return.
    // Rejections, in precedence order: price outside the shared domain
    // (out_of_range), zero quantity or resting id (invalid_argument), and a
    // GTC/GFD order whose own-side level total plus its quantity exceeds
    // 2^64-1 (overflow_error). None of them touches the book or the sequence.
    Outcome add(OrderId id, Side aggressor, bool isMarket, Price price, Quantity qty, TimeInForce tif) {
        Outcome r;
        lastFokRejected_ = false;
        if (!isMarket && (price < kDomainMin || price > kDomainMax)) {
            r.exc = Exc::OutOfRange;
            return r;
        }
        if (qty == 0 || live_.count(id) != 0) {
            r.exc = Exc::InvalidArgument;
            return r;
        }
        const bool mayRest = !isMarket && (tif == TimeInForce::GoodTillCancel || tif == TimeInForce::GoodForDay);
        if (mayRest) {
            U128 own = levelTotal(aggressor, price);
            own.add(qty);
            if (!own.fits64()) {
                r.exc = Exc::Overflow;
                return r;
            }
        }
        std::vector<ModelOrder>& opposite = aggressor == Side::Buy ? asks_ : bids_;
        auto crosses = [&](Price p) { return isMarket || (aggressor == Side::Buy ? p <= price : p >= price); };

        if (!isMarket && tif == TimeInForce::FillOrKill) {
            U128 available;
            for (const ModelOrder& mo : opposite) {
                if (!crosses(mo.order.price)) break;
                available.add(mo.order.quantity);
            }
            if (!available.atLeast(qty)) {
                lastFokRejected_ = true;
                return r; // accepted, but kills without touching the book or the sequence
            }
        }

        const Sequence orderSequence = ++sequence_;
        Quantity remaining = qty;
        size_t consumed = 0;
        while (remaining > 0 && consumed < opposite.size() && crosses(opposite[consumed].order.price)) {
            ModelOrder& resting = opposite[consumed];
            const Quantity traded = std::min(remaining, resting.order.quantity);
            r.trades.push_back(Trade{resting.order.id, id, resting.order.price, traded, ++sequence_});
            remaining -= traded;
            resting.order.quantity -= traded;
            resting.filled += traded;
            if (resting.order.quantity == 0) {
                live_.erase(resting.order.id);
                ++consumed;
            }
        }
        opposite.erase(opposite.begin(), opposite.begin() + static_cast<std::ptrdiff_t>(consumed));

        if (mayRest && remaining > 0) {
            std::vector<ModelOrder>& own = aggressor == Side::Buy ? bids_ : asks_;
            // New order has the highest sequence: it goes after every order at
            // an equal or better price.
            auto pos = std::partition_point(own.begin(), own.end(), [&](const ModelOrder& mo) {
                return aggressor == Side::Buy ? mo.order.price >= price : mo.order.price <= price;
            });
            own.insert(pos, ModelOrder{Order{id, aggressor, OrderType::Limit, tif, price, remaining, orderSequence}, qty,
                                       qty - remaining, 0});
            live_[id] = aggressor;
        }
        return r;
    }

    bool cancel(OrderId id) {
        auto it = live_.find(id);
        if (it == live_.end()) return false;
        std::vector<ModelOrder>& v = it->second == Side::Buy ? bids_ : asks_;
        v.erase(locate(v, id));
        live_.erase(it);
        return true;
    }

    bool reduce(OrderId id, Quantity newQuantity) {
        auto it = live_.find(id);
        if (it == live_.end()) return false;
        std::vector<ModelOrder>& v = it->second == Side::Buy ? bids_ : asks_;
        ModelOrder& mo = *locate(v, id);
        if (newQuantity == 0 || newQuantity >= mo.order.quantity) return false;
        mo.reduced += mo.order.quantity - newQuantity;
        mo.order.quantity = newQuantity;
        return true;
    }

    size_t advanceDay() {
        size_t pruned = 0;
        for (std::vector<ModelOrder>* v : {&bids_, &asks_}) {
            auto keep = std::stable_partition(v->begin(), v->end(), [](const ModelOrder& mo) {
                return mo.order.tif != TimeInForce::GoodForDay;
            });
            for (auto it = keep; it != v->end(); ++it) live_.erase(it->order.id);
            pruned += static_cast<size_t>(v->end() - keep);
            v->erase(keep, v->end());
        }
        ++day_;
        return pruned;
    }

    const ModelOrder* find(OrderId id) const {
        auto it = live_.find(id);
        if (it == live_.end()) return nullptr;
        const std::vector<ModelOrder>& v = it->second == Side::Buy ? bids_ : asks_;
        for (const ModelOrder& mo : v) {
            if (mo.order.id == id) return &mo;
        }
        return nullptr;
    }

    // Resting orders of one side in matching order (best price, then FIFO).
    const std::vector<ModelOrder>& side(Side s) const { return s == Side::Buy ? bids_ : asks_; }

    size_t count() const { return bids_.size() + asks_.size(); }
    const ModelOrder& at(size_t i) const { return i < bids_.size() ? bids_[i] : asks_[i - bids_.size()]; }
    size_t day() const { return day_; }
    bool lastFokRejected() const { return lastFokRejected_; }

    std::optional<Price> bestBid() const {
        if (bids_.empty()) return std::nullopt;
        return bids_.front().order.price;
    }
    std::optional<Price> bestAsk() const {
        if (asks_.empty()) return std::nullopt;
        return asks_.front().order.price;
    }

    // Exact total of one side's level at `price` (0 if empty).
    U128 levelTotal(Side s, Price price) const {
        U128 total;
        for (const ModelOrder& mo : side(s)) {
            if (mo.order.price == price) total.add(mo.order.quantity);
        }
        return total;
    }

    struct Level {
        Price  price;
        U128   total;
        size_t orders;
    };
    std::vector<Level> levels(Side s, size_t depth) const {
        std::vector<Level> out;
        for (const ModelOrder& mo : side(s)) {
            if (out.empty() || out.back().price != mo.order.price) {
                if (out.size() == depth) break;
                out.push_back(Level{mo.order.price, U128{}, 0});
            }
            out.back().total.add(mo.order.quantity);
            ++out.back().orders;
        }
        return out;
    }

    // The model's own sanity: conservation per order, priority order, and an
    // uncrossed book.
    void selfCheck() const {
        for (Side s : {Side::Buy, Side::Sell}) {
            const std::vector<ModelOrder>& v = side(s);
            for (size_t i = 0; i < v.size(); ++i) {
                const ModelOrder& mo = v[i];
                FUZZ_REQUIRE(mo.order.quantity > 0 && mo.order.quantity == mo.submitted - mo.filled - mo.reduced,
                             "oracle: conservation broken for " << describeOrder(mo.order));
                if (i > 0) {
                    const Order& prev = v[i - 1].order;
                    const bool better = s == Side::Buy ? prev.price > mo.order.price : prev.price < mo.order.price;
                    FUZZ_REQUIRE(better || (prev.price == mo.order.price && prev.sequence < mo.order.sequence),
                                 "oracle: priority order broken at " << describeOrder(mo.order));
                }
            }
        }
        FUZZ_REQUIRE(live_.size() == count(), "oracle: id index out of sync");
        FUZZ_REQUIRE(!bestBid() || !bestAsk() || *bestBid() < *bestAsk(),
                     "oracle: crossed book " << *bestBid() << " >= " << *bestAsk());
    }

private:
    static std::vector<ModelOrder>::iterator locate(std::vector<ModelOrder>& v, OrderId id) {
        return std::find_if(v.begin(), v.end(), [&](const ModelOrder& mo) { return mo.order.id == id; });
    }

    std::vector<ModelOrder> bids_; // best (highest) price first, FIFO within a price
    std::vector<ModelOrder> asks_; // best (lowest) price first, FIFO within a price
    std::unordered_map<OrderId, Side> live_;
    Sequence sequence_ = 0;
    size_t day_ = 0;
    bool lastFokRejected_ = false;
};

// ---- workload profiles ---------------------------------------------------------

struct Profile {
    const char* name;
    const char* about;
    Price    lo, hi;          // ladder [lo, hi) before the per-seed base offset
    Price    altHi;           // if non-zero, half of the seeds use [lo, altHi) instead
    int      cancelPct, reducePct, dayPct, marketPct;
    Quantity qmax;
    int      edgePct;         // % of limit prices drawn from ladder edges / word boundaries
    bool     narrowBand;      // prices within +/-5 ticks of a random-walk mid
    bool     passive;         // buys below / sells above mid: the book grows deep
    bool     edgeBases;       // also use bases that put the ladder at the domain edges
    int      buyPct;          // % of new orders that buy (50 = balanced; high => the ask side is often empty)
    int      hugeQtyPct;      // % of new orders with a quantity near UINT64_MAX / 2
    size_t   poolReserve;     // FastOrderBook expectedOrders (small => the pool grows)
    int      defaultSeeds, defaultOps;
    int      seedDivisor;     // with --seeds N this profile runs ceil(N / seedDivisor) seeds
};

inline const std::vector<Profile>& profiles() {
    static const std::vector<Profile> all = {
        // name        about                                                  lo     hi        altHi       canc red day mkt qmax                edge  narrow passive edgeB buy huge pool  seeds  ops  div
        {"wide",       "uniform prices over a 20,000-tick ladder (v1 mix)",   0,     20000,    0,          3,   3,  1, 10, 50,                 0,    false, false,  false, 50, 0,   512,  250,  1500, 1},
        {"narrow",     "+/-5 ticks around a random-walk mid: deep queues",    0,     20000,    0,          6,   6,  1, 10, 50,                 0,    true,  false,  false, 50, 0,   512,  150,  2000, 1},
        {"edge",       "130 levels; 60% of prices on edges / word bounds",   -64,    66,       0,          6,   6,  1, 10, 50,                 60,   false, false,  true,  50, 0,   512,  200,  1500, 1},
        {"tiny",       "2-level ladder [7,9)",                                7,     9,        0,          8,   8,  2, 10, 20,                 0,    false, false,  false, 50, 0,   512,  200,  1000, 1},
        {"churn",      "256 levels, 20% cancels and 15% reduces",             0,     256,      0,          20,  15, 1, 10, 50,                 0,    false, false,  false, 50, 0,   256,  200,  1500, 1},
        {"deep",       "passive book of thousands of orders; pool grows",     0,     4096,     0,          4,   4,  0, 2,  50,                 0,    false, true,   false, 50, 0,   64,   2,    8000, 50},
        {"bigqty",     "10 levels, quantities up to 2^62, 1% near 2^63",      0,     10,       0,          5,   5,  1, 10, Quantity{1} << 62,  0,    false, false,  false, 50, 1,   512,  150,  1000, 1},
        {"wideladder", "1e6 / 1e7-tick ladders, mostly one-sided (85% buys)", 0,     1000000,  10000000,   3,   3,  1, 10, 50,                 0,    false, false,  false, 85, 0,   512,  2,    600,  100},
    };
    return all;
}

inline const Profile* findProfile(const std::string& name) {
    for (const Profile& p : profiles()) {
        if (name == p.name) return &p;
    }
    return nullptr;
}

// ---- operations and the generator ------------------------------------------------

enum class OpKind { Limit, Market, Cancel, Reduce, AdvanceDay };

struct Op {
    OpKind      kind = OpKind::AdvanceDay;
    Side        side = Side::Buy;
    OrderId     id = 0;
    Price       price = 0;
    Quantity    qty = 0;
    TimeInForce tif = TimeInForce::GoodTillCancel;
};

inline std::string describe(const Op& op) {
    std::ostringstream s;
    switch (op.kind) {
        case OpKind::Limit:
            s << "Limit" << sideName(op.side) << " id=" << op.id << " px=" << op.price << " qty=" << op.qty
              << " tif=" << tifName(op.tif);
            break;
        case OpKind::Market:
            s << "Market" << sideName(op.side) << " id=" << op.id << " qty=" << op.qty;
            break;
        case OpKind::Cancel:     s << "Cancel id=" << op.id; break;
        case OpKind::Reduce:     s << "Reduce id=" << op.id << " newQty=" << op.qty; break;
        case OpKind::AdvanceDay: s << "AdvanceDay"; break;
    }
    return s.str();
}

// The ladder chosen for one seed.
struct Ladder {
    Price lo, hi; // FastOrderBook range [lo, hi)
    Price base;   // offset added to the profile's ladder
};

inline Ladder chooseLadder(Rng& rng, const Profile& p) {
    const Price hi = (p.altHi != 0 && (rng.next() & 1) != 0) ? p.altHi : p.hi;
    Price base = 0;
    const int r = rng.pct();
    if (r < 30) {
        base = 0;
    } else if (r < 50) {
        base = rng.price(1, 1'000'000'000);
    } else if (r < 70) {
        base = -rng.price(1, 1'000'000'000);
    } else if (r < 85) {
        base = kDomainMin - p.lo; // lowest price == bottom of the domain
    } else {
        base = kDomainMax + 1 - hi; // highest price == top of the domain
    }
    if (p.edgeBases && rng.pct() < 20) {
        base = (rng.next() & 1) != 0 ? kDomainMin : kDomainMax - 1000;
        if (base + p.lo < kDomainMin) base = kDomainMin - p.lo;
    }
    return Ladder{base + p.lo, base + hi, base};
}

class Generator {
public:
    Generator(Rng& rng, const Profile& p, const Ladder& ladder, size_t maxOrderId)
        : rng_(rng), p_(p), lo_(ladder.lo), hi_(ladder.hi), maxOrderId_(maxOrderId) {
        mid_ = (hi_ - lo_) / 2;
    }

    Op next(const Model& m) {
        int r = rng_.pct();
        if (r < p_.cancelPct + p_.reducePct) {
            Op op;
            op.id = pickTarget(m);
            if (r < p_.cancelPct) {
                op.kind = OpKind::Cancel;
                return op;
            }
            op.kind = OpKind::Reduce;
            if (const ModelOrder* mo = m.find(op.id)) {
                // [0, qty]: covers the reject-0, reject-equal and valid cases
                op.qty = mo->order.quantity == kMaxQty ? rng_.next() : rng_.below(mo->order.quantity + 1);
            } else {
                op.qty = rng_.below(p_.qmax + 1);
            }
            return op;
        }
        r -= p_.cancelPct + p_.reducePct;
        if (r < p_.dayPct) return Op{};
        r -= p_.dayPct;

        Op op;
        op.side = p_.buyPct == 50 ? ((rng_.next() & 1) != 0 ? Side::Buy : Side::Sell)
                                  : (rng_.pct() < p_.buyPct ? Side::Buy : Side::Sell);
        op.id = nextId_++;
        op.qty = quantity();
        if (p_.hugeQtyPct > 0 && rng_.pct() < p_.hugeQtyPct) {
            op.qty = kMaxQty / 2 - 500 + rng_.below(1001); // two of these can overflow a level
        }
        if (r < p_.marketPct) {
            op.kind = OpKind::Market;
            op.tif = TimeInForce::FillAndKill;
        } else {
            op.kind = OpKind::Limit;
            const int t = rng_.pct();
            op.tif = t < 50 ? TimeInForce::GoodTillCancel
                     : t < 65 ? TimeInForce::FillAndKill
                     : t < 80 ? TimeInForce::FillOrKill
                              : TimeInForce::GoodForDay;
            if (p_.passive && t < 80 && rng_.pct() < 70) op.tif = TimeInForce::GoodTillCancel;
            op.price = price(op.side);
        }

        // adversarial modifiers
        if (rng_.pct() < 3) op.qty = p_.qmax > kMaxQty / 20 ? kMaxQty : p_.qmax * 20; // sweep
        if (rng_.pct() < 6 && !issued_.empty()) {
            op.id = issued_[rng_.index(issued_.size())]; // reuse: rejected if still resting
        } else if (rng_.below(200) == 0) {
            op.id = static_cast<OrderId>(maxOrderId_ - 1); // the highest id FastOrderBook accepts
        }
        if (rng_.pct() < 1) op.qty = 0; // always rejected

        issued_.push_back(op.id);
        return op;
    }

    // A few ids that are not resting right now (for findOrder probes).
    OrderId deadId(const Model& m) {
        for (int attempt = 0; attempt < 4 && !issued_.empty(); ++attempt) {
            const OrderId id = issued_[rng_.index(issued_.size())];
            if (m.find(id) == nullptr) return id;
        }
        return unknownId();
    }

private:
    Quantity quantity() { return 1 + rng_.below(p_.qmax); }

    Price price(Side side) {
        const Price n = hi_ - lo_;
        // When the ladder touches an edge of the price domain, 1% of prices
        // fall just (or far) outside it: both engines must reject them.
        if ((lo_ == kDomainMin || hi_ == kDomainMax + 1) && rng_.below(100) == 0) {
            const bool low = lo_ == kDomainMin && (hi_ != kDomainMax + 1 || (rng_.next() & 1) != 0);
            switch (rng_.below(3)) {
                case 0:  return low ? kDomainMin - 1 : kDomainMax + 1;
                case 1:  return low ? std::numeric_limits<Price>::min() : std::numeric_limits<Price>::max();
                default: return low ? kDomainMin - 1 - static_cast<Price>(rng_.below(1'000'000))
                                    : kDomainMax + 1 + static_cast<Price>(rng_.below(1'000'000));
            }
        }
        if (p_.edgePct > 0 && rng_.pct() < p_.edgePct) {
            const Price candidates[] = {0, 1, 62, 63, 64, 65, 126, 127, 128, n - 2, n - 1};
            for (;;) {
                const Price off = candidates[rng_.index(sizeof(candidates) / sizeof(candidates[0]))];
                if (off >= 0 && off < n) return lo_ + off;
            }
        }
        if (p_.narrowBand) {
            mid_ += static_cast<Price>(rng_.below(3)) - 1;
            mid_ = std::clamp<Price>(mid_, 5, n - 6);
            return lo_ + mid_ + static_cast<Price>(rng_.below(11)) - 5;
        }
        if (p_.passive) {
            const Price mid = n / 2;
            return side == Side::Buy ? rng_.price(lo_, lo_ + mid + 1) : rng_.price(lo_ + mid - 1, hi_ - 1);
        }
        return rng_.price(lo_, hi_ - 1);
    }

    OrderId unknownId() {
        switch (rng_.below(5)) {
            case 0:  return nextId_ + 3;                              // not issued yet
            case 1:  return 0;                                        // never issued
            case 2:  return static_cast<OrderId>(maxOrderId_);        // FastOrderBook's first invalid id
            case 3:  return static_cast<OrderId>(maxOrderId_) + rng_.below(1'000'000);
            default: return std::numeric_limits<OrderId>::max();
        }
    }

    OrderId pickTarget(const Model& m) {
        const int r = rng_.pct();
        if (r < 80 && m.count() > 0) return m.at(rng_.index(m.count())).order.id;
        if (r < 85 || issued_.empty()) return unknownId();
        return issued_[rng_.index(issued_.size())]; // usually filled/canceled by now
    }

    Rng& rng_;
    const Profile& p_;
    Price lo_, hi_;
    size_t maxOrderId_;
    Price mid_;
    OrderId nextId_ = 1;
    std::vector<OrderId> issued_;
};

// ---- the lockstep runner ---------------------------------------------------------

struct RunConfig {
    int  ops = 1000;
    bool fullScanEveryOp = false;
    bool verbose = false;
};

struct Stats {
    long long seeds = 0, ops = 0, trades = 0, rejects = 0, fokKills = 0, overflowRejects = 0, domainRejects = 0;
    size_t maxResting = 0, maxQueue = 0;
};

inline void compareTrades(const std::vector<Trade>& expected, const std::vector<Trade>& actual, const char* engine) {
    FUZZ_REQUIRE(expected.size() == actual.size(),
                 engine << " produced " << actual.size() << " trades, oracle expects " << expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        FUZZ_REQUIRE(sameTrade(expected[i], actual[i]), engine << " trade " << i << " is " << describeTrade(actual[i])
                                                               << ", oracle expects " << describeTrade(expected[i]));
    }
}

inline void compareLevels(const std::vector<BookLevel>& got, const std::vector<Model::Level>& expected, const char* engine,
                   Side side, size_t depth) {
    const char* sname = side == Side::Buy ? "bid" : "ask";
    FUZZ_REQUIRE(got.size() == expected.size(), engine << " " << sname << "Levels(" << depth << ") has " << got.size()
                                                       << " levels, oracle expects " << expected.size());
    for (size_t i = 0; i < got.size(); ++i) {
        const Model::Level& e = expected[i];
        FUZZ_REQUIRE(e.total.fits64(), "oracle: level total at " << e.price << " exceeds 2^64-1");
        FUZZ_REQUIRE(got[i].price == e.price && got[i].totalQuantity == e.total.lo && got[i].orderCount == e.orders,
                     engine << " " << sname << " level " << i << " is {px=" << got[i].price
                            << " qty=" << got[i].totalQuantity << " n=" << got[i].orderCount << "}, oracle expects {px="
                            << e.price << " qty=" << e.total.lo << " n=" << e.orders << "}");
    }
}

template <typename Engine>
void compareL3(const Engine& book, const Model& model, const char* engine) {
    for (Side side : {Side::Buy, Side::Sell}) {
        std::vector<Order> got;
        book.forEachOrder(side, [&](const Order& o) { got.push_back(o); });
        const std::vector<ModelOrder>& expected = model.side(side);
        const size_t n = std::min(got.size(), expected.size());
        for (size_t i = 0; i < n; ++i) {
            FUZZ_REQUIRE(sameOrder(got[i], expected[i].order), engine << " L3 " << sideName(side) << " position " << i
                                                                     << " is " << describeOrder(got[i])
                                                                     << ", oracle expects "
                                                                     << describeOrder(expected[i].order));
        }
        FUZZ_REQUIRE(got.size() == expected.size(), engine << " L3 " << sideName(side) << " side has " << got.size()
                                                           << " orders, oracle expects " << expected.size());
    }
}

template <typename Engine>
void checkEngineInvariants(const Engine& book, bool full, const char* engine) {
    try {
        book.checkInvariants(full);
    } catch (const std::logic_error& e) {
        FUZZ_REQUIRE(false, engine << " invariant violated: " << e.what());
    }
}

inline void compareState(const OrderBook& ref, const FastOrderBook& fast, const Model& model, Rng& rng,
                         Generator& gen, bool fullScan, Stats& st) {
    model.selfCheck();

    FUZZ_REQUIRE(ref.orderCount() == model.count() && fast.orderCount() == model.count(),
                 "orderCount OrderBook=" << ref.orderCount() << " FastOrderBook=" << fast.orderCount()
                                         << " oracle=" << model.count());
    FUZZ_REQUIRE(ref.currentDay() == model.day() && fast.currentDay() == model.day(),
                 "currentDay OrderBook=" << ref.currentDay() << " FastOrderBook=" << fast.currentDay()
                                         << " oracle=" << model.day());

    const auto bb = model.bestBid();
    const auto ba = model.bestAsk();
    FUZZ_REQUIRE(ref.bestBid() == bb && fast.bestBid() == bb,
                 "bestBid OrderBook=" << optPrice(ref.bestBid()) << " FastOrderBook=" << optPrice(fast.bestBid())
                                      << " oracle=" << optPrice(bb));
    FUZZ_REQUIRE(ref.bestAsk() == ba && fast.bestAsk() == ba,
                 "bestAsk OrderBook=" << optPrice(ref.bestAsk()) << " FastOrderBook=" << optPrice(fast.bestAsk())
                                      << " oracle=" << optPrice(ba));
    const std::optional<Price> spread = (bb && ba) ? std::optional<Price>(*ba - *bb) : std::nullopt;
    FUZZ_REQUIRE(ref.spread() == spread && fast.spread() == spread,
                 "spread OrderBook=" << optPrice(ref.spread()) << " FastOrderBook=" << optPrice(fast.spread())
                                     << " oracle=" << optPrice(spread));
    const Price pubBid = bb ? *bb : FastOrderBook::kNoPrice;
    const Price pubAsk = ba ? *ba : FastOrderBook::kNoPrice;
    const FastOrderBook::Touch touch = fast.publishedTouch();
    FUZZ_REQUIRE(touch.bid == pubBid && touch.ask == pubAsk && fast.publishedBestBid() == pubBid
                     && fast.publishedBestAsk() == pubAsk,
                 "published touch " << touch.bid << "/" << touch.ask << " (getters " << fast.publishedBestBid() << "/"
                                    << fast.publishedBestAsk() << "), expected " << pubBid << "/" << pubAsk);

    // L2 at a random depth in [0, 12] and at SIZE_MAX, against exact sums.
    for (size_t depth : {static_cast<size_t>(rng.below(13)), kAllLevels}) {
        const auto eb = model.levels(Side::Buy, depth);
        const auto ea = model.levels(Side::Sell, depth);
        compareLevels(ref.bidLevels(depth), eb, "OrderBook", Side::Buy, depth);
        compareLevels(ref.askLevels(depth), ea, "OrderBook", Side::Sell, depth);
        compareLevels(fast.bidLevels(depth), eb, "FastOrderBook", Side::Buy, depth);
        compareLevels(fast.askLevels(depth), ea, "FastOrderBook", Side::Sell, depth);
        if (depth == kAllLevels) {
            for (const auto& lvl : eb) st.maxQueue = std::max(st.maxQueue, lvl.orders);
            for (const auto& lvl : ea) st.maxQueue = std::max(st.maxQueue, lvl.orders);
        }
    }

    // Full L3 queues, then findOrder for every live id and a few dead ones.
    compareL3(ref, model, "OrderBook");
    compareL3(fast, model, "FastOrderBook");
    for (size_t i = 0; i < model.count(); ++i) {
        const Order& expected = model.at(i).order;
        const auto r = ref.findOrder(expected.id);
        const auto f = fast.findOrder(expected.id);
        FUZZ_REQUIRE(r && sameOrder(*r, expected), "OrderBook findOrder(" << expected.id << ") = "
                                                                          << (r ? describeOrder(*r) : "nullopt")
                                                                          << ", oracle expects " << describeOrder(expected));
        FUZZ_REQUIRE(f && sameOrder(*f, expected), "FastOrderBook findOrder(" << expected.id << ") = "
                                                                              << (f ? describeOrder(*f) : "nullopt")
                                                                              << ", oracle expects "
                                                                              << describeOrder(expected));
    }
    for (int k = 0; k < 3; ++k) {
        const OrderId id = gen.deadId(model);
        FUZZ_REQUIRE(model.find(id) != nullptr || (!ref.findOrder(id) && !fast.findOrder(id)),
                     "findOrder(" << id << ") of a dead id returned an order");
    }

    checkEngineInvariants(ref, fullScan, "OrderBook");
    checkEngineInvariants(fast, fullScan, "FastOrderBook");

    st.maxResting = std::max(st.maxResting, model.count());
}

// Runs one seed. Throws Divergence (message without the seed/op prefix,
// which the caller adds) on the first mismatch.
inline void runSeed(uint64_t seed, const Profile& p, const RunConfig& cfg, Stats& st, int& failedOp, Op& failedWith) {
    Rng rng(seed);
    const Ladder ladder = chooseLadder(rng, p);
    const size_t maxOrderId = static_cast<size_t>(cfg.ops) + 64;

    OrderBook ref("REF");
    FastOrderBook fast("FAST", ladder.lo, ladder.hi, p.poolReserve, maxOrderId);
    Model model;
    Generator gen(rng, p, ladder, maxOrderId);

    if (cfg.verbose) {
        std::cerr << "seed " << seed << " profile " << p.name << ": ladder [" << ladder.lo << ", " << ladder.hi
                  << ") maxOrderId " << maxOrderId << "\n";
    }

    for (int i = 0; i < cfg.ops; ++i) {
        const Op op = gen.next(model);
        failedOp = i;
        failedWith = op;
        if (cfg.verbose) std::cerr << "  #" << i << " " << describe(op) << "\n";

        switch (op.kind) {
            case OpKind::Limit:
            case OpKind::Market: {
                const bool market = op.kind == OpKind::Market;
                Outcome r = capture([&] {
                    return market ? ref.addMarketOrder(op.id, op.side, op.qty)
                                  : ref.addLimitOrder(op.id, op.side, op.price, op.qty, op.tif);
                });
                Outcome f = capture([&] {
                    return market ? fast.addMarketOrder(op.id, op.side, op.qty)
                                  : fast.addLimitOrder(op.id, op.side, op.price, op.qty, op.tif);
                });
                Outcome e = model.add(op.id, op.side, market, op.price, op.qty, op.tif);
                FUZZ_REQUIRE(r.exc == e.exc, "OrderBook threw " << excName(r.exc)
                                                                << (r.what.empty() ? "" : " (" + r.what + ")")
                                                                << ", oracle expects " << excName(e.exc));
                FUZZ_REQUIRE(f.exc == e.exc, "FastOrderBook threw " << excName(f.exc)
                                                                    << (f.what.empty() ? "" : " (" + f.what + ")")
                                                                    << ", oracle expects " << excName(e.exc));
                compareTrades(e.trades, r.trades, "OrderBook");
                compareTrades(e.trades, f.trades, "FastOrderBook");
                if (e.exc != Exc::None) ++st.rejects;
                if (e.exc == Exc::Overflow) ++st.overflowRejects;
                if (e.exc == Exc::OutOfRange) ++st.domainRejects;
                if (model.lastFokRejected()) ++st.fokKills;
                st.trades += static_cast<long long>(e.trades.size());
                break;
            }
            case OpKind::Cancel: {
                const bool r = ref.cancelOrder(op.id);
                const bool f = fast.cancelOrder(op.id);
                const bool e = model.cancel(op.id);
                FUZZ_REQUIRE(r == e && f == e,
                             "cancelOrder OrderBook=" << r << " FastOrderBook=" << f << " oracle=" << e);
                break;
            }
            case OpKind::Reduce: {
                const bool r = ref.reduceOrder(op.id, op.qty);
                const bool f = fast.reduceOrder(op.id, op.qty);
                const bool e = model.reduce(op.id, op.qty);
                FUZZ_REQUIRE(r == e && f == e,
                             "reduceOrder OrderBook=" << r << " FastOrderBook=" << f << " oracle=" << e);
                break;
            }
            case OpKind::AdvanceDay: {
                const size_t r = ref.advanceToNextDay();
                const size_t f = fast.advanceToNextDay();
                const size_t e = model.advanceDay();
                FUZZ_REQUIRE(r == e && f == e,
                             "advanceToNextDay pruned OrderBook=" << r << " FastOrderBook=" << f << " oracle=" << e);
                break;
            }
        }

        const bool fullScan = cfg.fullScanEveryOp || (i % 128) == 127 || i == cfg.ops - 1;
        compareState(ref, fast, model, rng, gen, fullScan, st);
        ++st.ops;
    }
    ++st.seeds;
}

} // namespace fuzz
