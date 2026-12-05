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
- **Post-only (maker-only) orders:** `addLimitOrder(id, side, price, qty,
  OrderOptions{.tif = ..., .postOnly = true})`. A post-only order that would
  trade on arrival (a buy at or above the best ask, a sell at or below the best
  bid) is not entered at all; otherwise it rests like any GTC/GFD order and keeps
  the flag (`Order::postOnly`). Post-only with FillAndKill or FillOrKill throws
  `std::invalid_argument`. Reject-only: the price is never adjusted.
- **Order management:** cancel by id, reduce quantity in place (the order keeps
  its place in the queue), and `modifyOrder(id, newPrice, newQuantity)`
  (cancel-replace). `newQuantity` is the new open (leaves) quantity, not a
  FIX-style total that counts earlier fills; side and TIF cannot change. A
  smaller or equal quantity at the same price keeps the order's sequence and
  queue position; any other change gives it a new sequence number and matches it
  like a new incoming order with the same id (it may trade; the remainder rests
  at the back of its level). An id that is not resting returns `std::nullopt`;
  a post-only order moved to a crossing price is not modified and reports
  `RejectedPostOnly`.
- **Execution reports:** `lastExecution()` describes the last accepted
  `addLimitOrder` / `addMarketOrder` / `modifyOrder`: the id, a status
  (`Resting`, `PartiallyFilled`, `Filled`, `Canceled` for a FAK or market
  remainder, `Killed` for a FillOrKill that could not fill, `RejectedPostOnly`)
  and the filled, rested and canceled quantities, which always add up to the
  submitted (or new) quantity. A call that throws leaves it unchanged.
- **Market data:** best bid and ask, spread, and aggregated depth per price level.
- **Per-order (L3) view:** `findOrder(id)`, `forEachOrder(side, f)` and
  `orders(side, n)` show every resting order in matching order (best price
  first, FIFO within a price).
- **Self-check:** `checkInvariants()` verifies every internal invariant of a book
  and throws `std::logic_error` naming the first one broken. Define
  `ORDERBOOK_CHECK_INVARIANTS` when building the library (CMake option of the
  same name, or `make CHECK_INVARIANTS=1`) to run it after every mutating call.
- **Validation:** a price outside the supported domain throws `std::out_of_range`;
  a zero quantity, or an id that is still resting, throws `std::invalid_argument`;
  a resting order that would overflow its price level's total throws
  `std::overflow_error` (see [Limits and guarantees](#limits-and-guarantees)).
  Every rejection leaves the book untouched. Once an order has filled or been
  canceled, its id can be reused.
- Prices are integer ticks (for example cents), never floating point.

## The two engines

| | `OrderBook` (reference) | `FastOrderBook` (optimized) |
|---|---|---|
| Price levels | `std::map` (bids high→low, asks low→high) | array ladder over a fixed `[minPrice, maxPrice)` range |
| Orders at a level | `std::list` FIFO | intrusive list in a pre-allocated pool, no allocation in steady state |
| Best bid/ask | `map::begin()` | exact best index per side, kept up to date on every change (O(1) reads) |
| Constraints | any price in `[kMinValidPrice, kMaxValidPrice]` (about +/-4.6e18 ticks), any id | price must be within the ladder (`std::out_of_range` otherwise); ids must be `< maxOrderId` |
| Trades returned as | `std::vector<Trade>` | `std::span<const Trade>`, valid until the next call |
| Copy / move | move-only | neither copyable nor movable |
| `modifyOrder` returns | `std::optional<std::vector<Trade>>` | `std::optional<std::span<const Trade>>` |
| Extras | | lock-free `publishedTouch()` (a consistent bid/ask pair) and `publishedBestBid()/publishedBestAsk()` that other threads can read |

Neither engine is thread-safe for mutation. Each book is meant to be owned by
one matching thread.

Both satisfy the `orderbook::OrderEngine` concept (`include/orderbook/engine.h`):
the same members with the same `[[nodiscard]]`/`noexcept`, trade results as a
contiguous range of `Trade`. The CLI, the tests and the benchmark are written
once as templates constrained by it.

## Limits and guarantees

- **Price domain:** both engines accept only prices in
  `[kMinValidPrice, kMaxValidPrice]` = +/-(2^62-1) ticks, so `spread()` can never
  overflow and `FastOrderBook::kNoPrice` (INT64_MIN) is never a real price.
  `OrderBook` rejects other prices with `std::out_of_range` before any other check.
  A `FastOrderBook` ladder must lie inside the domain, span at most INT32_MAX
  levels, and `expectedOrders` must be at most INT32_MAX; the constructor throws
  `std::invalid_argument` otherwise, before allocating anything.
- **Per-level quantity:** a GoodTillCancel or GoodForDay order is rejected with
  `std::overflow_error` when the orders already resting on the same side at its
  price plus its quantity would exceed 2^64-1. Only the own side counts, and
  FillAndKill, FillOrKill and market orders never rest, so they are never
  rejected by this rule. Every level total and depth figure is therefore exact.
- **Error precedence:** `std::out_of_range` (price, then `FastOrderBook`'s id
  bound), then `std::invalid_argument` (zero quantity, resting id, post-only with
  FAK/FOK), then `std::overflow_error`. A rejected order consumes no sequence
  number; neither does a killed FillOrKill or a rejected post-only order.
  `modifyOrder` checks the price (`std::out_of_range`), then `newQuantity == 0`
  (`std::invalid_argument`), then whether the id rests (`std::nullopt`), then,
  only when the order loses priority, the level-total rule at the new price, not
  counting the order itself (`std::overflow_error`).
- **Exceptions:** `cancelOrder`, `reduceOrder` and `advanceToNextDay` are
  `noexcept` in both engines (and `FastOrderBook`'s never allocate).
  `FastOrderBook::addLimitOrder/addMarketOrder/modifyOrder` give the strong
  guarantee: if they throw (including `std::bad_alloc`), nothing changed, not even
  the next sequence number. `OrderBook`'s give the basic guarantee under
  `std::bad_alloc`: the book stays consistent, but the trades of the failed call
  are lost (and a modified order may be gone).
- **Copy/move:** `OrderBook` is move-only (a copy would share list iterators with
  its source). `FastOrderBook` is neither copyable nor movable, because of the
  published touch's atomics.
- **Threads:** only `FastOrderBook::publishedTouch()`, `publishedBestBid()` and
  `publishedBestAsk()` may be called from other threads while the owning thread
  mutates the book. `publishedTouch()` returns a consistent pair (a seqlock); the
  two single getters are each fresh but not consistent with each other.

## Layout

```
include/orderbook/   public headers (order_book.h, fast_order_book.h, engine.h)
src/                 engine implementations
apps/                orderbook_cli.cpp: interactive terminal front-end,
                     cli_format.h: its parsing/formatting helpers
tests/               unit_tests.cpp, differential_test.cpp + fuzz_core.h,
                     alloc_failure_test.cpp, torn_touch_test.cpp, perf_one_sided.cpp
tests/cli/           CLI golden-transcript tests (inputs, expected output, runners)
bench/               benchmark.cpp: throughput/latency benchmark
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
make          # builds build/orderbook_cli, the test programs and benchmark
make test     # runs every test program, the CLI transcript tests and a short benchmark smoke run
make check-cli  # only the CLI golden-transcript tests
make bench    # runs the full benchmark (BENCH_ARGS="mix 7 1 nolat" to choose)
make run      # starts the CLI
```

## Interactive CLI

```sh
build/orderbook_cli [--fast | --classic] [--max-order-id N] [SYMBOL]
build/orderbook_cli --help
```

`--fast` (the default) uses `FastOrderBook` with prices from $0.01 to $9,999.99.
`--classic` uses `OrderBook`, which takes any price in the shared domain.
`--help` (or `-h`) prints the usage and exits with status 0; an unknown option,
a second SYMBOL or a bad `--max-order-id` prints an error and exits with status 2.

Each order gets the next free id, shown as `#id` in the echo. An order the
engine refuses (`rejected: ...`, e.g. a price outside the ladder) uses no id.
In `--fast` mode ids run from 1 to N-1 (`--max-order-id N`, default 1,000,000,
`FastOrderBook`'s id-table size); after the last one the CLI wraps around and
reuses the ids of orders that are no longer resting, so it keeps working for
any number of orders. If all N-1 ids are resting it says
`rejected: order id space exhausted` until an order leaves the book. Because of
the reuse, an id identifies an order only while it rests.

```
buy <price> <qty> [tif] [post]   limit buy,  e.g. buy 100.50 25   (tif: gtc | fak/ioc | fok | gfd)
sell <price> <qty> [tif] [post]  limit sell, e.g. sell 101 10 fok, sell 101 10 gfd post
market buy|sell <qty>      market order
modify <id> <price> <qty>  cancel-replace a resting order (see modifyOrder above)
cancel <id>                cancel a resting order
reduce <id> <qty>          shrink a resting order (keeps queue priority)
advanceday                 end the trading day (prunes gfd orders)
book [depth]               show the book
orders [n]                 list resting orders one by one (up to n per side)
trades [n]                 show the last n trades
last                       execution report of the last order or modify
help, quit
```

Prices are entered in dollars with at most two decimals and are printed from
the integer tick value, so every price prints exactly. Ids, quantities and
counts must be plain decimal numbers (`cancel -1`, `cancel 2xyz` or
`cancel 1 2` print the usage and change nothing), and every command with a
malformed or extra argument just prints its usage line. Book columns widen to
fit their values. Colours are turned off when output isn't a terminal, or when
`NO_COLOR` is set.

## Tests

- **`unit_tests`** runs every scenario against **both** engines: price and time
  priority, partial fills, cancel/reduce/modify, market orders, every TIF,
  post-only orders, every execution-report status, input validation, and
  regression tests for the bugs fixed in this version.
  Every templated test runs `FastOrderBook` on a ladder with a negative
  `minPrice`; FAK/FOK/GFD scenarios run for both sides; the invariant checker is
  tested by corrupting each engine's private state on purpose.
- **`differential_test`** is a randomized fuzz test. It applies random operations
  in lockstep to both engines and to an independent brute-force oracle:
  well-formed orders, post-only orders (and invalid post-only FAK/FOK), reused
  ids, duplicate and zero-quantity orders, sweeps, cancels, reduces, modifies and
  day rolls. After every operation it compares trades (including sequence
  numbers), accept/reject decisions and exception types, `lastExecution()`,
  best prices, depth, the full per-order queues and `findOrder`, and runs
  `checkInvariants()` on both engines. Workload profiles cover a wide ladder, a
  narrow band, ladder edges and 64-bit word boundaries, a 2-level ladder, heavy
  churn, a deep passive book, huge quantities and 10^6/10^7-tick ladders, each at
  a random price offset (including the edges of the +/-(2^62-1) price domain).
  `differential_test --list` shows the profiles; `--profile P --seeds N --ops M`
  sizes a run. A failure prints the seed and a ready-to-run
  `replay: differential_test --profile P --ops M --seed X -v` line.
- **`alloc_failure_test`** replaces the global `operator new` to make every
  allocation of scripted calls fail in turn, and checks that both books stay
  consistent (and that `FastOrderBook` is unchanged, strong guarantee). It also
  checks that cancel/reduce/day rolls and in-place modifies never allocate, that
  bad `FastOrderBook` ladders are rejected before allocating, and that depth
  queries allocate only what they return.
- **`torn_touch_test`** (ctest `torn_touch`) runs a writer thread against a reader
  thread polling `publishedTouch()`, and fails if the reader ever sees a crossed
  pair or one the book was never in. It is written to run under ThreadSanitizer.
- **`perf_one_sided`** (Release builds only, ctest label `perf`) guards against
  the old empty-side bitmap rescan with generous time bounds.
- **CLI golden transcripts** (`tests/cli/`, ctest `cli_<case>`, `make check-cli`)
  feed scripted input to `orderbook_cli` with `NO_COLOR=1` and compare the
  output with checked-in expected files, for `--fast` and `--classic`, plus exit
  codes and messages for bad arguments: id reuse with `--max-order-id 5`, strict
  id parsing, exact prices and column widths, huge quantities and the
  level-overflow rejection, CRLF input and a missing final newline, `modify`,
  `post` and `last`, and two 2,000-command random scripts (the second with
  post-only orders and modifies) whose output must be identical on both engines.
  See `tests/cli/README.md` for the case format.
- **`benchmark`** (not part of the test suite, apart from a short smoke run)
  replays deterministic workloads (`mix`, `churn`, `sweep`, `fok`, `mixwide`,
  `sparse`, `onesided`) against both engines, reports throughput and per-op
  latency percentiles, and aborts if the engines' result checksums differ. See
  the header of `bench/benchmark.cpp` for A/B (interleaved) comparisons.

## License

MIT, see [LICENSE](LICENSE).
