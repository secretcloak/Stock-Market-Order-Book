// alloc_failure_test -- exception safety and allocation behaviour of both
// engines, driven by a replaced global operator new.
//
// The replacement counts every allocation and can be armed to throw
// std::bad_alloc on the Nth one. Each scripted scenario is run with N = 1, 2,
// 3, ... (a fresh book each time) until the call no longer reaches the Nth
// allocation, so every allocation the call makes is made to fail once. After
// every injected failure:
//   * checkInvariants(true) passes and orderCount() matches the orders that
//     forEachOrder visits;
//   * FastOrderBook's publishedTouch() matches bestBid/bestAsk;
//   * lastExecution() is unchanged (both engines: it is only set once a call
//     can no longer fail);
//   * FastOrderBook only (strong guarantee): the per-order view, orderCount,
//     the published touch and the sequence of the next trade are exactly what
//     they were before the call;
//   * every remaining order can still be canceled.
// OrderBook only promises the basic guarantee (consistent, trades of the
// failed call lost), so it gets the consistency checks only.
//
// The scenarios cover addLimitOrder (post-only included), addMarketOrder and
// modifyOrder (in place, losing priority, crossing, fully filled, post-only
// rejected, GoodForDay registry growth).
//
// It also checks that cancel/reduce/advanceToNextDay and an in-place
// modifyOrder never allocate, that the
// FastOrderBook constructor rejects bad ladders before allocating anything,
// and that bidLevels/askLevels allocate exactly what they return.

#include "orderbook/engine.h"
#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>
#endif

// ---- the counting / failing allocator ---------------------------------------

namespace alloc {

std::size_t count = 0;      // allocations since the last reset()
std::size_t bigCount = 0;   // of those, larger than 1 KB
std::size_t atLeast = 0;    // of those, at least `atLeastSize` bytes
std::size_t atLeastSize = 0;
std::size_t lastSize = 0;
std::size_t injectable = 0; // of those, the ones a failure may be injected into
std::size_t failAt = 0;     // 0 = disarmed; otherwise throw on injectable allocation number failAt
bool fired = false;

// MSVC's checked-iterator debug mode allocates a "container proxy" inside
// container constructors that are declared noexcept (std::vector's default and
// move constructors, for example). A bad_alloc there ends in std::terminate
// inside the standard library, whatever the engine does, so failures are not
// injected into allocations of that size. Every other allocation still fails
// once, and every other configuration injects into all of them.
#if defined(_MSC_VER) && defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
constexpr bool canFail(std::size_t n) { return n != sizeof(std::_Container_proxy); }
#else
constexpr bool canFail(std::size_t) { return true; }
#endif

void reset() {
    injectable = count = bigCount = atLeast = lastSize = 0;
    fired = false;
}
void arm(std::size_t n) {
    reset();
    failAt = n;
}
void disarm() { failAt = 0; }

void* allocate(std::size_t n) {
    ++count;
    if (n > 1024) ++bigCount;
    if (atLeastSize != 0 && n >= atLeastSize) ++atLeast;
    lastSize = n;
    if (canFail(n)) ++injectable;
    if (failAt != 0 && canFail(n) && injectable == failAt) {
        fired = true;
        throw std::bad_alloc();
    }
    void* p = std::malloc(n == 0 ? 1 : n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

} // namespace alloc

void* operator new(std::size_t n) { return alloc::allocate(n); }
void* operator new[](std::size_t n) { return alloc::allocate(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return alloc::allocate(n);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return alloc::allocate(n);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

// ---- test plumbing ------------------------------------------------------------

using namespace orderbook;

namespace {

int failures = 0;
int checks = 0;
const char* context = "";

#define CHECK(cond)                                                                                     \
    do {                                                                                                \
        ++checks;                                                                                       \
        if (!(cond)) {                                                                                  \
            alloc::disarm();                                                                            \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK(" << #cond << ") failed [" << context  \
                      << "]\n";                                                                         \
            ++failures;                                                                                 \
        }                                                                                               \
    } while (0)

// MSVC's checked-iterator debug mode allocates a small "container proxy" for
// every std::vector / std::string it constructs; exact allocation counts are
// only meaningful without it.
#if defined(_MSC_VER) && defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
constexpr bool kExactCounts = false;
#else
constexpr bool kExactCounts = true;
#endif

// The ORDERBOOK_CHECK_INVARIANTS hook runs checkInvariants() -- which
// allocates -- inside every mutating call.
#ifdef ORDERBOOK_CHECK_INVARIANTS
constexpr bool kHookAllocates = true;
#else
constexpr bool kHookAllocates = false;
#endif

// Either engine's trade range (std::vector or std::span) as a vector.
template <TradeRange Range>
std::vector<Trade> toVec(const Range& trades) {
    return {trades.begin(), trades.end()};
}

constexpr OrderId kProbeId = 190;
constexpr size_t kMaxOrderId = 200;

template <OrderEngine Engine> Engine makeEngine();
template <> OrderBook makeEngine<OrderBook>() { return OrderBook("A"); }
// A tiny pool reservation, so resting orders make the pool grow.
template <> FastOrderBook makeEngine<FastOrderBook>() { return FastOrderBook("A", 0, 1000, 4, kMaxOrderId); }

template <typename Engine> constexpr bool kStrong = false;
template <> constexpr bool kStrong<FastOrderBook> = true;

struct Snapshot {
    std::vector<Order> orders;
    size_t count = 0;
    std::optional<Price> bid, ask;
    FastOrderBook::Touch touch{FastOrderBook::kNoPrice, FastOrderBook::kNoPrice};
    ExecutionReport report{};
};

bool sameOrders(const std::vector<Order>& a, const std::vector<Order>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].side != b[i].side || a[i].type != b[i].type || a[i].tif != b[i].tif
            || a[i].postOnly != b[i].postOnly || a[i].price != b[i].price || a[i].quantity != b[i].quantity
            || a[i].sequence != b[i].sequence) {
            return false;
        }
    }
    return true;
}

bool sameTrades(const std::vector<Trade>& a, const std::vector<Trade>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].restingOrderId != b[i].restingOrderId || a[i].incomingOrderId != b[i].incomingOrderId
            || a[i].price != b[i].price || a[i].quantity != b[i].quantity || a[i].sequence != b[i].sequence) {
            return false;
        }
    }
    return true;
}

template <OrderEngine Engine>
Snapshot snapshot(const Engine& b) {
    Snapshot s;
    b.forEachOrder(Side::Buy, [&](const Order& o) { s.orders.push_back(o); });
    b.forEachOrder(Side::Sell, [&](const Order& o) { s.orders.push_back(o); });
    s.count = b.orderCount();
    s.bid = b.bestBid();
    s.ask = b.bestAsk();
    if constexpr (std::is_same_v<Engine, FastOrderBook>) s.touch = b.publishedTouch();
    s.report = b.lastExecution();
    return s;
}

template <OrderEngine Engine>
bool invariantsHold(const Engine& b) {
    try {
        b.checkInvariants(true);
        return true;
    } catch (const std::logic_error& e) {
        std::cerr << "  invariant violated: " << e.what() << "\n";
        return false;
    }
}

// One trade that reveals the next sequence number.
template <OrderEngine Engine>
std::vector<Trade> probeTrade(Engine& b) {
    if (b.bestBid()) return toVec(b.addMarketOrder(kProbeId, Side::Sell, 1));
    if (b.bestAsk()) return toVec(b.addMarketOrder(kProbeId, Side::Buy, 1));
    (void)b.addLimitOrder(kProbeId, Side::Buy, 500, 1);
    return toVec(b.addMarketOrder(kProbeId + 1, Side::Sell, 1));
}

// Consistency after a call that threw (or returned): see the file comment.
template <OrderEngine Engine>
void checkConsistent(Engine& b) {
    CHECK(invariantsHold(b));
    size_t visited = 0;
    b.forEachOrder(Side::Buy, [&](const Order&) { ++visited; });
    b.forEachOrder(Side::Sell, [&](const Order&) { ++visited; });
    CHECK(visited == b.orderCount());
    if constexpr (std::is_same_v<Engine, FastOrderBook>) {
        const FastOrderBook::Touch t = b.publishedTouch();
        CHECK(t.bid == b.bestBid().value_or(FastOrderBook::kNoPrice));
        CHECK(t.ask == b.bestAsk().value_or(FastOrderBook::kNoPrice));
    }
}

template <OrderEngine Engine>
void cancelEverything(Engine& b) {
    std::vector<OrderId> ids;
    b.forEachOrder(Side::Buy, [&](const Order& o) { ids.push_back(o.id); });
    b.forEachOrder(Side::Sell, [&](const Order& o) { ids.push_back(o.id); });
    for (OrderId id : ids) CHECK(b.cancelOrder(id));
    CHECK(b.orderCount() == 0 && invariantsHold(b));
}

struct Totals {
    int scenarios = 0;
    long injections = 0;   // calls that failed with bad_alloc
    long absorbed = 0;     // injections swallowed by the invariant hook
} totals;

// Runs `call` on a freshly `setup` book once per allocation it makes, failing
// that allocation; see the file comment for what is checked.
template <OrderEngine Engine, typename Setup, typename Call>
void scenario(const char* name, Setup setup, Call call) {
    context = name;
    ++totals.scenarios;
    for (std::size_t n = 1; n < 100'000; ++n) {
        auto book = makeEngine<Engine>();
        setup(book);
        const Snapshot before = snapshot(book);

        bool threw = false;
        alloc::arm(n);
        try {
            call(book);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        const bool fired = alloc::fired;
        alloc::disarm();

        checkConsistent(book);
        if (threw) {
            ++totals.injections;
            CHECK(book.lastExecution() == before.report);
            if constexpr (kStrong<Engine>) {
                const Snapshot after = snapshot(book);
                CHECK(sameOrders(before.orders, after.orders));
                CHECK(before.count == after.count && before.bid == after.bid && before.ask == after.ask);
                CHECK(before.touch == after.touch);
                // Nothing consumed a sequence number either: the next trade
                // matches the one a book that never saw the call produces.
                auto control = makeEngine<Engine>();
                setup(control);
                CHECK(sameTrades(probeTrade(control), probeTrade(book)));
            }
        } else if (fired) {
            ++totals.absorbed; // only possible inside the ORDERBOOK_CHECK_INVARIANTS hook
            CHECK(kHookAllocates);
        }
        cancelEverything(book);
        if (!fired) return; // the call made fewer than n allocations: every one was covered
    }
    CHECK(false); // never converged
}

template <OrderEngine Engine>
void runScenarios() {
    using TIF = TimeInForce;
    scenario<Engine>(
        "GTC rest at a new level",
        [](Engine& b) {
            (void)b.addLimitOrder(1, Side::Buy, 100, 5);
            (void)b.addLimitOrder(2, Side::Sell, 200, 5);
        },
        [](Engine& b) { (void)b.addLimitOrder(3, Side::Buy, 150, 7); });
    scenario<Engine>(
        "second GFD rest",
        [](Engine& b) { (void)b.addLimitOrder(1, Side::Buy, 100, 5, TIF::GoodForDay); },
        [](Engine& b) { (void)b.addLimitOrder(2, Side::Buy, 101, 5, TIF::GoodForDay); });
    scenario<Engine>(
        "17th GFD rest (registry growth)",
        [](Engine& b) {
            for (OrderId id = 1; id <= 16; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 1, TIF::GoodForDay);
        },
        [](Engine& b) { (void)b.addLimitOrder(17, Side::Buy, 50, 1, TIF::GoodForDay); });
    scenario<Engine>(
        "partial fill, then rest",
        [](Engine& b) { (void)b.addLimitOrder(1, Side::Sell, 100, 5); },
        [](Engine& b) { (void)b.addLimitOrder(2, Side::Buy, 100, 8); });
    scenario<Engine>(
        "sweep of 40 resting orders, then rest",
        [](Engine& b) {
            for (OrderId id = 1; id <= 40; ++id) (void)b.addLimitOrder(id, Side::Sell, 100 + static_cast<Price>(id), 1);
        },
        [](Engine& b) { (void)b.addLimitOrder(41, Side::Buy, 999, 100); });
    scenario<Engine>(
        "GFD sweep, then rest",
        [](Engine& b) {
            for (OrderId id = 1; id <= 20; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 2);
        },
        [](Engine& b) { (void)b.addLimitOrder(50, Side::Sell, 105, 100, TIF::GoodForDay); });
    // 17 fills: one more than FastOrderBook's initial trade-scratch reserve
    // (16), so addMarketOrder itself has to grow it (its reservation step).
    scenario<Engine>(
        "market sell",
        [](Engine& b) {
            for (OrderId id = 1; id <= 17; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 1);
        },
        [](Engine& b) { (void)b.addMarketOrder(30, Side::Sell, 17); });
    scenario<Engine>(
        "fill-or-kill across levels",
        [](Engine& b) {
            for (OrderId id = 1; id <= 20; ++id) (void)b.addLimitOrder(id, Side::Sell, 100 + static_cast<Price>(id), 3);
        },
        [](Engine& b) { (void)b.addLimitOrder(30, Side::Buy, 120, 50, TIF::FillOrKill); });
    scenario<Engine>(
        "fill-and-kill",
        [](Engine& b) {
            for (OrderId id = 1; id <= 20; ++id) (void)b.addLimitOrder(id, Side::Sell, 100 + static_cast<Price>(id), 3);
        },
        [](Engine& b) { (void)b.addLimitOrder(30, Side::Buy, 110, 500, TIF::FillAndKill); });
    scenario<Engine>(
        "cancel",
        [](Engine& b) {
            (void)b.addLimitOrder(1, Side::Buy, 100, 1);
            (void)b.addLimitOrder(2, Side::Buy, 101, 2);
            (void)b.addLimitOrder(3, Side::Buy, 102, 3);
            CHECK(b.cancelOrder(1));
        },
        [](Engine& b) { CHECK(b.cancelOrder(2)); });
    scenario<Engine>(
        "reduce",
        [](Engine& b) { (void)b.addLimitOrder(1, Side::Buy, 100, 10); },
        [](Engine& b) { CHECK(b.reduceOrder(1, 4)); });
    scenario<Engine>(
        "advanceToNextDay",
        [](Engine& b) {
            for (OrderId id = 1; id <= 5; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 1, TIF::GoodForDay);
            (void)b.addLimitOrder(6, Side::Sell, 300, 1);
        },
        [](Engine& b) { CHECK(b.advanceToNextDay() == 5); });

    // ---- post-only (item 9) ----
    scenario<Engine>(
        "post-only rest",
        [](Engine& b) { (void)b.addLimitOrder(1, Side::Sell, 200, 5); },
        [](Engine& b) {
            (void)b.addLimitOrder(2, Side::Buy, 199, 5, OrderOptions{.tif = TIF::GoodForDay, .postOnly = true});
        });
    scenario<Engine>(
        "post-only reject",
        [](Engine& b) { (void)b.addLimitOrder(1, Side::Sell, 200, 5); },
        [](Engine& b) { (void)b.addLimitOrder(2, Side::Buy, 200, 5, OrderOptions{.postOnly = true}); });

    // ---- modifyOrder (item 8) ----
    scenario<Engine>(
        "modify in place (same price, smaller)",
        [](Engine& b) {
            (void)b.addLimitOrder(1, Side::Buy, 100, 10);
            (void)b.addLimitOrder(2, Side::Buy, 100, 10);
        },
        [](Engine& b) { CHECK(b.modifyOrder(1, 100, 4)); });
    scenario<Engine>(
        "modify to a new level",
        [](Engine& b) {
            (void)b.addLimitOrder(1, Side::Buy, 100, 10);
            (void)b.addLimitOrder(2, Side::Sell, 200, 10);
        },
        [](Engine& b) { CHECK(b.modifyOrder(1, 150, 12)); });
    scenario<Engine>(
        "modify that sweeps 40 orders, then rests",
        [](Engine& b) {
            for (OrderId id = 1; id <= 40; ++id) (void)b.addLimitOrder(id, Side::Sell, 100 + static_cast<Price>(id), 1);
            (void)b.addLimitOrder(41, Side::Buy, 50, 10);
        },
        [](Engine& b) { CHECK(b.modifyOrder(41, 999, 100)); });
    scenario<Engine>(
        "modify that fills completely",
        [](Engine& b) {
            for (OrderId id = 1; id <= 10; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 2);
            (void)b.addLimitOrder(20, Side::Sell, 500, 3, TIF::GoodForDay);
        },
        [](Engine& b) { CHECK(b.modifyOrder(20, 105, 7)); });
    scenario<Engine>(
        "GFD modify (registry growth)",
        [](Engine& b) {
            for (OrderId id = 1; id <= 16; ++id) (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 1, TIF::GoodForDay);
        },
        [](Engine& b) { CHECK(b.modifyOrder(3, 50, 1)); });
    scenario<Engine>(
        "post-only modify reject",
        [](Engine& b) {
            (void)b.addLimitOrder(1, Side::Sell, 200, 5);
            (void)b.addLimitOrder(2, Side::Buy, 150, 5, OrderOptions{.postOnly = true});
        },
        [](Engine& b) { CHECK(b.modifyOrder(2, 200, 5)); });
}

// After warm-up, removing orders never allocates.
template <OrderEngine Engine>
void test_removals_do_not_allocate() {
    if constexpr (!kHookAllocates) { // the invariant hook allocates inside every call
        auto b = makeEngine<Engine>();
        for (OrderId id = 1; id <= 20; ++id) {
            (void)b.addLimitOrder(id, Side::Buy, 100 + static_cast<Price>(id), 10,
                                  id % 2 == 0 ? TimeInForce::GoodForDay : TimeInForce::GoodTillCancel);
        }
        alloc::reset();
        CHECK(b.cancelOrder(1));
        CHECK(b.cancelOrder(2));
        CHECK(!b.cancelOrder(1));
        CHECK(!b.cancelOrder(std::numeric_limits<OrderId>::max()));
        CHECK(b.reduceOrder(3, 5));
        CHECK(!b.reduceOrder(3, 5));
        CHECK(!b.reduceOrder(1, 1));
        CHECK(b.advanceToNextDay() == 9);
        CHECK(b.advanceToNextDay() == 0);
        CHECK(alloc::count == 0);

        // An in-place modify (same price, smaller or equal quantity) and a
        // modify of an order that is not resting do not allocate either.
        alloc::reset();
        CHECK(b.modifyOrder(5, 105, 4));
        CHECK(b.modifyOrder(5, 105, 4));
        CHECK(!b.modifyOrder(1, 101, 4));
        if constexpr (kExactCounts) CHECK(alloc::count == 0);
    }
}

// BF1: every invalid ladder is rejected before anything big is allocated.
void test_constructor_rejects_before_allocating() {
    context = "FastOrderBook constructor";
    struct Case {
        Price lo, hi;
        size_t expectedOrders;
    };
    constexpr Price kI64Min = std::numeric_limits<Price>::min();
    constexpr Price kI64Max = std::numeric_limits<Price>::max();
    const Case cases[] = {
        {kI64Min, 0, 16},
        {-1, kI64Max, 16},
        {kI64Min, kI64Max, 16},
        {kI64Min, kI64Min + 100, 16},
        {5, 5, 16},
        {6, 5, 16},
        {0, static_cast<Price>(FastOrderBook::kMaxLevels) + 1, 16},
        {0, 10, static_cast<size_t>(std::numeric_limits<int32_t>::max()) + 1},
    };
    for (const Case& c : cases) {
        bool invalid = false;
        alloc::reset();
        try {
            FastOrderBook b("C", c.lo, c.hi, c.expectedOrders, 1'000'000);
            (void)b;
        } catch (const std::invalid_argument&) {
            invalid = true;
        } catch (...) {
        }
        CHECK(invalid);
        CHECK(alloc::bigCount == 0);
    }
}

// BF4: depth queries allocate exactly the levels they return.
void test_depth_allocates_exactly_what_it_returns() {
    context = "FastOrderBook depth allocation";
    FastOrderBook b("X", 1, 1'000'000, 16, 100);
    (void)b.addLimitOrder(1, Side::Buy, 500, 1);
    (void)b.addLimitOrder(2, Side::Sell, 600, 1);
    alloc::atLeastSize = sizeof(BookLevel);
    for (int side = 0; side < 2; ++side) {
        alloc::reset();
        const auto levels = side == 0 ? b.bidLevels(std::numeric_limits<size_t>::max())
                                      : b.askLevels(std::numeric_limits<size_t>::max());
        CHECK(levels.size() == 1);
        CHECK(alloc::atLeast == 1 && alloc::bigCount == 0);
        if constexpr (kExactCounts) CHECK(alloc::count == 1 && alloc::lastSize == sizeof(BookLevel));
        alloc::reset();
        const auto none = side == 0 ? b.bidLevels(0) : b.askLevels(0);
        CHECK(none.empty() && alloc::atLeast == 0);
        if constexpr (kExactCounts) CHECK(alloc::count == 0);
    }
    alloc::atLeastSize = 0;
}

} // namespace

int main() {
#if defined(_MSC_VER) && defined(_DEBUG)
    // Report a debug-runtime failure on stderr and exit. The default is a
    // dialog box, which hangs forever on a machine nobody is looking at.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    for (int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
    context = "OrderBook";
    runScenarios<OrderBook>();
    test_removals_do_not_allocate<OrderBook>();
    context = "FastOrderBook";
    runScenarios<FastOrderBook>();
    test_removals_do_not_allocate<FastOrderBook>();
    test_constructor_rejects_before_allocating();
    test_depth_allocates_exactly_what_it_returns();

    std::cout << "alloc failure test: " << totals.scenarios << " scenarios, " << totals.injections
              << " injected allocation failures";
    if constexpr (kHookAllocates) std::cout << " (" << totals.absorbed << " absorbed by the invariant hook)";
    if (failures == 0) {
        std::cout << ", all " << checks << " checks passed\n";
        return 0;
    }
    std::cout << ", " << failures << " of " << checks << " checks FAILED\n";
    return 1;
}
