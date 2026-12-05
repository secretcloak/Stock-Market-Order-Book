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
//   orderbook_cli [--classic|--fast] [SYMBOL]
//
// Commands (also shown by typing 'help' inside the program):
//   buy <price> <qty> [tif]   limit buy,   e.g. buy 100.50 25
//   sell <price> <qty> [tif]  limit sell,  e.g. sell 101.00 10 fok
//                             tif = gtc (default) | fak/ioc | fok | gfd
//   market buy <qty>          market buy,  e.g. market buy 15
//   market sell <qty>         market sell, e.g. market sell 15
//   cancel <id>               cancel a resting order by id
//   reduce <id> <qty>         shrink a resting order to <qty>, keeping its queue priority
//   advanceday                end the trading day (prunes gfd orders)
//   book [depth]              redraw the book (default depth 8)
//   orders [n]                list resting orders one by one, in matching
//                             order (default: up to 20 per side)
//   trades [n]                show the last n trades (default 10)
//   help                      show the command list
//   quit / exit               leave

#include "orderbook/fast_order_book.h"
#include "orderbook/order_book.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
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

bool colorEnabled() {
    if (std::getenv("NO_COLOR") != nullptr) return false;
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

template <typename T>
std::string field(const T& value, int width) {
    std::ostringstream oss;
    oss << std::right << std::setw(width) << value;
    return oss.str();
}

std::string priceField(Price ticks, int width) {
    std::ostringstream oss;
    oss << std::right << std::setw(width) << std::fixed << std::setprecision(2) << (ticks / 100.0);
    return oss.str();
}

std::string toLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Parses a dollar amount like "100", "100.5" or "100.50" into integer
// cents. Rejects (rather than silently truncating) anything finer than one
// cent, and anything too large to represent.
std::optional<Price> parsePrice(const std::string& s) {
    if (s.empty()) return std::nullopt;

    auto dot = s.find('.');
    std::string intPart  = (dot == std::string::npos) ? s : s.substr(0, dot);
    std::string fracPart = (dot == std::string::npos) ? "" : s.substr(dot + 1);

    auto allDigits = [](const std::string& t) {
        return std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    if (intPart.empty() || !allDigits(intPart) || !allDigits(fracPart)) return std::nullopt;
    if (fracPart.size() > 2) return std::nullopt; // sub-cent precision: not a valid tick
    while (fracPart.size() < 2) fracPart.push_back('0');

    try {
        const Price whole = std::stoll(intPart);
        const Price cents = std::stoll(fracPart);
        if (whole > (std::numeric_limits<Price>::max() - cents) / 100) return std::nullopt;
        return whole * 100 + cents;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<Quantity> parseQuantity(const std::string& s) {
    if (s.empty() || !std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return std::nullopt;
    }
    try {
        return static_cast<Quantity>(std::stoull(s));
    } catch (...) {
        return std::nullopt;
    }
}

// Empty input means "not specified" -> defaults to GoodTillCancel (the
// existing/original behavior). Anything present but unrecognized is a
// parse failure, same as a bad price or quantity would be.
std::optional<TimeInForce> parseTif(const std::string& s) {
    if (s.empty()) return TimeInForce::GoodTillCancel;
    std::string lower = toLower(s);
    if (lower == "gtc") return TimeInForce::GoodTillCancel;
    if (lower == "fak" || lower == "ioc") return TimeInForce::FillAndKill;
    if (lower == "fok") return TimeInForce::FillOrKill;
    if (lower == "gfd") return TimeInForce::GoodForDay;
    return std::nullopt;
}

const char* tifName(TimeInForce tif) {
    switch (tif) {
        case TimeInForce::GoodTillCancel: return "gtc";
        case TimeInForce::FillAndKill:    return "fak";
        case TimeInForce::FillOrKill:     return "fok";
        case TimeInForce::GoodForDay:     return "gfd";
    }
    return "?";
}

// Works for both OrderBook and FastOrderBook: both expose askLevels/
// bidLevels/spread/symbol with matching signatures, so this one template
// covers both without either engine knowing the other exists.
template <typename Engine>
void printBook(const Engine& book, size_t depth, bool useColor) {
    auto asks = book.askLevels(depth);
    auto bids = book.bidLevels(depth);

    std::cout << "\n" << wrap("===== " + book.symbol() + " =====", Ansi::Bold, useColor) << "\n";
    std::cout << field("BID QTY", 10) << field("PRICE", 12) << field("ASK QTY", 10) << "\n";

    for (size_t i = asks.size(); i-- > 0;) {
        const auto& lvl = asks[i];
        const char* code = (i == 0) ? Ansi::BoldRed : Ansi::Red;
        std::cout << field("", 10)
                   << wrap(priceField(lvl.price, 12), code, useColor)
                   << wrap(field(lvl.totalQuantity, 10), code, useColor) << "\n";
    }

    if (auto s = book.spread()) {
        std::ostringstream oss;
        oss << "--- spread " << std::fixed << std::setprecision(2) << (*s / 100.0) << " ---";
        std::cout << wrap(oss.str(), Ansi::Dim, useColor) << "\n";
    } else {
        std::cout << wrap(std::string(25, '-'), Ansi::Dim, useColor) << "\n";
    }

    for (size_t i = 0; i < bids.size(); ++i) {
        const auto& lvl = bids[i];
        const char* code = (i == 0) ? Ansi::BoldGreen : Ansi::Green;
        std::cout << wrap(field(lvl.totalQuantity, 10), code, useColor)
                   << wrap(priceField(lvl.price, 12), code, useColor)
                   << field("", 10) << "\n";
    }

    if (asks.empty() && bids.empty()) {
        std::cout << "(book is empty)\n";
    }
}

// Per-order (L3) view: every resting order, in the order an incoming order
// would match it (best price first, then arrival order within a price).
template <typename Engine>
void printOrders(const Engine& book, size_t perSide, bool useColor) {
    auto printSide = [&](Side side, const char* title, const char* code) {
        auto orders = book.orders(side, perSide);
        std::cout << wrap(title, Ansi::Bold, useColor) << "\n";
        if (orders.empty()) {
            std::cout << "  (none)\n";
            return;
        }
        std::cout << field("ID", 10) << field("PRICE", 12) << field("QTY", 10) << field("TIF", 6) << field("SEQ", 10)
                  << "\n";
        for (const Order& o : orders) {
            std::cout << wrap(field(o.id, 10) + priceField(o.price, 12) + field(o.quantity, 10)
                                  + field(tifName(o.tif), 6) + field(o.sequence, 10),
                              code, useColor)
                      << "\n";
        }
    };
    std::cout << "\n";
    printSide(Side::Sell, "ASKS (best first)", Ansi::Red);
    printSide(Side::Buy, "BIDS (best first)", Ansi::Green);
}

void printTrade(const Trade& t, bool useColor) {
    std::ostringstream oss;
    oss << "  trade  #" << t.restingOrderId << " x #" << t.incomingOrderId
        << "   qty=" << t.quantity
        << "   price=" << std::fixed << std::setprecision(2) << (t.price / 100.0);
    std::cout << wrap(oss.str(), Ansi::Yellow, useColor) << "\n";
}

void printHelp() {
    std::cout <<
        "Commands:\n"
        "  buy <price> <qty> [tif]   limit buy,   e.g. buy 100.50 25 fok\n"
        "  sell <price> <qty> [tif]  limit sell,  e.g. sell 101.00 10 fak\n"
        "     tif is gtc (default, rests until filled/canceled), fak/ioc\n"
        "     (fill what's available now, drop the rest), fok (fill the\n"
        "     whole order right now or reject it entirely -- never partial),\n"
        "     or gfd (rests like gtc, but pruned by 'advanceday')\n"
        "  market buy <qty>      market buy,  e.g. market buy 15\n"
        "  market sell <qty>     market sell, e.g. market sell 15\n"
        "  cancel <id>           cancel a resting order by id\n"
        "  reduce <id> <qty>     shrink a resting order to <qty> (keeps its\n"
        "                        place in the queue)\n"
        "  advanceday            end the trading day -- cancels every\n"
        "                        still-resting gfd order\n"
        "  book [depth]          redraw the book (default depth 8)\n"
        "  orders [n]            list resting orders one by one in matching\n"
        "                        order (default: up to 20 per side)\n"
        "  trades [n]           show the last n trades (default 10)\n"
        "  help                  show this message\n"
        "  quit / exit           leave\n";
}

// The whole interactive command loop, generic over the engine type. Neither
// OrderBook nor FastOrderBook needs to know this function -- or the other
// engine -- exists; this just needs both to expose the same method names.
// Instantiated once per engine type at compile time, so there's no vtable
// and no per-command branch on "which engine am I talking to".
template <typename Engine>
void runSession(Engine& book, bool useColor) {
    std::vector<Trade> tape;
    OrderId nextId = 1;
    const size_t defaultDepth = 8;

    printHelp();
    printBook(book, defaultDepth, useColor);

    std::string line;
    while (true) {
        std::cout << "\n> " << std::flush;
        if (!std::getline(std::cin, line)) break;

        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;
        cmd = toLower(cmd);
        if (cmd.empty()) continue;

        try {
            if (cmd == "quit" || cmd == "exit") {
                break;
            } else if (cmd == "help") {
                printHelp();
            } else if (cmd == "book") {
                size_t depth = defaultDepth, requested;
                if (iss >> requested && requested > 0) depth = requested;
                printBook(book, depth, useColor);
            } else if (cmd == "orders") {
                size_t perSide = 20, requested;
                if (iss >> requested && requested > 0) perSide = requested;
                printOrders(book, perSide, useColor);
            } else if (cmd == "trades") {
                size_t n = 10, requested;
                if (iss >> requested && requested > 0) n = requested;
                if (tape.empty()) {
                    std::cout << "(no trades yet)\n";
                } else {
                    size_t start = (tape.size() > n) ? tape.size() - n : 0;
                    for (size_t i = start; i < tape.size(); ++i) printTrade(tape[i], useColor);
                }
            } else if (cmd == "cancel") {
                OrderId id;
                if (!(iss >> id)) {
                    std::cout << "usage: cancel <id>\n";
                    continue;
                }
                if (book.cancelOrder(id)) {
                    std::cout << "canceled order #" << id << "\n";
                    printBook(book, defaultDepth, useColor);
                } else {
                    std::cout << "no resting order #" << id << " (already filled, canceled, or never existed)\n";
                }
            } else if (cmd == "reduce") {
                OrderId id;
                std::string qtyStr;
                if (!(iss >> id >> qtyStr)) {
                    std::cout << "usage: reduce <id> <qty>\n";
                    continue;
                }
                auto qty = parseQuantity(qtyStr);
                if (!qty) {
                    std::cout << "usage: reduce <id> <qty>\n";
                    continue;
                }
                if (book.reduceOrder(id, *qty)) {
                    std::cout << "order #" << id << " reduced to " << *qty << "\n";
                    printBook(book, defaultDepth, useColor);
                } else {
                    std::cout << "cannot reduce order #" << id
                              << " (not resting, or new qty is not between 1 and its current qty)\n";
                }
            } else if (cmd == "advanceday") {
                size_t pruned = book.advanceToNextDay();
                std::cout << "day " << (book.currentDay() - 1) << " ended, day " << book.currentDay()
                          << " begins -- " << pruned << " gfd order(s) pruned\n";
                if (pruned > 0) printBook(book, defaultDepth, useColor);
            } else if (cmd == "market") {
                std::string sideStr, qtyStr;
                iss >> sideStr >> qtyStr;
                sideStr = toLower(sideStr);
                auto qty = parseQuantity(qtyStr);

                if ((sideStr != "buy" && sideStr != "sell") || !qty || *qty == 0) {
                    std::cout << "usage: market buy|sell <qty>,  e.g. market buy 15\n";
                    continue;
                }

                Side side = (sideStr == "buy") ? Side::Buy : Side::Sell;
                OrderId id = nextId++;
                auto trades = book.addMarketOrder(id, side, *qty);

                std::cout << "order #" << id << "  market " << sideStr << " " << *qty << "\n";
                Quantity filled = 0;
                for (auto& t : trades) { printTrade(t, useColor); tape.push_back(t); filled += t.quantity; }
                if (filled < *qty) {
                    std::cout << "  filled " << filled << " of " << *qty
                              << "; remaining " << (*qty - filled) << " could not be filled and was dropped\n";
                } else {
                    std::cout << "  fully filled\n";
                }
                printBook(book, defaultDepth, useColor);
            } else if (cmd == "buy" || cmd == "sell") {
                std::string priceStr, qtyStr, tifStr;
                iss >> priceStr >> qtyStr >> tifStr;
                auto price = parsePrice(priceStr);
                auto qty = parseQuantity(qtyStr);
                auto tif = parseTif(tifStr);

                if (!price || !qty || *qty == 0 || !tif) {
                    std::cout << "usage: " << cmd << " <price> <qty> [gtc|fak|fok|gfd],  e.g. " << cmd << " 100.50 25 fok\n";
                    continue;
                }

                Side side = (cmd == "buy") ? Side::Buy : Side::Sell;
                OrderId id = nextId++;
                auto trades = book.addLimitOrder(id, side, *price, *qty, *tif);

                std::cout << "order #" << id << "  " << cmd << " " << *qty << " @ "
                          << std::fixed << std::setprecision(2) << (*price / 100.0)
                          << "  [" << tifName(*tif) << "]\n";

                Quantity filled = 0;
                for (auto& t : trades) { printTrade(t, useColor); tape.push_back(t); filled += t.quantity; }

                if (*tif == TimeInForce::FillOrKill) {
                    // FillOrKill either fully fills or never touches the book at
                    // all -- an empty trades list here specifically means rejected,
                    // not "matched zero of several attempted fills".
                    if (trades.empty()) {
                        std::cout << "  rejected -- not enough liquidity to fill all " << *qty << " immediately\n";
                    } else {
                        std::cout << "  fully filled\n";
                    }
                } else if (*tif == TimeInForce::FillAndKill) {
                    if (filled == 0) {
                        std::cout << "  no match -- nothing to fill, order dropped\n";
                    } else if (filled < *qty) {
                        std::cout << "  " << filled << " filled, " << (*qty - filled) << " dropped (not resting)\n";
                    } else {
                        std::cout << "  fully filled\n";
                    }
                } else {
                    if (filled == 0) {
                        std::cout << "  no match -- resting in the book\n";
                    } else if (filled < *qty) {
                        std::cout << "  " << filled << " filled, " << (*qty - filled) << " resting in the book\n";
                    } else {
                        std::cout << "  fully filled\n";
                    }
                }
                printBook(book, defaultDepth, useColor);
            } else {
                std::cout << "unknown command '" << cmd << "' -- type 'help' for the list\n";
            }
        } catch (const std::exception& e) {
            // Engines report invalid orders via std::invalid_argument (zero
            // quantity, id already resting) and, for the bounded fast engine,
            // std::out_of_range (price/id outside its configured range).
            // Anything else is caught too, so one bad command never kills
            // the session.
            std::cout << "rejected: " << e.what() << "\n";
        }
    }

    std::cout << "\ngoodbye\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string symbol = "DEMO";
    bool useFast = true;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--classic") useFast = false;
        else if (arg == "--fast") useFast = true;
        else symbol = arg;
    }

    const bool useColor = colorEnabled();

    if (useFast) {
        constexpr Price minPrice = 1;       // $0.01
        constexpr Price maxPrice = 1000000; // $9,999.99 -- see fast_order_book.h for why this is bounded
        FastOrderBook book(symbol, minPrice, maxPrice, /*expectedOrders=*/8192, /*maxOrderId=*/1000000);
        std::cout << wrap("Interactive Order Book -- " + symbol
                           + "  [fast engine: array ladder + pooled orders, prices $0.01-$9,999.99]",
                           Ansi::Bold, useColor) << "\n";
        std::cout << "(run with --classic for the unbounded std::map reference engine)\n";
        runSession(book, useColor);
    } else {
        OrderBook book(symbol);
        std::cout << wrap("Interactive Order Book -- " + symbol + "  [classic engine: std::map, any price]",
                           Ansi::Bold, useColor) << "\n";
        std::cout << "(run with --fast, the default, for the array/pool-based engine)\n";
        runSession(book, useColor);
    }

    return 0;
}
