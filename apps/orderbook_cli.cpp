// orderbook_cli.cpp
//
// A terminal front-end for the order book: type orders in, watch the book
// update live, the way a real exchange's depth-of-market screen would.
// Runs on either engine -- FastOrderBook by default, or the simpler
// std::map-based OrderBook via --classic. Both are driven through the same
// runSession<Engine>() template, so there's exactly one copy of the command
// loop, instantiated twice at compile time -- no virtual dispatch, no
// runtime branching per command, and no duplicated logic to keep in sync.
//
// Usage:
//   orderbook_cli [--fast | --classic] [--max-order-id N] [SYMBOL]
//   orderbook_cli --help
//
//   --fast             FastOrderBook (the default): prices $0.01-$9,999.99
//   --classic          OrderBook: any price in the engines' shared domain
//   --max-order-id N   fast engine only: order ids are 1..N-1 (N >= 2,
//                      default 1,000,000); once every id has been used, ids
//                      of orders that are no longer resting are reused
//
// Exit codes: 0 normal exit (also --help), 1 the book could not be created,
// 2 bad command-line arguments.
//
// Commands (also shown by typing 'help' inside the program):
//   buy <price> <qty> [tif] [post]   limit buy,   e.g. buy 100.50 25
//   sell <price> <qty> [tif] [post]  limit sell,  e.g. sell 101.00 10 fok
//                             tif = gtc (default) | fak/ioc | fok | gfd;
//                             post = post-only (gtc/gfd only): rejected
//                             instead of trading if it would cross
//   market buy <qty>          market buy,  e.g. market buy 15
//   market sell <qty>         market sell, e.g. market sell 15
//   modify <id> <price> <qty> cancel-replace a resting order: the same price
//                             with a qty that does not grow (lower or equal)
//                             keeps its queue priority, any other change moves
//                             it to the back (and may trade)
//   cancel <id>               cancel a resting order by id
//   reduce <id> <qty>         shrink a resting order to <qty>, keeping its queue priority
//   advanceday                end the trading day (prunes gfd orders)
//   book [depth]              redraw the book (default depth 8)
//   orders [n]                list resting orders one by one, in matching
//                             order (default: up to 20 per side)
//   trades [n]                show the last n trades (default 10)
//   last                      the last order's execution report
//   help                      show the command list
//   quit / exit               leave
//
// Input is strict: ids, quantities and counts are plain decimal digits,
// prices have at most two decimals, and a command with a malformed or extra
// argument prints its usage line and does nothing. Prices are printed from
// the integer tick value, never through a double, so they are exact.

#include "cli_format.h"

#include "orderbook/engine.h"
#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define ORDERBOOK_ISATTY _isatty
#define ORDERBOOK_FILENO _fileno
#else
#include <unistd.h>
#define ORDERBOOK_ISATTY isatty
#define ORDERBOOK_FILENO fileno
#endif

using namespace orderbook;
using namespace orderbook::cli;

namespace {

namespace Ansi {
constexpr const char* Reset     = "\033[0m";
constexpr const char* Bold      = "\033[1m";
constexpr const char* Dim       = "\033[2m";
constexpr const char* Green     = "\033[32m";
constexpr const char* BoldGreen = "\033[1;32m";
constexpr const char* Red       = "\033[31m";
constexpr const char* BoldRed   = "\033[1;31m";
constexpr const char* Yellow    = "\033[33m";
} // namespace Ansi

// The fast engine's ladder and default id range.
constexpr Price kFastMinPrice = 1;                 // $0.01
constexpr Price kFastMaxPrice = 1000000;           // exclusive: $9,999.99 is the top tick
constexpr size_t kDefaultMaxOrderId = 1'000'000;   // ids 1..999,999
constexpr uint64_t kLargestMaxOrderId = 100'000'000; // 400 MB of id table; plenty for a terminal

bool envVarSet(const char* name) {
#if defined(_MSC_VER)
    // MSVC deprecates std::getenv (C4996) in favour of _dupenv_s.
    char* value = nullptr;
    size_t length = 0;
    const bool set = _dupenv_s(&value, &length, name) == 0 && value != nullptr;
    std::free(value);
    return set;
#else
    return std::getenv(name) != nullptr;
#endif
}

bool colorEnabled() {
    if (envVarSet("NO_COLOR")) return false;
    if (ORDERBOOK_ISATTY(ORDERBOOK_FILENO(stdout)) == 0) return false;
#if defined(_WIN32)
    // Windows consoles only interpret ANSI colour codes once virtual-terminal
    // processing is switched on; if that fails, fall back to plain text
    // rather than printing raw escape sequences.
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (out == INVALID_HANDLE_VALUE || !GetConsoleMode(out, &mode)) return false;
    if (!SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return false;
#endif
    return true;
}

std::string wrap(const std::string& text, const char* code, bool enabled) {
    if (!enabled) return text;
    return std::string(code) + text + Ansi::Reset;
}

// The engines' exception messages start with the engine and function name
// ("FastOrderBook::addLimitOrder: ..."); the user only needs the reason.
std::string_view rejectReason(const std::exception& e) {
    std::string_view msg = e.what();
    const size_t colon = msg.rfind(": ");
    if (colon != std::string_view::npos) msg.remove_prefix(colon + 2);
    return msg;
}

// Works for both OrderBook and FastOrderBook: both expose askLevels/
// bidLevels/spread/symbol with matching signatures, so this one template
// covers both without either engine knowing the other exists.
//
// Each column is as wide as its default or its widest value in this
// snapshot, whichever is larger, and columns are always separated by a
// space, so even 20-digit quantities and prices never run together.
template <OrderEngine Engine>
void printBook(const Engine& book, size_t depth, bool useColor) {
    const auto asks = book.askLevels(depth);
    const auto bids = book.bidLevels(depth);

    size_t bidW = 10, priceW = 12, askW = 10;
    for (const auto& lvl : asks) {
        priceW = std::max(priceW, formatTicks(lvl.price).size());
        askW = std::max(askW, std::to_string(lvl.totalQuantity).size());
    }
    for (const auto& lvl : bids) {
        priceW = std::max(priceW, formatTicks(lvl.price).size());
        bidW = std::max(bidW, std::to_string(lvl.totalQuantity).size());
    }

    std::cout << "\n" << wrap("===== " + book.symbol() + " =====", Ansi::Bold, useColor) << "\n";
    std::cout << padLeft("BID QTY", bidW) << ' ' << padLeft("PRICE", priceW) << ' ' << padLeft("ASK QTY", askW)
              << "\n";

    for (size_t i = asks.size(); i-- > 0;) {
        const auto& lvl = asks[i];
        const char* code = (i == 0) ? Ansi::BoldRed : Ansi::Red;
        std::cout << padLeft("", bidW) << ' ' << wrap(padLeft(formatTicks(lvl.price), priceW), code, useColor) << ' '
                  << wrap(padLeft(std::to_string(lvl.totalQuantity), askW), code, useColor) << "\n";
    }

    if (auto s = book.spread()) {
        std::cout << wrap("--- spread " + formatTicks(*s) + " ---", Ansi::Dim, useColor) << "\n";
    } else {
        std::cout << wrap(std::string(bidW + 1 + priceW + 1 + askW, '-'), Ansi::Dim, useColor) << "\n";
    }

    for (size_t i = 0; i < bids.size(); ++i) {
        const auto& lvl = bids[i];
        const char* code = (i == 0) ? Ansi::BoldGreen : Ansi::Green;
        std::cout << wrap(padLeft(std::to_string(lvl.totalQuantity), bidW), code, useColor) << ' '
                  << wrap(padLeft(formatTicks(lvl.price), priceW), code, useColor) << "\n";
    }

    if (asks.empty() && bids.empty()) {
        std::cout << "(book is empty)\n";
    }
}

// Per-order (L3) view: every resting order, in the order an incoming order
// would match it (best price first, then arrival order within a price).
template <OrderEngine Engine>
void printOrders(const Engine& book, size_t perSide, bool useColor) {
    const auto askOrders = book.orders(Side::Sell, perSide);
    const auto bidOrders = book.orders(Side::Buy, perSide);

    size_t idW = 10, priceW = 12, qtyW = 10, tifW = 3, seqW = 10;
    for (const auto* list : {&askOrders, &bidOrders}) {
        for (const Order& o : *list) {
            idW = std::max(idW, std::to_string(o.id).size());
            priceW = std::max(priceW, formatTicks(o.price).size());
            qtyW = std::max(qtyW, std::to_string(o.quantity).size());
            tifW = std::max(tifW, orderTifLabel(o).size());
            seqW = std::max(seqW, std::to_string(o.sequence).size());
        }
    }

    auto printSide = [&](const std::vector<Order>& orders, const char* title, const char* code) {
        std::cout << wrap(title, Ansi::Bold, useColor) << "\n";
        if (orders.empty()) {
            std::cout << "  (none)\n";
            return;
        }
        std::cout << padLeft("ID", idW) << ' ' << padLeft("PRICE", priceW) << ' ' << padLeft("QTY", qtyW) << ' '
                  << padLeft("TIF", tifW) << ' ' << padLeft("SEQ", seqW) << "\n";
        for (const Order& o : orders) {
            std::cout << wrap(padLeft(std::to_string(o.id), idW) + ' ' + padLeft(formatTicks(o.price), priceW) + ' '
                                  + padLeft(std::to_string(o.quantity), qtyW) + ' ' + padLeft(orderTifLabel(o), tifW)
                                  + ' ' + padLeft(std::to_string(o.sequence), seqW),
                              code, useColor)
                      << "\n";
        }
    };
    std::cout << "\n";
    printSide(askOrders, "ASKS (best first)", Ansi::Red);
    printSide(bidOrders, "BIDS (best first)", Ansi::Green);
}

void printTrade(const Trade& t, bool useColor) {
    std::ostringstream oss;
    oss << "  trade  #" << t.restingOrderId << " x #" << t.incomingOrderId << "   qty=" << t.quantity
        << "   price=" << formatTicks(t.price);
    std::cout << wrap(oss.str(), Ansi::Yellow, useColor) << "\n";
}

void printReport(const ExecutionReport& r) {
    if (r.status == ExecutionStatus::None) {
        std::cout << "(no orders yet)\n";
        return;
    }
    std::cout << "last: order #" << r.id << "  " << executionStatusName(r.status) << "  filled " << r.filled
              << ", resting " << r.rested << ", canceled " << r.canceled << "\n";
}

// One line describing what happened to the order just submitted or modified,
// straight from the engine's execution report.
void printOutcome(const ExecutionReport& r, bool isMarket) {
    const Quantity total = r.filled + r.rested + r.canceled;
    switch (r.status) {
        case ExecutionStatus::Filled:
            std::cout << "  fully filled\n";
            break;
        case ExecutionStatus::Resting:
            std::cout << "  no match -- resting in the book\n";
            break;
        case ExecutionStatus::PartiallyFilled:
            std::cout << "  " << r.filled << " filled, " << r.rested << " resting in the book\n";
            break;
        case ExecutionStatus::Canceled:
            if (isMarket) {
                std::cout << "  filled " << r.filled << " of " << total << "; remaining " << r.canceled
                          << " could not be filled and was dropped\n";
            } else if (r.filled == 0) {
                std::cout << "  no match -- nothing to fill, order dropped\n";
            } else {
                std::cout << "  " << r.filled << " filled, " << r.canceled << " dropped (not resting)\n";
            }
            break;
        case ExecutionStatus::Killed:
            std::cout << "  rejected -- not enough liquidity to fill all " << total << " immediately\n";
            break;
        case ExecutionStatus::RejectedPostOnly:
            std::cout << "  rejected -- post-only order would trade immediately; nothing changed\n";
            break;
        case ExecutionStatus::None:
            break;
    }
}

void printHelp(std::ostream& out) {
    out <<
        "Commands:\n"
        "  buy <price> <qty> [tif] [post]   limit buy,  e.g. buy 100.50 25 fok\n"
        "  sell <price> <qty> [tif] [post]  limit sell, e.g. sell 101.00 10 fak\n"
        "     tif is gtc (default, rests until filled/canceled), fak/ioc\n"
        "     (fill what's available now, drop the rest), fok (fill the\n"
        "     whole order right now or reject it entirely -- never partial),\n"
        "     or gfd (rests like gtc, but pruned by 'advanceday').\n"
        "     post makes it post-only (gtc/gfd only): if it would trade\n"
        "     right away it is rejected instead, e.g. buy 100.50 25 post\n"
        "  market buy <qty>      market buy,  e.g. market buy 15\n"
        "  market sell <qty>     market sell, e.g. market sell 15\n"
        "  modify <id> <price> <qty>  replace a resting order's price and\n"
        "                        remaining qty: the same price with a qty that\n"
        "                        does not grow (lower or equal) keeps its place\n"
        "                        in the queue; anything else moves it to the\n"
        "                        back and may trade\n"
        "  cancel <id>           cancel a resting order by id\n"
        "  reduce <id> <qty>     shrink a resting order to <qty> (keeps its\n"
        "                        place in the queue)\n"
        "  advanceday            end the trading day -- cancels every\n"
        "                        still-resting gfd order\n"
        "  book [depth]          redraw the book (default depth 8)\n"
        "  orders [n]            list resting orders one by one in matching\n"
        "                        order (default: up to 20 per side)\n"
        "  trades [n]            show the last n trades (default 10)\n"
        "  last                  execution report of the last order or modify\n"
        "  help                  show this message\n"
        "  quit / exit           leave\n"
        "Prices are dollars with at most two decimals; ids, quantities and\n"
        "counts are whole numbers. A malformed command (or one with extra\n"
        "words) only prints its usage. Each order gets the next free id, shown\n"
        "as #id; an order refused with 'rejected: ...' (no #id echo) uses no\n"
        "id, but a killed fok or a crossing post-only order ('rejected -- ...'\n"
        "after its #id echo) was entered and uses its id up.\n";
}

constexpr const char* kUsageLine = "usage: orderbook_cli [--fast | --classic] [--max-order-id N] [SYMBOL]\n";

void printUsage(std::ostream& out) {
    out << kUsageLine
        << "       orderbook_cli --help\n"
           "\n"
           "  --fast             array-ladder FastOrderBook (the default); prices\n"
           "                     $0.01-$9,999.99\n"
           "  --classic          std::map-based OrderBook; any price\n"
           "  --max-order-id N   --fast only: order ids run 1..N-1 (2 <= N <= "
        << kLargestMaxOrderId
        << ",\n"
           "                     default "
        << kDefaultMaxOrderId
        << "); when they run out, ids of orders\n"
           "                     that are no longer resting are reused\n"
           "  -h, --help         show this message and exit\n"
           "  SYMBOL             name shown above the book (default DEMO)\n"
           "\n"
           "Commands are read from standard input, one per line; type 'help' in\n"
           "the program for the list. Set NO_COLOR to turn colours off.\n";
}

// The whole interactive command loop, generic over the engine type. Neither
// OrderBook nor FastOrderBook needs to know this function -- or the other
// engine -- exists; this just needs both to expose the same method names.
// Instantiated once per engine type at compile time, so there's no vtable
// and no per-command branch on "which engine am I talking to".
//
// Order ids are 1..idLimit-1. Each submission gets the first id, starting at
// the one after the last accepted order's id and wrapping around, that is
// not resting in the book, so the CLI keeps working however many orders it
// has seen. The id is only "used" once the engine accepts the order: after
// a rejection the next order gets the same id.
template <OrderEngine Engine>
void runSession(Engine& book, bool useColor, OrderId idLimit) {
    std::vector<Trade> tape;
    OrderId nextId = 1;
    const size_t defaultDepth = 8;

    auto pickId = [&]() -> std::optional<OrderId> {
        OrderId candidate = nextId;
        for (OrderId tries = 1; tries < idLimit; ++tries) {
            if (candidate >= idLimit) candidate = 1;
            if (!book.findOrder(candidate)) return candidate;
            ++candidate;
        }
        return std::nullopt;
    };
    auto reportIdsExhausted = [&] {
        std::cout << "rejected: order id space exhausted (all " << (idLimit - 1) << " ids are resting)\n";
    };

    printHelp(std::cout);
    printBook(book, defaultDepth, useColor);

    std::string line;
    while (true) {
        std::cout << "\n> " << std::flush;
        if (!std::getline(std::cin, line)) break;

        std::istringstream iss(line);
        std::vector<std::string> args;
        for (std::string tok; iss >> tok;) args.push_back(tok);
        if (args.empty()) continue;
        const std::string cmd = toLower(args.front());
        args.erase(args.begin());

        try {
            if (cmd == "quit" || cmd == "exit") {
                if (!args.empty()) {
                    std::cout << "usage: " << cmd << "\n";
                    continue;
                }
                break;
            } else if (cmd == "help") {
                if (!args.empty()) {
                    std::cout << "usage: help\n";
                    continue;
                }
                printHelp(std::cout);
            } else if (cmd == "book" || cmd == "orders" || cmd == "trades") {
                const size_t fallback = (cmd == "book") ? defaultDepth : (cmd == "orders") ? size_t{20} : size_t{10};
                std::optional<size_t> n = fallback;
                if (args.size() > 1) n.reset();
                else if (args.size() == 1) n = parseCount(args[0]);
                if (!n) {
                    if (cmd == "book") std::cout << "usage: book [depth]   (depth: 1 or more, default 8)\n";
                    else if (cmd == "orders") std::cout << "usage: orders [n]   (n per side: 1 or more, default 20)\n";
                    else std::cout << "usage: trades [n]   (n: 1 or more, default 10)\n";
                    continue;
                }
                if (cmd == "book") {
                    printBook(book, *n, useColor);
                } else if (cmd == "orders") {
                    printOrders(book, *n, useColor);
                } else if (tape.empty()) {
                    std::cout << "(no trades yet)\n";
                } else {
                    const size_t start = (tape.size() > *n) ? tape.size() - *n : 0;
                    for (size_t i = start; i < tape.size(); ++i) printTrade(tape[i], useColor);
                }
            } else if (cmd == "last") {
                if (!args.empty()) {
                    std::cout << "usage: last\n";
                    continue;
                }
                printReport(book.lastExecution());
            } else if (cmd == "modify") {
                const bool arity = args.size() == 3;
                const auto id = arity ? parseId(args[0]) : std::nullopt;
                const auto price = arity ? parsePrice(args[1]) : std::nullopt;
                const auto qty = arity ? parseQuantity(args[2]) : std::nullopt;
                if (!id || !price || !qty || *qty == 0) {
                    std::cout << "usage: modify <id> <price> <qty>,  e.g. modify 3 100.25 40\n";
                    continue;
                }
                const auto before = book.findOrder(*id);
                const auto trades = book.modifyOrder(*id, *price, *qty);
                if (!trades) {
                    std::cout << "no resting order #" << *id << " (already filled, canceled, or never existed)\n";
                    continue;
                }
                const ExecutionReport& report = book.lastExecution();
                std::cout << "order #" << *id << "  modify to " << *qty << " @ " << formatTicks(*price) << "\n";
                for (const auto& t : *trades) {
                    printTrade(t, useColor);
                    tape.push_back(t);
                }
                if (report.status == ExecutionStatus::Resting) {
                    const auto after = book.findOrder(*id);
                    const bool kept = before && after && after->sequence == before->sequence;
                    std::cout << (kept ? "  resting, kept its place in the queue\n"
                                       : "  no match -- resting at the back of the queue\n");
                } else {
                    printOutcome(report, false);
                }
                printBook(book, defaultDepth, useColor);
            } else if (cmd == "cancel") {
                const auto id = (args.size() == 1) ? parseId(args[0]) : std::nullopt;
                if (!id) {
                    std::cout << "usage: cancel <id>\n";
                    continue;
                }
                if (book.cancelOrder(*id)) {
                    std::cout << "canceled order #" << *id << "\n";
                    printBook(book, defaultDepth, useColor);
                } else {
                    std::cout << "no resting order #" << *id << " (already filled, canceled, or never existed)\n";
                }
            } else if (cmd == "reduce") {
                const auto id = (args.size() == 2) ? parseId(args[0]) : std::nullopt;
                const auto qty = (args.size() == 2) ? parseQuantity(args[1]) : std::nullopt;
                if (!id || !qty) {
                    std::cout << "usage: reduce <id> <qty>\n";
                    continue;
                }
                if (book.reduceOrder(*id, *qty)) {
                    std::cout << "order #" << *id << " reduced to " << *qty << "\n";
                    printBook(book, defaultDepth, useColor);
                } else {
                    std::cout << "cannot reduce order #" << *id
                              << " (not resting, or new qty must be at least 1 and less than the current qty)\n";
                }
            } else if (cmd == "advanceday") {
                if (!args.empty()) {
                    std::cout << "usage: advanceday\n";
                    continue;
                }
                const size_t pruned = book.advanceToNextDay();
                std::cout << "day " << (book.currentDay() - 1) << " ended, day " << book.currentDay()
                          << " begins -- " << pruned << " gfd order(s) pruned\n";
                if (pruned > 0) printBook(book, defaultDepth, useColor);
            } else if (cmd == "market") {
                const std::string sideStr = !args.empty() ? toLower(args[0]) : std::string();
                const auto qty = (args.size() == 2) ? parseQuantity(args[1]) : std::nullopt;
                if ((sideStr != "buy" && sideStr != "sell") || !qty || *qty == 0) {
                    std::cout << "usage: market buy|sell <qty>,  e.g. market buy 15\n";
                    continue;
                }

                const auto id = pickId();
                if (!id) {
                    reportIdsExhausted();
                    continue;
                }
                const Side side = (sideStr == "buy") ? Side::Buy : Side::Sell;
                const auto trades = book.addMarketOrder(*id, side, *qty);
                nextId = *id + 1; // only an accepted order uses up its id

                std::cout << "order #" << *id << "  market " << sideStr << " " << *qty << "\n";
                for (const auto& t : trades) {
                    printTrade(t, useColor);
                    tape.push_back(t);
                }
                printOutcome(book.lastExecution(), true);
                printBook(book, defaultDepth, useColor);
            } else if (cmd == "buy" || cmd == "sell") {
                // An optional trailing 'post' makes the order post-only.
                const bool postOnly = (args.size() == 3 || args.size() == 4) && toLower(args.back()) == "post";
                if (postOnly) args.pop_back();
                const bool arity = args.size() == 2 || args.size() == 3;
                const auto price = arity ? parsePrice(args[0]) : std::nullopt;
                const auto qty = arity ? parseQuantity(args[1]) : std::nullopt;
                const auto tif = arity ? parseTif(args.size() == 3 ? args[2] : std::string()) : std::nullopt;
                if (!price || !qty || *qty == 0 || !tif) {
                    std::cout << "usage: " << cmd << " <price> <qty> [gtc|fak|fok|gfd] [post],  e.g. " << cmd
                              << " 100.50 25 fok\n";
                    continue;
                }

                const auto id = pickId();
                if (!id) {
                    reportIdsExhausted();
                    continue;
                }
                const Side side = (cmd == "buy") ? Side::Buy : Side::Sell;
                const auto trades = book.addLimitOrder(*id, side, *price, *qty, OrderOptions{*tif, postOnly});
                nextId = *id + 1; // only an accepted order uses up its id

                std::cout << "order #" << *id << "  " << cmd << " " << *qty << " @ " << formatTicks(*price) << "  ["
                          << tifName(*tif) << (postOnly ? " post" : "") << "]\n";

                for (const auto& t : trades) {
                    printTrade(t, useColor);
                    tape.push_back(t);
                }
                // The engine's report tells a killed FillOrKill or a rejected
                // post-only order apart from an order that simply found
                // nothing to trade with.
                printOutcome(book.lastExecution(), false);
                printBook(book, defaultDepth, useColor);
            } else {
                std::cout << "unknown command '" << cmd << "' -- type 'help' for the list\n";
            }
        } catch (const std::exception& e) {
            // Engines report invalid orders via std::invalid_argument (also
            // post-only with fak/fok), std::out_of_range (price outside the
            // ladder or the price domain),
            // std::overflow_error (the price level's total would pass 2^64-1)
            // and std::length_error (fast engine's pool is full). Anything else
            // is caught too, so one bad command never kills the session. The
            // order's id is not used up.
            std::cout << "rejected: " << rejectReason(e) << "\n";
        }
    }

    std::cout << "\ngoodbye\n";
}

int usageError(const std::string& message) {
    std::cerr << "orderbook_cli: " << message << "\n"
              << kUsageLine << "Try 'orderbook_cli --help' for more information.\n";
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    std::string symbol = "DEMO";
    bool haveSymbol = false;
    bool useFast = true;
    std::optional<size_t> maxOrderId;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            return 0;
        } else if (arg == "--classic") {
            useFast = false;
        } else if (arg == "--fast") {
            useFast = true;
        } else if (arg == "--max-order-id") {
            if (i + 1 >= argc) return usageError("option '--max-order-id' needs a value");
            const std::string value = argv[++i];
            const auto n = parseUnsigned(value);
            if (!n || *n < 2 || *n > kLargestMaxOrderId) {
                return usageError("invalid --max-order-id '" + value + "' (must be a whole number from 2 to "
                                  + std::to_string(kLargestMaxOrderId) + ")");
            }
            maxOrderId = static_cast<size_t>(*n);
        } else if (!arg.empty() && arg[0] == '-') {
            return usageError("unknown option '" + arg + "'");
        } else if (haveSymbol) {
            return usageError("more than one SYMBOL given ('" + symbol + "' and '" + arg + "')");
        } else {
            symbol = arg;
            haveSymbol = true;
        }
    }
    if (!useFast && maxOrderId) return usageError("--max-order-id only applies to --fast");

    const bool useColor = colorEnabled();

    if (useFast) {
        std::unique_ptr<FastOrderBook> book;
        try {
            book = std::make_unique<FastOrderBook>(symbol, kFastMinPrice, kFastMaxPrice, /*expectedOrders=*/8192,
                                                   maxOrderId.value_or(kDefaultMaxOrderId));
        } catch (const std::exception& e) {
            std::cerr << "orderbook_cli: cannot create the order book: " << e.what() << "\n";
            return 1;
        }
        const OrderId idLimit = static_cast<OrderId>(book->maxOrderId());
        std::cout << wrap("Interactive Order Book -- " + symbol
                              + "  [fast engine: array ladder + pooled orders, prices $0.01-$9,999.99, ids 1-"
                              + std::to_string(idLimit - 1) + "]",
                          Ansi::Bold, useColor)
                  << "\n";
        std::cout << "(run with --classic for the std::map reference engine, which takes any price)\n";
        runSession(*book, useColor, idLimit);
    } else {
        OrderBook book(symbol);
        std::cout << wrap("Interactive Order Book -- " + symbol + "  [classic engine: std::map, any price]",
                          Ansi::Bold, useColor)
                  << "\n";
        std::cout << "(run with --fast, the default, for the array/pool-based engine)\n";
        runSession(book, useColor, std::numeric_limits<OrderId>::max());
    }

    return 0;
}
