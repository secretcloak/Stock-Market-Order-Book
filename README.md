# Stock Market Order Book

A limit order book and matching engine for a single instrument, written in C++20.
It has two interchangeable engines that implement exactly the same rules, an
interactive terminal front-end, and tests that check the two engines against each other.

## Features

- **Order types:** limit and market orders.
- **Price-time priority:** the best price matches first. At the same price, the
  earliest order matches first (FIFO).
- **Execution price:** trades execute at the resting order's price.
- **Partial fills:** a limit order's unfilled remainder rests at its limit price.
  A market order's remainder is dropped.
- **Time in force** (limit orders):
  | TIF | Meaning |
  |---|---|
  | `GoodTillCancel` (default) | rests until filled or canceled |
  | `FillAndKill` (IOC) | fills what it can right now and drops the rest |
  | `FillOrKill` | fills completely right now, or is rejected without touching the book |
  | `GoodForDay` | rests like GTC, but is canceled by `advanceToNextDay()` |
- **Order management:** cancel by id, and reduce quantity in place (the order keeps
  its place in the queue).
- **Market data:** best bid and ask, spread, and aggregated depth per price level.
- **Validation:** a zero quantity, or an id that is still resting, throws
  `std::invalid_argument` and leaves the book untouched. Once an order has filled
  or been canceled, its id can be reused.
- Prices are integer ticks (for example cents), never floating point.

## The two engines

| | `OrderBook` (reference) | `FastOrderBook` (optimized) |
|---|---|---|
| Price levels | `std::map` (bids high→low, asks low→high) | array ladder over a fixed `[minPrice, maxPrice)` range |
| Orders at a level | `std::list` FIFO | intrusive list in a pre-allocated pool, no allocation in steady state |
| Best bid/ask | `map::begin()` | cached hint, falling back to a bitmap scan |
| Constraints | any price, any id | price must be within the ladder (`std::out_of_range` otherwise); ids must be `< maxOrderId` |
| Trades returned as | `std::vector<Trade>` | `std::span<const Trade>`, valid until the next call |
| Extras | | lock-free `publishedBestBid()/publishedBestAsk()` that other threads can read |

Neither engine is thread-safe for mutation. Each book is meant to be owned by
one matching thread.

## Layout

```
include/orderbook/   public headers (order_book.h, fast_order_book.h)
src/                 engine implementations
apps/                orderbook_cli.cpp: interactive terminal front-end
tests/               unit_tests.cpp, differential_test.cpp
```

## Building

Requires a C++20 compiler (GCC 10+, Clang 12+, MSVC 2019 16.10+).

**CMake** (any platform, including Visual Studio):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

**Make** (g++/clang++ on Linux, macOS, or MSYS2/MinGW on Windows, where you can use `mingw32-make`):

```sh
make          # builds build/orderbook_cli, build/unit_tests, build/differential_test
make test     # runs both test suites
make run      # starts the CLI
```

## Interactive CLI

```sh
build/orderbook_cli [--fast | --classic] [SYMBOL]
```

`--fast` (the default) uses `FastOrderBook` with prices from $0.01 to $9,999.99.
`--classic` uses the unbounded `OrderBook`.

```
buy <price> <qty> [tif]    limit buy,  e.g. buy 100.50 25        (tif: gtc | fak/ioc | fok | gfd)
sell <price> <qty> [tif]   limit sell, e.g. sell 101 10 fok
market buy|sell <qty>      market order
cancel <id>                cancel a resting order
reduce <id> <qty>          shrink a resting order (keeps queue priority)
advanceday                 end the trading day (prunes gfd orders)
book [depth]               show the book
trades [n]                 show the last n trades
help, quit
```

Prices are entered in dollars with at most two decimals. Colours are turned off
when output isn't a terminal, or when `NO_COLOR` is set.

## Tests

- **`unit_tests`** runs every scenario against **both** engines: price and time
  priority, partial fills, cancel/reduce, market orders, every TIF, input
  validation, and regression tests for the bugs fixed in this version.
- **`differential_test`** is a randomized fuzz test. It applies 5,000 × 800
  random operations to both engines in lockstep: well-formed orders, reused ids,
  duplicate and zero-quantity orders, cancels, reduces and day rolls. After
  every operation it checks that trades, accept/reject decisions and full book
  depth are identical. Pass `differential_test <seeds> <opsPerSeed>` to change
  the size.

## License

MIT, see [LICENSE](LICENSE).
