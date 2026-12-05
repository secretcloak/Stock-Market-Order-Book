#pragma once

// engine.h -- the OrderEngine concept: the API that OrderBook (reference) and
// FastOrderBook (optimized) share and must behave identically through. Code
// that works with either engine -- the CLI's command loop, the tests, the
// differential harness -- is written once as a template constrained with it,
// so a member that drifts in one engine (a renamed method, a dropped
// noexcept, a different return type) fails to compile instead of silently
// diverging.
//
// The trade-returning members return a contiguous range of Trade:
// std::vector<Trade> for OrderBook, std::span<const Trade> (a view into a
// scratch buffer, valid until the next call) for FastOrderBook. modifyOrder
// returns a std::optional of that range type.

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <concepts>
#include <cstddef>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <vector>

namespace orderbook {

// A contiguous range whose elements are Trade (const or not).
template <typename R>
concept TradeRange = std::ranges::contiguous_range<R> && std::same_as<std::ranges::range_value_t<R>, Trade>;

namespace detail {
template <typename T>
struct IsOptionalTradeRange : std::false_type {};
template <typename R>
struct IsOptionalTradeRange<std::optional<R>> : std::bool_constant<TradeRange<R>> {};

// A visitor for forEachOrder (a named type rather than a lambda: lambdas in
// requires-expressions are still shaky on some compilers).
struct OrderVisitor {
    void operator()(const Order&) const noexcept {}
};
} // namespace detail

// std::optional<R> for some TradeRange R.
template <typename T>
concept OptionalTradeRange = detail::IsOptionalTradeRange<std::remove_cvref_t<T>>::value;

template <typename E>
concept OrderEngine = requires(E& book, const E& cbook, OrderId id, Side side, Price price, Quantity qty,
                               TimeInForce tif, OrderOptions options, size_t n) {
    // Submissions (throwing on invalid input, see order_book.h).
    { book.addLimitOrder(id, side, price, qty) } -> TradeRange;
    { book.addLimitOrder(id, side, price, qty, tif) } -> TradeRange;
    { book.addLimitOrder(id, side, price, qty, options) } -> TradeRange;
    { book.addMarketOrder(id, side, qty) } -> TradeRange;
    { book.modifyOrder(id, price, qty) } -> OptionalTradeRange;
    { cbook.lastExecution() } noexcept -> std::convertible_to<ExecutionReport>;

    // Removals never throw.
    { book.cancelOrder(id) } noexcept -> std::same_as<bool>;
    { book.reduceOrder(id, qty) } noexcept -> std::same_as<bool>;
    { book.advanceToNextDay() } noexcept -> std::same_as<size_t>;

    // Queries.
    { cbook.currentDay() } noexcept -> std::same_as<size_t>;
    { cbook.bestBid() } noexcept -> std::same_as<std::optional<Price>>;
    { cbook.bestAsk() } noexcept -> std::same_as<std::optional<Price>>;
    { cbook.spread() } noexcept -> std::same_as<std::optional<Price>>;
    { cbook.bidLevels(n) } -> std::same_as<std::vector<BookLevel>>;
    { cbook.askLevels(n) } -> std::same_as<std::vector<BookLevel>>;
    { cbook.orderCount() } noexcept -> std::same_as<size_t>;
    { cbook.symbol() } noexcept -> std::convertible_to<const std::string&>;

    // Per-order (L3) view and the invariant checker.
    { cbook.findOrder(id) } noexcept -> std::same_as<std::optional<Order>>;
    cbook.forEachOrder(side, detail::OrderVisitor{});
    { cbook.orders(side, n) } -> std::same_as<std::vector<Order>>;
    { cbook.orders(side) } -> std::same_as<std::vector<Order>>;
    cbook.checkInvariants();
    cbook.checkInvariants(true);
};

static_assert(OrderEngine<OrderBook>, "OrderBook must satisfy OrderEngine");
static_assert(OrderEngine<FastOrderBook>, "FastOrderBook must satisfy OrderEngine");

} // namespace orderbook
