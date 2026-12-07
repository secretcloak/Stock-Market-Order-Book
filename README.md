# Stock Market Order Book

A limit order book and matching engine for a single instrument, written in C++20.
It has two interchangeable engines that implement exactly the same rules, an
interactive terminal front-end, and tests that check the two engines against
each other and against an independent oracle.

- `OrderBook` is the reference engine: `std::map` price levels and `std::list`
  queues, simple enough to check by reading it.
- `FastOrderBook` is the optimized engine: an array ladder over a fixed price
  range, an intrusive order pool and occupancy bitmaps. It is 4-10x faster on
  most benchmark workloads (see [Benchmarks](#benchmarks)).

On every input that both accept, the two engines produce the same trades
(including sequence numbers), the same accept/reject decisions and exception
types, the same execution reports, the same depth and the same per-order
queues. The differential fuzz test checks this after every operation.

## Contents

- [Features](#features)
- [Example](#example)
- [The two engines](#the-two-engines)
- [API reference](#api-reference)
- [Limits](#limits)
- [Errors and exception guarantees](#errors-and-exception-guarantees)
- [Threads and the published touch](#threads-and-the-published-touch)
- [Copy and move](#copy-and-move)
- [Layout](#layout)
- [Building](#building)
- [Interactive CLI](#interactive-cli)
- [Tests](#tests)
- [Continuous integration](#continuous-integration)
- [Benchmarks](#benchmarks)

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
  | `FillOrKill` | fills completely right now, or is killed without touching the book |
  | `GoodForDay` | rests like GTC, but is canceled by `advanceToNextDay()` |

  There is no clock inside the engines: the owner calls `advanceToNextDay()`
  when it decides a day has ended.
- **Post-only (maker-only) orders** through `OrderOptions{.postOnly = true}`. A
  post-only order that would trade on arrival is not entered at all
  (`RejectedPostOnly`); otherwise it rests and keeps the flag. Reject-only: the
  price is never adjusted.
- **Order management:** cancel, reduce in place (keeps queue priority), and
  `modifyOrder` (cancel-replace with the usual priority rules).
- **Execution reports:** `lastExecution()` says what the last accepted
  submission did: status plus filled, rested and canceled quantity.
- **Market data:** best bid and ask, spread, aggregated depth per price level.
- **Per-order (L3) view:** `findOrder`, `forEachOrder` and `orders` show every
  resting order in matching order.
- **Self-check:** `checkInvariants()` verifies every internal invariant
  (`R1`-`R8` for `OrderBook`, `F1`-`F10` for `FastOrderBook`) and throws
  `std::logic_error` naming the first one broken. Building with
  `ORDERBOOK_CHECK_INVARIANTS` runs it after every mutating call.
- **Strict validation:** every rejected call leaves the book untouched; see
  [Errors](#errors-and-exception-guarantees).
- Prices are integer ticks (for example cents), never floating point.

## Example

```cpp
#include "orderbook/fast_order_book.h"
using namespace orderbook;

// Prices are integer ticks (here cents) in [1, 1'000'000); pool room for
// 10'000 orders up front; ids below 100'000.
FastOrderBook book("ACME", 1, 1'000'000, 10'000, 100'000);

(void)book.addLimitOrder(1, Side::Sell, 10'050, 100);
(void)book.addLimitOrder(2, Side::Sell, 10'060, 50, OrderOptions{.postOnly = true});

// Immediate-or-cancel buy: takes the 100 at 100.50 and drops the other 20.
for (const Trade& t : book.addLimitOrder(3, Side::Buy, 10'055, 120, TimeInForce::FillAndKill)) {
    // t.restingOrderId == 1, t.incomingOrderId == 3, t.price == 10'050,
    // t.quantity == 100, t.sequence == 4 (orders 1-3 used sequences 1-3)
}
const ExecutionReport& r = book.lastExecution();
// r.status == ExecutionStatus::Canceled, r.filled == 100, r.rested == 0, r.canceled == 20

// Cancel-replace at a new price: order 2 loses time priority. (Had the new
// price crossed the bid, the post-only order would have been rejected.)
auto trades = book.modifyOrder(2, 10'058, 50);   // engaged, no trades
// book.findOrder(2)->price == 10'058, *book.bestAsk() == 10'058
```

`OrderBook` has the same API (the trade results are `std::vector<Trade>`
instead of a span). `[[nodiscard]]` is on every trade-returning call, hence
the `(void)` casts.

## The two engines

| | `OrderBook` (reference) | `FastOrderBook` (optimized) |
|---|---|---|
| Price levels | `std::map` (bids high to low, asks low to high) | array ladder over a fixed `[minPrice, maxPrice)` range, one bitmap per side |
| Orders at a level | `std::list` FIFO | intrusive list in a pre-allocated pool; no allocation in steady state |
| Best bid/ask | `map::begin()` | exact best index per side, kept up to date on every change |
| Prices accepted | the whole price domain `[kMinValidPrice, kMaxValidPrice]` | the ladder `[minPrice, maxPrice)`, which lies inside the domain |
| Order ids | any `uint64_t` | `< maxOrderId` (a direct-indexed table) |
| Trades returned as | `std::vector<Trade>` | `std::span<const Trade>`, valid until the next call on the book |
| `modifyOrder` returns | `std::optional<std::vector<Trade>>` | `std::optional<std::span<const Trade>>` |
| Exception guarantee of add/modify | basic (under `std::bad_alloc`) | strong |
| Copy / move | move-only | neither |
| Extras | | `publishedTouch()`, readable from other threads |

Both satisfy the `orderbook::OrderEngine` concept (`include/orderbook/engine.h`):
the same members with the same `[[nodiscard]]`/`noexcept`, and trade results
as a contiguous range of `Trade`. The CLI, the tests and the benchmark are
written once as templates constrained by it, so an API drift in one engine
fails to compile. Both `static_assert` the concept.

## API reference

The full contracts are in the headers (`order_book.h` documents each call,
`fast_order_book.h` lists the differences). In short:

**Submitting orders**

- `addLimitOrder(id, side, price, qty, tif = GoodTillCancel)` and
  `addLimitOrder(id, side, price, qty, OrderOptions{.tif, .postOnly})`: match
  against the opposite side wherever prices cross, then handle the remainder
  according to the TIF. A FillOrKill is checked for full liquidity before
  anything is touched.
- `addMarketOrder(id, side, qty)`: matches at any price; the remainder is
  dropped.
- **Post-only:** a post-only buy at or above the best ask (or sell at or below
  the best bid) returns no trades, leaves the book untouched and reports
  `RejectedPostOnly`. Post-only with FillAndKill or FillOrKill throws
  `std::invalid_argument`.

**Changing and removing orders**

- `modifyOrder(id, newPrice, newQuantity)` (cancel-replace). `newQuantity` is
  the new open (leaves) quantity, not a FIX-style total that counts earlier
  fills; side, TIF and the post-only flag are kept.
  - Same price and a quantity that does not grow: updated in place, keeps its
    sequence number and queue position, returns no trades.
  - Anything else loses priority: the order gets a new sequence number and is
    matched like a new incoming order with the same id (it may trade); the
    remainder rests at the back of its level.
  - An id that is not resting returns `std::nullopt` and changes nothing.
  - A post-only order moved to a crossing price is not modified: the result is
    an engaged optional with no trades and the report says `RejectedPostOnly`.
- `cancelOrder(id)` returns false for an unknown id.
- `reduceOrder(id, newQuantity)` shrinks a resting order in place and keeps its
  priority. It returns false for an unknown id, for a quantity that does not
  strictly decrease the order, and for `newQuantity == 0` (use `cancelOrder`).
- `advanceToNextDay()` cancels every resting GoodForDay order and returns how
  many it pruned.
- Once an order has filled or been canceled, its id can be reused.

**Execution reports**

`lastExecution()` returns an `ExecutionReport` for the last accepted
`addLimitOrder`, `addMarketOrder` or `modifyOrder` (status `None` before the
first): the id, a status, and the `filled`, `rested` and `canceled`
quantities, which always add up to the submitted quantity (for a modify, the
new quantity).

| status | meaning |
|---|---|
| `Resting` | nothing traded, everything rests |
| `PartiallyFilled` | some traded, the remainder rests |
| `Filled` | everything traded |
| `Canceled` | nothing rests and the order was not killed: a FillAndKill or market remainder |
| `Killed` | a FillOrKill that could not fill completely; nothing changed |
| `RejectedPostOnly` | a post-only order or modify that would have crossed; nothing changed |

A call that throws, a `modifyOrder` that returns `nullopt`, cancel, reduce,
`advanceToNextDay` and the queries leave the report unchanged.

**Sequence numbers.** `Trade::sequence` and `Order::sequence` come from one
counter per book, shared by order arrivals and trades. It is strictly
increasing but not contiguous from the point of view of either stream alone,
and both engines assign exactly the same numbers. A rejected call, a killed
FillOrKill and a rejected post-only order consume none.

**Market data and the L3 view**

- `bestBid()`, `bestAsk()`, `spread()` (`std::nullopt` for an empty side),
  `bidLevels(depth)` / `askLevels(depth)` (aggregated depth, best price first),
  `orderCount()`, `currentDay()`, `symbol()`.
- `findOrder(id)`: a copy of the resting order (with its remaining quantity),
  or `std::nullopt`.
- `forEachOrder(side, f)`: calls `f(const Order&)` for every resting order of
  one side in matching order (best price first, FIFO within a price). `f`
  must not modify the book.
- `orders(side, n)`: the first `n` orders of that traversal, copied.
- `FastOrderBook` also has `minPrice()`, `maxPrice()` and `maxOrderId()`.

## Limits

- **Price domain.** Both engines accept only prices in
  `[kMinValidPrice, kMaxValidPrice]` = +/-(2^62-1) ticks (about +/-4.6e18). So
  `spread()` can never overflow, and `FastOrderBook::kNoPrice` (INT64_MIN,
  "empty side" in the published touch) is never a real price. A
  `FastOrderBook` ladder must lie inside the domain.
- **Per-level quantity.** A GoodTillCancel or GoodForDay order is rejected with
  `std::overflow_error` when the orders already resting on the same side at its
  price plus its own quantity would exceed 2^64-1. Only the own side counts.
  FillAndKill, FillOrKill and market orders never rest and are never rejected
  by this rule. So every level total and depth figure is exact; quantities
  themselves can use the whole `uint64_t` range.
- **`FastOrderBook` sizes.** The constructor
  `FastOrderBook(symbol, minPrice, maxPrice, expectedOrders = 4096, maxOrderId = 1'000'000)`
  allocates everything up front:
  - the ladder: about 24 bytes per price level plus 2 bits (one bitmap bit per
    side), so the CLI's 999,999-level ladder takes about 24 MB;
  - the id table: 4 bytes per id below `maxOrderId`;
  - the order pool: 64 bytes (one cache line) per order, `expectedOrders`
    reserved.

  A ladder can have at most INT32_MAX levels and the pool at most INT32_MAX
  slots. The constructor throws `std::invalid_argument`, before allocating
  anything, for an empty or too wide ladder, a ladder outside the price domain,
  or `expectedOrders` above the slot limit. An order that would rest when the
  pool is already full throws `std::length_error`.
- **`expectedOrders` is the latency knob.** The pool grows past
  `expectedOrders` when needed, but growing copies the whole arena (tens of
  milliseconds at a million resting orders). Size it for the expected peak if
  latency matters.

## Errors and exception guarantees

**Validation never mutates the book.** Every check runs before anything
changes, so a call that throws a validation error leaves the book, the next
sequence number and `lastExecution()` exactly as they were. For
`std::bad_alloc`, see the table below: `FastOrderBook` still gives that strong
guarantee, `OrderBook` only the basic one.

`addLimitOrder` / `addMarketOrder` check, in this order:

1. `std::out_of_range`: the price is outside the domain (`OrderBook`) or the
   ladder (`FastOrderBook`); then, for `FastOrderBook`, `id >= maxOrderId`.
2. `std::invalid_argument`: quantity 0, an id that is still resting, or
   post-only with FillAndKill / FillOrKill.
3. `std::overflow_error`: the per-level quantity rule above.
4. `std::length_error` (`FastOrderBook` only): the pool is full.

`modifyOrder` checks the price (`std::out_of_range`), then `newQuantity == 0`
(`std::invalid_argument`), then whether the id rests (`std::nullopt`, not an
error; for `FastOrderBook` an id at or above `maxOrderId` is simply not
resting), then, only when the order loses priority, the per-level rule at the
new price, not counting the order itself (`std::overflow_error`).

| operation | guarantee |
|---|---|
| `cancelOrder`, `reduceOrder`, `advanceToNextDay` | `noexcept` in both engines; `FastOrderBook`'s never allocate |
| queries, `findOrder`, `lastExecution` | `noexcept`, except `bidLevels` / `askLevels` / `orders`, which allocate their result |
| `FastOrderBook::addLimitOrder` / `addMarketOrder` / `modifyOrder` | **strong**: if they throw, including `std::bad_alloc` while growing the pool, nothing changed. All growth happens before the first change. |
| `OrderBook::addLimitOrder` / `addMarketOrder` / `modifyOrder` | validation errors leave the book untouched; under `std::bad_alloc` only the **basic** guarantee: the book stays consistent (`checkInvariants()` passes), but the trades of the failed call may have happened and are lost, and a modified order may be gone |
| `checkInvariants` | throws `std::logic_error` only when the book is corrupt |

The two engines are not required to behave identically when memory runs out.

## Threads and the published touch

Neither engine is thread-safe for mutation: each book is meant to be owned by
one matching thread (the usual one-thread-per-symbol design, so there is no
lock anywhere).

The one exception is `FastOrderBook`'s published touch. While the owning thread
mutates the book, any other thread may call:

- `publishedTouch()`: a consistent `{bid, ask}` pair that the book was really
  in after some call. It is a seqlock in its own cache line: lock-free for the
  writer, and a reader retries while a publication is in progress.
- `publishedBestBid()` / `publishedBestAsk()`: each one is a fresh single
  atomic load, but two separate calls are not consistent with each other. Use
  `publishedTouch()` whenever you need both sides.

An empty side reads as `FastOrderBook::kNoPrice`. Nothing else on either engine
may be called concurrently with a mutation.

## Copy and move

- `OrderBook` is **move-only**. A copy would share its `std::list` iterators
  with the source, so copying is deleted. The moves are not `noexcept` (on some
  standard libraries moving a `std::list` allocates).
- `FastOrderBook` is **neither copyable nor movable**: the published touch is
  made of atomics. Construct it in place, or hold it through a
  `std::unique_ptr` if it has to be handed around.

Both are checked with `static_assert` in the unit tests.

## Layout

```
include/orderbook/   public headers: order_book.h (types, OrderBook),
                     fast_order_book.h, engine.h (OrderEngine concept)
src/                 engine implementations
apps/                orderbook_cli.cpp (interactive front-end), cli_format.h
tests/               unit_tests.cpp, differential_test.cpp + fuzz_core.h,
                     alloc_failure_test.cpp, torn_touch_test.cpp, perf_one_sided.cpp
tests/cli/           CLI golden-transcript tests (inputs, expected output, runners)
bench/               benchmark.cpp: throughput and latency benchmark
```

## Building

Requires a C++20 compiler (GCC 10+, Clang 12+, MSVC 2019 16.10+). CI builds
with GCC 13, Clang 18, Apple Clang and MSVC 2022.

**CMake** (any platform, including Visual Studio):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

| option | default | effect |
|---|---|---|
| `ORDERBOOK_WERROR` | `OFF` | warnings are errors (`-Werror`, `/WX`); CI turns it on |
| `ORDERBOOK_CHECK_INVARIANTS` | `OFF` | defines `ORDERBOOK_CHECK_INVARIANTS`: both books run `checkInvariants()` after every mutating call (slow; for debug and fuzz builds) |
| `ORDERBOOK_SANITIZE` | empty | GCC/Clang sanitizers for every target, e.g. `address,undefined` or `thread` (with `-fno-sanitize-recover=all`); ignored on MSVC |
| `ORDERBOOK_BENCH` | `ON` | build `benchmark` and register its smoke test |
| `ORDERBOOK_DIFF_ARGS` | empty | arguments for the `differential_test` CTest run, e.g. `"--seeds 60 --ops 1000"` for unoptimized builds |

Every target is compiled with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion
-Wsign-conversion -Wold-style-cast` (GCC/Clang) or `/W4 /permissive-` (MSVC),
through the `orderbook_warnings` interface target. A sanitizer build, for
example:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_COMPILER=clang++ \
      -DORDERBOOK_SANITIZE=address,undefined -DORDERBOOK_CHECK_INVARIANTS=ON
```

**Make** (g++/clang++ on Linux, macOS, or MSYS2/MinGW on Windows, where you
can use `mingw32-make`), with the same warning flags:

```sh
make              # builds build/orderbook_cli, the test programs and benchmark
make test         # every test program, the CLI transcript tests and a benchmark smoke run
make check-cli    # only the CLI golden-transcript tests
make check-ubsan  # UBSan (trap mode) + _GLIBCXX_ASSERTIONS + invariants, in build-ubsan/
make bench        # the full benchmark (BENCH_ARGS="mix 7 1 nolat" to choose)
make run          # starts the CLI

make CHECK_INVARIANTS=1 ...     # per-call invariant checks
make WERROR=1 ...               # warnings are errors
make BUILD=build-dbg CXXFLAGS="-std=c++20 -O0 -g" ...   # another build dir and flags
make test DIFF_ARGS="--seeds 60 --ops 1000"             # a smaller differential run
```

The compiler command line (`CXX`, `CPPFLAGS`, `CXXFLAGS`, so also
`CHECK_INVARIANTS` and `WERROR`) is recorded in `$(BUILD)/.flags`; when it
changes, everything in that build directory is rebuilt, so switching modes in
one directory never reuses objects built with other flags. Use a separate
`BUILD=` directory to keep several configurations built side by side.

**MinGW and sanitizers.** MinGW GCC ships no sanitizer runtimes (no ASan),
but UBSan in trap mode needs none: any undefined behaviour stops the program
with an illegal instruction. `make check-ubsan` does exactly that; by hand:

```sh
mingw32-make BUILD=build-san CXXFLAGS="-std=c++20 -O1 -g -fsanitize=undefined \
    -fsanitize-undefined-trap-on-error -D_GLIBCXX_ASSERTIONS -DORDERBOOK_CHECK_INVARIANTS"
build-san/unit_tests && build-san/differential_test --seeds 500 --ops 800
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
engine throws on (printed as `rejected: <reason>` with no `order #id` echo,
e.g. a price outside the ladder) uses no id. A killed FillOrKill order and a
post-only order that would cross are different: the engine accepted the call,
so they are echoed with their `#id` (then `rejected -- ...`) and use that id up.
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
modify <id> <price> <qty>  cancel-replace a resting order (see modifyOrder)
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

`ctest` (or `make test`) runs:

- **`unit_tests`**: every scenario against **both** engines (templated over
  `OrderEngine`): price and time priority, partial fills, cancel, reduce and
  modify (priority, validation, crossing, id reuse), market orders, every TIF on
  both sides, post-only orders, every execution-report status, sequence
  numbers, input validation and error precedence, the price domain and level
  overflow, `static_assert`s for copy/move/`noexcept`, and regression tests for
  the fixed bugs. `FastOrderBook` runs on a ladder with a negative `minPrice`.
  The invariant checker is tested by corrupting each engine's private state on
  purpose.
- **`differential_test`**: a randomized fuzz test. It applies random
  operations in lockstep to both engines and to an independent brute-force
  oracle, and after every operation compares trades (including sequence
  numbers), accept/reject decisions and exception types, `lastExecution()`,
  best prices, depth, the full per-order queues and `findOrder`, and runs
  `checkInvariants()` on both engines. See below.
- **`alloc_failure_test`**: replaces the global `operator new` to make every
  allocation of scripted calls fail in turn, and checks that both books stay
  consistent, that `FastOrderBook` is unchanged (strong guarantee) and that
  `lastExecution()` never changes. It also checks that cancel, reduce, day rolls
  and in-place modifies never allocate, that bad `FastOrderBook` ladders are
  rejected before allocating, and that depth queries allocate only what they
  return.
- **`torn_touch`** (`torn_touch_test`): a writer thread changes the book while a
  reader thread polls `publishedTouch()`; the test fails if the reader ever
  sees a crossed pair or one the book was never in. It is meant to run under
  ThreadSanitizer, as CI does.
- **`perf_one_sided`** (Release builds only, label `perf`): guards against the
  old empty-side bitmap rescan with generous time bounds.
- **`cli_<case>`** (`make check-cli`): CLI golden transcripts in `tests/cli/`.
  Scripted input goes to `orderbook_cli` with `NO_COLOR=1` and the output is
  compared with checked-in files, for `--fast` and `--classic`, plus exit codes
  and messages for bad arguments. See `tests/cli/README.md`.
- **`benchmark_smoke`**: a short benchmark run that fails if the two engines'
  result checksums differ (skipped in invariant-checking builds).

**Fuzz profiles.** `differential_test --list` shows them; each runs at a random
price offset, including the edges of the +/-(2^62-1) domain:

| profile | workload |
|---|---|
| `wide` | uniform prices over a 20,000-tick ladder |
| `narrow` | +/-5 ticks around a random-walk mid: deep queues |
| `edge` | 130 levels; 60% of prices on ladder edges and 64-bit word boundaries |
| `tiny` | a 2-level ladder |
| `churn` | 256 levels, 20% cancels, 15% reduces, 10% modifies |
| `deep` | a passive book of thousands of orders; the pool grows |
| `bigqty` | 10 levels, quantities up to 2^62, 1% near 2^63 (level-overflow rejects) |
| `wideladder` | 10^6 and 10^7-tick ladders, mostly one-sided |

The profiles mix well-formed orders of every TIF, post-only orders (and
invalid post-only FAK/FOK), reused and duplicate ids, zero quantities,
out-of-range prices, sweeps, cancels, reduces, modifies and day rolls.

```sh
differential_test                               # every profile at its CI size (about a minute in Release)
differential_test --profile churn --seeds 5000 --ops 3000 --start 42
differential_test --time-budget 600             # stop starting new seeds after 10 minutes
ORDERBOOK_FUZZ_START=12345 differential_test    # another seed range
```

Seed number `s` of a run is `splitmix64(start + s)`, so every run is
reproducible. A failure exits with status 1 and prints the seed and a replay
command:

```
FAIL seed=<X> profile=<p> op#<i> <op> <reason>
  replay: differential_test --profile <p> --ops <M> --seed <X> -v
```

`--seed X` runs exactly that seed, `-v` prints every operation, and
`--full-scan` adds the O(levels) part of `FastOrderBook::checkInvariants`
after every operation.

## Continuous integration

`.github/workflows/ci.yml` runs on every push and pull request:

- **Matrix:** Linux GCC and Clang (Debug and Release), macOS Apple Clang
  (Release), Windows MSVC (Debug and Release). All with
  `ORDERBOOK_WERROR=ON`; Debug builds also use `ORDERBOOK_CHECK_INVARIANTS=ON`
  and a smaller differential run.
- **Sanitizers** (Clang, RelWithDebInfo, invariants on): ASan+UBSan over the
  whole suite, and TSan over `torn_touch` and the unit tests.
- **libstdc++ debug mode** (GCC, `-D_GLIBCXX_DEBUG -D_GLIBCXX_ASSERTIONS`,
  invariants on): checked iterators and containers.
- **Benchmark smoke:** `benchmark all 1 0.05 nolat` on a Release build;
  checksums only, no timing.

Nightly (and on demand through `workflow_dispatch`, where the seed and
operation counts can be changed), a long fuzz runs every profile in its own
job with `--seeds 20000 --ops 5000`, a different seed range each night (the
run number picks `--start`) and a 4-hour budget per profile. A failing job
uploads its log, which contains the replay line.

## Benchmarks

```sh
build/benchmark [workload|all] [reps] [opsScale] [opts]   # default: all 5 1
build/benchmark mix 7 1 nolat                               # one workload, no latency pass
```

The benchmark replays the same deterministic op stream (1,000,000 ops per
workload at scale 1) against both engines, reports the median and best
throughput of `reps` runs and, on x86-64, per-op latency percentiles, and
exits with status 3 if the engines' result checksums differ. Workloads: `mix`
(adds near the touch, cancels, market orders), `churn` (add/cancel without
trades), `sweep` (orders that take many levels), `fok` (FillOrKill sized
around the available liquidity), `mix-wide`, `sparse-wide` (a few levels
scattered over a 10^6-tick ladder) and `onesided-wide`. On the command line
the last three can be given either as printed or as `mixwide`, `sparse` and
`onesided`.

Measured on this repository's development machine: Intel Core i5-7300U
(2 cores, 2.6 GHz base, laptop), Windows 11, GCC 16.1 (MSYS2 UCRT64),
`-std=c++20 -O2`, `benchmark all 5 1 nolat`, median of 5 runs, in million
operations per second:

| workload | timed ops | `OrderBook` | `FastOrderBook` | speedup |
|---|---:|---:|---:|---:|
| `mix` | 1,000,000 | 1.35 | 8.82 | 6.5x |
| `churn` | 1,000,000 | 2.18 | 16.34 | 7.5x |
| `sweep` | 500,500 | 1.79 | 15.25 | 8.5x |
| `fok` | 1,000,000 | 3.01 | 13.53 | 4.5x |
| `mix-wide` | 1,000,000 | 1.34 | 8.96 | 6.7x |
| `sparse-wide` | 1,000,000 | 1.99 | 1.89 | 0.95x |
| `onesided-wide` | 250,000 | 2.59 | 26.40 | 10.2x |

`sparse-wide` is the case the array ladder is worst at: after the best level
empties, finding the next one scans the bitmap word by word across a mostly
empty ladder, so `FastOrderBook` is no faster than `std::map` there.

**Measurements are noisy.** On a laptop, unpinned medians can swing by 2x
between rounds. For an A/B comparison, build both versions, interleave the two
binaries over several rounds, pin each run to one core at high priority (Linux:
`taskset -c 2 nice -n -5 ./benchmark ...`; Windows `cmd`:
`start /b /wait /high /affinity 4 benchmark.exe ...`), and compare the median
of the per-round medians. Use `fastonly` / `refonly` to time one engine. The
header of `bench/benchmark.cpp` describes the method.

## License

MIT, see [LICENSE](LICENSE).
