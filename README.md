# Limit Order Book — matching engine, with and without a pool allocator

A small single-instrument limit order book with price-time priority matching,
built twice:

- **v1** — the naive baseline. Every order is its own `new` allocation.
- **v2** — identical logic and API, but orders come from a pre-allocated pool
  with a free list. No `new` or `malloc` once trading starts.

The two are benchmarked against the same fixed, seeded sequence of operations
to isolate what removing per-order heap allocation is actually worth.

**Headline: v2 is ~13% faster in throughput and ~12% faster at the median,
from a change that touches four lines of the matching engine.**

---

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/lob_benchmark            # 200,000 operations (default)
./build/lob_benchmark 500000     # or pass your own operation count
```

Compiled with **`-O3 -DNDEBUG`** (set in `CMakeLists.txt`; the build defaults to
`Release` if you don't pass `CMAKE_BUILD_TYPE`). C++17, no external
dependencies. Google Benchmark isn't installed on this machine, so the harness
is a manual `std::chrono` one — which also gave direct control over the
percentile measurement, and that turned out to matter (see *Measurement notes*).

---

## What the book does

Single instrument. Integer tick prices, integer quantities — no floating point,
because `0.1` isn't representable in binary and "same price" comparisons would
become unreliable.

- `add_order(id, side, price, quantity)` — matches against the opposite side as
  far as the limit price allows, then rests any remainder.
- `cancel_order(id)` — removes a resting order; returns `false` if the id is
  unknown (already filled, already cancelled, never existed).
- `last_trades()` — executions produced by the most recent `add_order`.

**Price priority**: `std::map<Price, Level>` keeps price levels sorted, so the
best price is just one end of the map. Both sides use the *same* ascending map
type — bids simply read the best level from the back (`std::prev(end())`) and
asks from the front (`begin()`). One type for both sides means the matching loop
is a single function instead of two near-identical copies or a template.

**Time priority**: each price level is a `std::deque` of orders. `push_back` for
arrivals, `pop_front` for fills — that's FIFO.

**Trade price**: always the maker's (resting order's) price. The resting order
set the terms; the taker accepted them.

`std::unordered_map<OrderId, Location>` records which side and price each
resting order is at, so `cancel_order` doesn't scan the whole book.

---

## v1 vs v2 — what actually changed

Everything is deliberately identical except where `Order` objects come from:

| | v1 | v2 |
|---|---|---|
| Level container | `std::deque<std::unique_ptr<Order>>` | `std::deque<Order*>` |
| Allocate an order | `std::make_unique<Order>(...)` → `operator new` → `malloc` | `pool_.construct(...)` → pop free list + placement new |
| Free an order | `unique_ptr` destructor → `operator delete` → `free` | `pool_.destroy(...)` → destructor + push free list |
| Price levels | `std::map` | `std::map` (**unchanged**) |
| FIFO within level | `std::deque` | `std::deque` (**unchanged**) |
| Id index | `unordered_map` | `unordered_map` (**unchanged**) |
| Matching logic | — | byte-for-byte the same |

The four changed lines in the engine are marked `OPTIMIZATION POINT 1..4` in
[order_book_v2.hpp](include/order_book_v2.hpp) and
[order_book_v2.cpp](src/order_book_v2.cpp).

Note what v2 deliberately does **not** do: no `index_.reserve()`, no
`trades_.reserve()`. Both are easy wins, but v1 doesn't do them either. The rule
was that order allocation is the *only* difference, so any measured gap has
exactly one possible cause. Those are listed under *Next steps* instead.

The benchmark verifies this before timing anything: it replays the op stream
through both books simultaneously and asserts that every trade (taker, maker,
price, quantity), every cancel result, and the open-order count match at every
step. A faster book that produces different fills is a bug, not an optimisation.

---

## Why the pool allocator is faster

Calling `new` per order is expensive for reasons that have nothing to do with
the order:

1. **malloc does real work.** It picks a size class, walks internal free bins,
   and may split or coalesce blocks. Branchy and unpredictable.
2. **malloc is thread-safe.** It takes a lock, or at minimum touches a
   per-thread cache with atomics. You pay for that even single-threaded.
3. **malloc can call the kernel.** If the heap needs to grow it's `mmap`/`brk` —
   a syscall in the middle of the hot path.
4. **malloc scatters addresses.** Consecutive orders land on unrelated cache
   lines, so every access risks a cache miss.

The pool fixes all four. It takes one big block at construction; after that,
allocation is "unlink the head of a list" and deallocation is "relink it at the
head". No locks, no size classes, no syscalls, and every order lives inside one
contiguous region the hardware prefetcher can work with.

There's a fifth benefit that shows up in the numbers: **freeing pushes onto the
front of the list, so the very next allocation gets that same address back —
still hot in L1 cache, because we were just writing to it.** `malloc` gives no
such guarantee.

The cost is fixed capacity, decided at startup. That's exactly the trade a
trading system wants: size for your worst case at boot, then never touch the
allocator again.

### The free list costs zero extra memory

A slot is only ever in one of two states — holding a live `Order`, or sitting on
the free list. Those states never overlap in time, so the two uses share the
same bytes via a union:

```cpp
union Slot {
    T     object;      // when live
    Slot* next_free;   // when free
};
```

That's why there's no separate array of indices or pointers anywhere in
[pool_allocator.hpp](include/pool_allocator.hpp).

---

## Benchmark results

**Workload**: 200,000 operations, `mt19937` seed 42, ~20% cancels. Prices are
normally distributed around a mid of 10,000 (σ = 8 ticks) so orders genuinely
cross and the matching path is exercised, not just insertion. Cancel targets are
drawn from a ring of the 1,024 most recently submitted ids, so some cancels miss
because the order already filled — realistic, and deterministic for both books.

**Machine**: Apple M2 Pro, macOS 26.5.1, Apple clang 17.0.0, `-O3 -DNDEBUG`.
Median of 5 consecutive runs on an otherwise idle machine.

| Metric | v1 (`new`/`delete`) | v2 (pool) | Change |
|---|---:|---:|---:|
| Throughput (ops/sec) | 9,542,080 | 10,813,807 | **+13.3%** |
| Mean latency (ns/op) | 104.8 | 92.5 | **−11.7%** |
| p50 (ns/op) | 93 | 83 | **−10.8%** |
| p90 (ns/op) | 148 | 132 | **−10.8%** |
| p99 (ns/op) | 223 | 210 | −5.8% *(marginal)* |
| p99.9 (ns/op) | ~300–690 | ~330–670 | *not separable* |
| Worst single op (ns) | ~85,000–92,000 | ~85,000–104,000 | *not separable* |

Throughput, mean, p50 and p90 reproduced tightly — v2 won all 5 runs on every
one of those rows, and the run-to-run spread was far smaller than the gap
between versions.

Two honest caveats:

**Absolute numbers drift by a few percent between sittings** depending on
thermal and background state — an earlier set on the same machine read
9.97M/11.26M ops/sec rather than 9.54M/10.81M. The *ratio* is the stable
quantity (+12.9% then, +13.3% now), which is why the comparison is run
back-to-back in a single process rather than compared against numbers recorded
on another day.

**p99 and beyond are at or past the noise floor, and I've labelled them that way
rather than picking a flattering run.** p99 favoured v2 in four of five runs but
showed +22% in the fifth; p99.9 swung from −52% to +111%. That far into the
distribution you're measuring OS scheduling, page faults and interrupts on an
unpinned laptop, not the allocator. Core pinning is what would fix it, and it's
out of scope here. The ~85 µs worst case is roughly 900× the median — that's a
descheduling event, and it hits both versions equally.

Correctness is checked before any of this: the equivalence pass replays the
stream through both books in lockstep and compares every trade, and it also
verifies the pool's slots-in-use equals the open-order count at the end, which
catches a leaked or double-freed slot.

**Why ~13% and not 10×?** Because the pool only removes allocation, and
allocation is one part of the work. Every operation still does a `std::map`
lookup (pointer-chasing a red-black tree), an `unordered_map` hash and probe,
and deque manipulation — all untouched. ~13% from changing four lines is a good
return; the remaining cost is in the data structures, which is where the next
optimisation would go.

---

## Measurement notes

Three things the harness does deliberately:

**Throughput is the best of 5 repetitions, not the mean.** Noise on a machine
like this only ever makes things slower, never faster, so the fastest run is the
one least disturbed by the scheduler.

**The percentile rows time batches of 16 operations and divide, rather than
timing each operation.** This clock ticks every ~41.67 ns and one operation
takes ~100 ns, so per-operation measurements come back as 1, 2 or 3 ticks and
nothing in between. A per-op p50 measured that way is really just "which tick
bucket did most operations land in" — it snapped between 42 and 83 ns from run
to run and was useless for seeing a ~11 ns improvement. Timing 16 at a time
spreads the quantisation error across the batch. (This is why the first version
of this benchmark reported a p50 "improvement" of −49% on one run and +0% on the
next; both were artefacts.)

**The worst-op row is still timed per operation**, because batching averages
individual spikes away. At ~85 µs a spike spans thousands of ticks, so
quantisation doesn't matter there.

Also: `steady_clock`, not `high_resolution_clock` — the latter is allowed to
alias `system_clock`, which can jump backwards when NTP adjusts the wall clock.
And every replay accumulates a checksum of traded quantity that gets printed,
because at `-O3` a compiler is allowed to delete work it can prove has no
observable effect.

The pool uses a union and a `reinterpret_cast`, so it was checked under
UndefinedBehaviorSanitizer:

```sh
clang++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=undefined \
  -fno-sanitize-recover=all -Iinclude \
  src/order_book_v1.cpp src/order_book_v2.cpp benchmark/main.cpp -o lob_ubsan
```

Clean — no diagnostics, and no warnings under `-Wall -Wextra`.
(AddressSanitizer hangs on this particular macOS 26 / clang 17 install, even on
a hello-world, so it wasn't usable here.)

---

## Layout

```
include/order_types.hpp      Order, Trade, Side, integer price/quantity types
include/pool_allocator.hpp   the pool + free list (the interesting bit)
include/order_book_v1.hpp    naive baseline
src/order_book_v1.cpp
include/order_book_v2.hpp    pool-allocated version
src/order_book_v2.cpp
benchmark/main.cpp           workload generation, equivalence check, timing
CMakeLists.txt
```

`Order` is shared by both versions on purpose: both store the same 24 bytes, and
only the memory's origin differs. Identical layout is what makes the comparison
a test of the allocator and nothing else.

---

## Next steps (not done here, deliberately)

- `reserve()` the id index and trade vector at startup — same "pay at boot"
  idea, applied to the containers this project left alone.
- Replace `std::map` price levels with a flat array indexed by tick offset.
  Price levels near the touch are dense; a red-black tree lookup is pointer
  chasing for something an array indexes in one instruction. This is almost
  certainly the bigger remaining win.
- Intrusive doubly-linked list per level, so `cancel_order` is O(1) instead of
  scanning the price level.
- Pin the benchmark to a core to make the tail percentiles meaningful.
