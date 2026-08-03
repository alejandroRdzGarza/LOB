// Benchmark harness: replays one fixed, seeded sequence of operations against
// OrderBookV1 and OrderBookV2 and reports throughput and per-operation latency.
//
// Google Benchmark is not installed on this machine, so this is the manual
// std::chrono harness. It also gives us direct control over the percentile
// measurement, which Google Benchmark does not report out of the box.

#include "order_book_v1.hpp"
#include "order_book_v2.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
// steady_clock, not high_resolution_clock: high_resolution_clock is allowed to
// be an alias for system_clock, which can jump backwards when NTP adjusts the
// wall clock. steady_clock never goes backwards, which is what you want for
// measuring durations. On libc++/macOS they happen to be the same clock anyway.

struct Op {
    enum class Kind : std::uint8_t { Add, Cancel };
    Kind        kind;
    lob::Side   side;
    lob::Price  price;
    lob::Quantity quantity;
    lob::OrderId  id;      // id to add, or id to cancel
};

// ---------------------------------------------------------------------------
// Workload generation
// ---------------------------------------------------------------------------

// One fixed seed, one fixed sequence, replayed identically against both books.
// Nothing random happens during a timed run.
std::vector<Op> generate_ops(std::size_t count, std::uint32_t seed) {
    std::mt19937 rng(seed);

    // Prices cluster tightly around a mid so that orders actually cross and we
    // exercise the matching path, not just the insert path.
    constexpr lob::Price kMid = 10'000;
    std::normal_distribution<double> price_offset(0.0, 8.0);
    std::uniform_int_distribution<int>  quantity_dist(1, 100);
    std::uniform_int_distribution<int>  action_dist(0, 99);
    std::uniform_int_distribution<int>  side_dist(0, 1);

    std::vector<Op> ops;
    ops.reserve(count);

    // Ring of recently submitted ids to draw cancel targets from. Some of those
    // orders will already have been filled by the time the cancel runs, so the
    // cancel misses and returns false. That is realistic and, more importantly,
    // it is deterministic and identical for both books.
    std::vector<lob::OrderId> recent;
    recent.reserve(1024);
    std::size_t recent_cursor = 0;

    lob::OrderId next_id = 1;

    for (std::size_t i = 0; i < count; ++i) {
        const bool do_cancel = (action_dist(rng) < 20) && !recent.empty(); // ~20% cancels

        if (do_cancel) {
            std::uniform_int_distribution<std::size_t> pick(0, recent.size() - 1);
            ops.push_back(Op{Op::Kind::Cancel, lob::Side::Buy, 0, 0, recent[pick(rng)]});
            continue;
        }

        const lob::Side side = (side_dist(rng) == 0) ? lob::Side::Buy : lob::Side::Sell;
        const lob::Price price =
            kMid + static_cast<lob::Price>(price_offset(rng));
        const lob::Quantity quantity =
            static_cast<lob::Quantity>(quantity_dist(rng));

        const lob::OrderId id = next_id++;
        ops.push_back(Op{Op::Kind::Add, side, price, quantity, id});

        if (recent.size() < 1024) {
            recent.push_back(id);
        } else {
            recent[recent_cursor] = id;               // overwrite oldest
            recent_cursor = (recent_cursor + 1) % recent.size();
        }
    }
    return ops;
}

// ---------------------------------------------------------------------------
// Replay drivers
// ---------------------------------------------------------------------------

// A plain function template purely so the driver is not copy-pasted twice. No
// metaprogramming: it just means "Book is whichever of the two classes you
// passed in".
//
// The checksum matters: without consuming the results, an optimising compiler
// is allowed to delete work it can prove has no observable effect.
template <typename Book>
std::uint64_t replay(Book& book, const std::vector<Op>& ops) {
    std::uint64_t checksum = 0;
    for (const Op& op : ops) {
        if (op.kind == Op::Kind::Add) {
            book.add_order(op.id, op.side, op.price, op.quantity);
            for (const lob::Trade& trade : book.last_trades()) {
                checksum += trade.quantity;
            }
        } else {
            checksum += book.cancel_order(op.id) ? 1u : 0u;
        }
    }
    return checksum;
}

// Timed replay, used to build a latency distribution.
//
// WHY BATCHES INSTEAD OF TIMING EACH OPERATION
// --------------------------------------------
// This clock ticks every ~41.67 ns and one operation takes roughly 100 ns. Every
// individual measurement therefore comes back as 1, 2 or 3 ticks and nothing in
// between, so a per-operation p50 is really just "which tick bucket did most
// operations land in" -- it snaps between 42 and 83 from run to run and tells
// you nothing about a 10 ns improvement.
//
// Timing a batch of `batch_size` operations and dividing by the batch size fixes
// that: the batch takes long enough to span many ticks, so the quantisation
// error is spread across the whole batch instead of dominating each sample. We
// give up the ability to see one individual slow operation -- a single spike now
// gets averaged over its batch -- which is why the raw per-operation maximum is
// still measured separately below.
template <typename Book>
std::uint64_t replay_batched(Book& book, const std::vector<Op>& ops,
                             std::size_t batch_size,
                             std::vector<std::uint32_t>& latencies_ns) {
    latencies_ns.clear();
    latencies_ns.reserve(ops.size() / batch_size + 1); // allocate before timing

    std::uint64_t checksum = 0;
    for (std::size_t begin = 0; begin < ops.size(); begin += batch_size) {
        const std::size_t end_index = std::min(begin + batch_size, ops.size());

        const Clock::time_point start = Clock::now();
        for (std::size_t i = begin; i < end_index; ++i) {
            const Op& op = ops[i];
            if (op.kind == Op::Kind::Add) {
                book.add_order(op.id, op.side, op.price, op.quantity);
                for (const lob::Trade& trade : book.last_trades()) {
                    checksum += trade.quantity;
                }
            } else {
                checksum += book.cancel_order(op.id) ? 1u : 0u;
            }
        }
        const Clock::time_point stop = Clock::now();

        const auto elapsed_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count();
        latencies_ns.push_back(
            static_cast<std::uint32_t>(elapsed_ns / static_cast<long>(end_index - begin)));
    }
    return checksum;
}

// One pass timing every operation individually. The body of this distribution is
// quantisation-limited and not worth reporting, but the maximum is real: an
// operation that takes 100 us is hundreds of ticks and is measured accurately.
// That is the one thing batching would hide.
template <typename Book>
std::uint32_t worst_single_op_ns(Book& book, const std::vector<Op>& ops,
                                 std::uint64_t& checksum_out) {
    std::uint32_t worst = 0;
    std::uint64_t checksum = 0;
    for (const Op& op : ops) {
        const Clock::time_point start = Clock::now();
        if (op.kind == Op::Kind::Add) {
            book.add_order(op.id, op.side, op.price, op.quantity);
            for (const lob::Trade& trade : book.last_trades()) {
                checksum += trade.quantity;
            }
        } else {
            checksum += book.cancel_order(op.id) ? 1u : 0u;
        }
        const Clock::time_point stop = Clock::now();
        const auto elapsed_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count();
        worst = std::max(worst, static_cast<std::uint32_t>(elapsed_ns));
    }
    checksum_out = checksum;
    return worst;
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

struct Percentiles {
    std::uint32_t p50 = 0;
    std::uint32_t p90 = 0;
    std::uint32_t p99 = 0;
    std::uint32_t p999 = 0;
    std::uint32_t max = 0;
    double        mean = 0.0;
};

Percentiles compute_percentiles(std::vector<std::uint32_t> samples) {
    Percentiles out;
    if (samples.empty()) {
        return out;
    }
    double sum = 0.0;
    for (std::uint32_t sample : samples) {
        sum += sample;
    }
    out.mean = sum / static_cast<double>(samples.size());

    std::sort(samples.begin(), samples.end());
    auto at = [&samples](double fraction) {
        std::size_t index =
            static_cast<std::size_t>(fraction * static_cast<double>(samples.size()));
        if (index >= samples.size()) {
            index = samples.size() - 1;
        }
        return samples[index];
    };
    out.p50  = at(0.50);
    out.p90  = at(0.90);
    out.p99  = at(0.99);
    out.p999 = at(0.999);
    out.max  = samples.back();
    return out;
}

struct ClockCalibration {
    std::uint32_t overhead_ns   = 0; // median cost of a back-to-back now() pair
    std::uint32_t resolution_ns = 0; // smallest non-zero gap the clock can express
};

// Two things worth knowing before trusting any per-operation number.
//
// overhead:   how much of each measured latency is just the cost of reading the
//             clock twice.
// resolution: the clock's tick size. Any measurement is a whole number of ticks,
//             so if an operation takes less time than one tick you cannot see it
//             directly -- you only see 0 or 1 tick, and the percentiles come out
//             quantised to multiples of that tick. This is the single most
//             important caveat on the p50 row.
ClockCalibration calibrate_clock() {
    constexpr int kSamples = 20'000;
    std::vector<std::uint32_t> deltas;
    deltas.reserve(kSamples);
    for (int i = 0; i < kSamples; ++i) {
        const Clock::time_point a = Clock::now();
        const Clock::time_point b = Clock::now();
        deltas.push_back(static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count()));
    }
    std::sort(deltas.begin(), deltas.end());

    ClockCalibration calibration;
    calibration.overhead_ns = deltas[deltas.size() / 2];

    // The first non-zero delta is one tick.
    for (std::uint32_t delta : deltas) {
        if (delta > 0) {
            calibration.resolution_ns = delta;
            break;
        }
    }
    return calibration;
}

// ---------------------------------------------------------------------------
// Correctness check
// ---------------------------------------------------------------------------

// Before comparing speed, prove the two books do the same thing. A faster book
// that produces different fills is not an optimisation, it is a bug.
bool verify_equivalence(const std::vector<Op>& ops, std::size_t pool_capacity) {
    lob::OrderBookV1 v1;
    lob::OrderBookV2 v2(pool_capacity);

    for (std::size_t i = 0; i < ops.size(); ++i) {
        const Op& op = ops[i];

        if (op.kind == Op::Kind::Add) {
            v1.add_order(op.id, op.side, op.price, op.quantity);
            v2.add_order(op.id, op.side, op.price, op.quantity);

            const std::vector<lob::Trade>& t1 = v1.last_trades();
            const std::vector<lob::Trade>& t2 = v2.last_trades();
            if (t1.size() != t2.size()) {
                std::printf("MISMATCH at op %zu: trade count %zu vs %zu\n",
                            i, t1.size(), t2.size());
                return false;
            }
            for (std::size_t k = 0; k < t1.size(); ++k) {
                if (t1[k].taker_id != t2[k].taker_id || t1[k].maker_id != t2[k].maker_id ||
                    t1[k].price != t2[k].price || t1[k].quantity != t2[k].quantity) {
                    std::printf("MISMATCH at op %zu, trade %zu\n", i, k);
                    return false;
                }
            }
        } else {
            const bool c1 = v1.cancel_order(op.id);
            const bool c2 = v2.cancel_order(op.id);
            if (c1 != c2) {
                std::printf("MISMATCH at op %zu: cancel %d vs %d\n", i, int(c1), int(c2));
                return false;
            }
        }

        if (v1.open_order_count() != v2.open_order_count()) {
            std::printf("MISMATCH at op %zu: open orders %zu vs %zu\n",
                        i, v1.open_order_count(), v2.open_order_count());
            return false;
        }
    }

    // Every order the pool handed out must have come back.
    if (v2.pool_in_use() != v2.open_order_count()) {
        std::printf("LEAK: pool holds %zu slots but only %zu orders are open\n",
                    v2.pool_in_use(), v2.open_order_count());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------

// Batch size for the latency distribution. Big enough that a batch spans plenty
// of clock ticks, small enough that we still get thousands of samples to take a
// p99.9 from.
constexpr std::size_t kBatchSize = 16;

struct Result {
    double        ops_per_sec = 0.0;
    double        ns_per_op   = 0.0;
    Percentiles   latency;          // per-op, averaged within batches of kBatchSize
    std::uint32_t worst_op_ns = 0;  // slowest single operation, timed individually
    std::uint64_t checksum    = 0;
};

// Throughput is taken as the best of several repetitions. The best run is the
// one least disturbed by the OS scheduler, other processes and interrupts --
// noise on a machine like this only ever makes things slower, never faster.
template <typename MakeBook>
Result measure(const std::vector<Op>& ops, int repetitions, MakeBook make_book) {
    Result result;
    double best_ns = 0.0;

    for (int rep = 0; rep < repetitions; ++rep) {
        auto book = make_book();
        const Clock::time_point start = Clock::now();
        result.checksum = replay(*book, ops);
        const Clock::time_point end = Clock::now();

        const double elapsed_ns = static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        if (rep == 0 || elapsed_ns < best_ns) {
            best_ns = elapsed_ns;
        }
    }

    result.ns_per_op   = best_ns / static_cast<double>(ops.size());
    result.ops_per_sec = 1e9 / result.ns_per_op;

    // Separate pass for the latency distribution...
    {
        auto book = make_book();
        std::vector<std::uint32_t> latencies;
        replay_batched(*book, ops, kBatchSize, latencies);
        result.latency = compute_percentiles(std::move(latencies));
    }

    // ...and one more for the worst individual operation.
    {
        auto book = make_book();
        std::uint64_t ignored = 0;
        result.worst_op_ns = worst_single_op_ns(*book, ops, ignored);
    }

    return result;
}

} // namespace

int main(int argc, char** argv) {
    const std::size_t op_count =
        (argc > 1) ? static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10)) : 200'000;
    constexpr std::uint32_t kSeed = 42;
    constexpr int kRepetitions = 5;

    // Sized generously: the workload never comes close, and running out would
    // silently drop orders and invalidate the comparison.
    const std::size_t pool_capacity = op_count + 1024;

    std::printf("Limit Order Book benchmark\n");
    std::printf("  operations : %zu (seed %u, ~20%% cancels)\n", op_count, kSeed);
    std::printf("  repetitions: %d (throughput = best run)\n\n", kRepetitions);

    const std::vector<Op> ops = generate_ops(op_count, kSeed);

    std::printf("Verifying v1 and v2 produce identical output... ");
    std::fflush(stdout);
    if (!verify_equivalence(ops, pool_capacity)) {
        std::printf("FAILED\n");
        return 1;
    }
    std::printf("OK\n\n");

    const ClockCalibration clock = calibrate_clock();

    // Warm up so neither version pays for cold caches or first-touch page
    // faults inside a timed region.
    {
        lob::OrderBookV1 warm_v1;
        lob::OrderBookV2 warm_v2(pool_capacity);
        replay(warm_v1, ops);
        replay(warm_v2, ops);
    }

    const Result v1 = measure(ops, kRepetitions, [] {
        return std::make_unique<lob::OrderBookV1>();
    });
    const Result v2 = measure(ops, kRepetitions, [pool_capacity] {
        return std::make_unique<lob::OrderBookV2>(pool_capacity);
    });

    std::printf("checksums  : v1=%llu v2=%llu %s\n\n",
                static_cast<unsigned long long>(v1.checksum),
                static_cast<unsigned long long>(v2.checksum),
                (v1.checksum == v2.checksum) ? "(match)" : "(MISMATCH!)");

    auto delta = [](double a, double b) { return 100.0 * (b / a - 1.0); };

    std::printf("| Metric                  | v1 (new/delete) | v2 (pool) | Change  |\n");
    std::printf("|-------------------------|-----------------|-----------|---------|\n");
    std::printf("| Throughput (ops/sec)    | %15.0f | %9.0f | %+6.1f%% |\n",
                v1.ops_per_sec, v2.ops_per_sec, delta(v1.ops_per_sec, v2.ops_per_sec));
    std::printf("| Mean latency (ns/op)    | %15.1f | %9.1f | %+6.1f%% |\n",
                v1.ns_per_op, v2.ns_per_op, delta(v1.ns_per_op, v2.ns_per_op));
    std::printf("| p50 (ns/op, batch %2zu)   | %15u | %9u | %+6.1f%% |\n",
                kBatchSize, v1.latency.p50, v2.latency.p50,
                delta(v1.latency.p50, v2.latency.p50));
    std::printf("| p90 (ns/op, batch %2zu)   | %15u | %9u | %+6.1f%% |\n",
                kBatchSize, v1.latency.p90, v2.latency.p90,
                delta(v1.latency.p90, v2.latency.p90));
    std::printf("| p99 (ns/op, batch %2zu)   | %15u | %9u | %+6.1f%% |\n",
                kBatchSize, v1.latency.p99, v2.latency.p99,
                delta(v1.latency.p99, v2.latency.p99));
    std::printf("| p99.9 (ns/op, batch %2zu) | %15u | %9u | %+6.1f%% |\n",
                kBatchSize, v1.latency.p999, v2.latency.p999,
                delta(v1.latency.p999, v2.latency.p999));
    std::printf("| Worst single op (ns)    | %15u | %9u | %+6.1f%% |\n",
                v1.worst_op_ns, v2.worst_op_ns,
                delta(v1.worst_op_ns, v2.worst_op_ns));

    std::printf("\nclock: resolution %u ns, back-to-back read overhead ~%u ns (median)\n",
                clock.resolution_ns, clock.overhead_ns);
    std::printf(
        "  One operation costs ~100 ns and the clock only ticks every %u ns, so\n"
        "  timing operations one at a time would quantise every sample to 1-3\n"
        "  ticks and drown the effect being measured. The percentile rows are\n"
        "  therefore batches of %zu operations, timed together and divided by %zu.\n"
        "  Batching averages away individual spikes, so the worst-op row is timed\n"
        "  per operation instead -- at ~100 us a spike spans thousands of ticks\n"
        "  and quantisation no longer matters.\n\n"
        "  Treat the p99.9 and worst-op rows as unreliable: they swing in both\n"
        "  directions between runs. That far into the tail you are measuring OS\n"
        "  scheduling and page faults, not the allocator. Throughput, mean, p50\n"
        "  and p90 are the rows that reproduce.\n",
        clock.resolution_ns, kBatchSize, kBatchSize);

    return 0;
}
