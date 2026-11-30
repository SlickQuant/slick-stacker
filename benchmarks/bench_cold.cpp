// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT
//
// Event cost when per-order state is cold.
//
// The event benchmarks keep every slot in L1. A busy process does not: the
// order manager, market data and other instruments run between two events on
// one order. Each iteration here evicts the caches, re-warms only what stays
// warm however busy the process is (the stacker's header, config and levels,
// and the code), then times one event per order.
//
// A fill arrives as an execution report through the order manager, which
// checks and then writes its own record. Every variant has the same 128-byte
// record, cold like everything else, and the time includes that record work.
// What differs is where the stacker's state lives: a pool slot found by hash,
// a pool slot found by an index in the record, or the record itself. A
// queue-position update comes from market data and reads no record of its own.

#include <benchmark/benchmark.h>
#include <slick/stacker/stacker.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <random>
#include <vector>

#include "bench_support.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
// Each event waits for the previous one's loads, so overlapping misses cannot
// hide the latency a lone event would see.
#define BENCH_SERIALIZE() _mm_lfence()
#else
#define BENCH_SERIALIZE() ((void)0)
#endif

using namespace bench_support;
using slick::stacker::side_t;

namespace {

constexpr std::int64_t k_iterations = 200;

/// Stream `bytes` through the cache, one load per line. Past L2 the per-order
/// state is left in L3; past L3, in DRAM.
void evict(std::size_t bytes) {
    static std::vector<std::uint64_t> buf;
    const std::size_t words = bytes / sizeof(std::uint64_t);
    if (buf.size() < words) {
        buf.resize(words, 1);
    }
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < words; i += 64 / sizeof(std::uint64_t)) {
        sum += buf[i];
    }
    benchmark::DoNotOptimize(sum);
}

/// Touch what stays warm in any process: the levels, the stacker header and
/// its config. Records, pool slots, the id index and a hosted stacker's queue
/// links are left where `evict` put them.
template <class Executor, class Stacker>
void warm_stacker(const Stacker& st, const std::vector<placed<Executor>>& orders) {
    std::uint64_t sum = 0;
    for (const auto& o : orders) {
        sum += static_cast<std::uint64_t>(st.working_at(o.price));
    }
    sum += static_cast<std::uint64_t>(st.quote_price()) + st.blocked_count() + st.dirty();
    stacker_config cfg = st.config();
    benchmark::DoNotOptimize(cfg);
    benchmark::DoNotOptimize(sum);
}

/// Routing plus the slot write: the queue-gap gate is off.
struct queue_position_event {
    static constexpr bool reads_record = false;  ///< market data, not a report
    qty_t pos = 0;
    template <class Executor, class Stacker, class Order>
    void operator()(Executor&, Stacker& st, const Order& o) {
        st.on_queue_position(o.id, ++pos);
    }
};

/// A whole execution report: the record check, the handler with its level
/// accounting, and the record write. `ReadsStatus` off is an order manager
/// that checks only the record's first line before calling the stacker.
template <bool ReadsStatus = true>
struct fill_event {
    static constexpr bool reads_record = true;
    template <class Executor, class Stacker, class Order>
    void operator()(Executor& exec, Stacker& st, const Order& o) {
        report_fill<ReadsStatus>(exec, st, o.id, 1, o.price);
    }
};

/// What a caller draining a queue of events does for an event ahead of the one
/// it is handling: the stacker's `prefetch`, and for a report, both lines of
/// its own record.
template <class Event, class Executor, class Stacker, class Order>
void prefetch_ahead(Executor& exec, const Stacker& st, const Order& o) {
    if constexpr (Event::reads_record && KeepsRecords<Executor>) {
        const auto* r = reinterpret_cast<const char*>(&exec.rec(o.id));
        SLICK_STACKER_PREFETCH(r);
        SLICK_STACKER_PREFETCH(r + 64);
    }
    st.prefetch(o.id);
}

/// `Prefetch` on takes the prefetch distance, in events, from `range(1)`.
template <class Executor, class Event, bool Prefetch = false>
void cold_event(benchmark::State& state) {
    using clock = std::chrono::steady_clock;
    const auto evict_bytes = static_cast<std::size_t>(state.range(0)) * 1024;
    const std::size_t distance = Prefetch ? static_cast<std::size_t>(state.range(1)) : 0;

    Executor exec;
    slick::stacker::stacker<Executor, side_t::buy> st{exec, spread_config()};
    auto batch = build(exec, st, k_spread_level_qty, k_any_order);
    if (batch.size() < 2) {
        state.SkipWithError("too few orders were placed");
        return;
    }
    // Records and slots are handed out in placement order. Shuffle, so the
    // prefetcher cannot stream them in ahead of the events.
    const auto sentinel = batch.back();
    batch.pop_back();
    std::shuffle(batch.begin(), batch.end(), std::mt19937{12345});

    Event event;
    double total_ns = 0;
    for (auto _ : state) {
        if (evict_bytes != 0) {
            evict(evict_bytes);
        }
        warm_stacker<Executor>(st, batch);
        event(exec, st, sentinel);  // warms the code and TLB, not the batch's state
        benchmark::DoNotOptimize(st);
        benchmark::ClobberMemory();
        BENCH_SERIALIZE();

        const auto t0 = clock::now();
        if constexpr (Prefetch) {
            // Keep `distance` events ahead from the start: the first event is
            // as cold as without prefetch, the ones after it are not.
            for (std::size_t j = 1; j < distance && j < batch.size(); ++j) {
                prefetch_ahead<Event>(exec, st, batch[j]);
            }
        }
        for (std::size_t k = 0; k < batch.size(); ++k) {
            if constexpr (Prefetch) {
                if (k + distance < batch.size()) {
                    prefetch_ahead<Event>(exec, st, batch[k + distance]);
                }
            }
            event(exec, st, batch[k]);
            BENCH_SERIALIZE();
        }
        benchmark::ClobberMemory();
        const auto t1 = clock::now();

        const double s = std::chrono::duration<double>(t1 - t0).count();
        state.SetIterationTime(s);
        total_ns += s * 1e9;
        keep(st, exec);
    }
    const auto events = static_cast<double>(batch.size());
    state.counters["events"] = events;
    state.counters["ns/event"] = total_ns / (static_cast<double>(state.iterations()) * events);
}

/// Warm, state in L3, state in DRAM. Fixed iterations: the eviction is untimed
/// but not free, and manual time alone would ask for far too many.
void cold_args(benchmark::internal::Benchmark* b) {
    b->Arg(0)->Arg(4096)->Arg(65536)->Iterations(k_iterations)->UseManualTime();
}

/// The same, prefetching 1, 2, 4 or 8 events ahead.
void prefetch_args(benchmark::internal::Benchmark* b) {
    b->ArgsProduct({{0, 4096, 65536}, {1, 2, 4, 8}})->Iterations(k_iterations)->UseManualTime();
}

}  // namespace

static void BM_Cold_QueuePosition_Hashed(benchmark::State& state) {
    cold_event<oms_hashed, queue_position_event>(state);
}
BENCHMARK(BM_Cold_QueuePosition_Hashed)->Apply(cold_args);

static void BM_Cold_QueuePosition_UserData(benchmark::State& state) {
    cold_event<oms_user_data, queue_position_event>(state);
}
BENCHMARK(BM_Cold_QueuePosition_UserData)->Apply(cold_args);

static void BM_Cold_QueuePosition_Hosted(benchmark::State& state) {
    cold_event<oms_hosted, queue_position_event>(state);
}
BENCHMARK(BM_Cold_QueuePosition_Hosted)->Apply(cold_args);

static void BM_Cold_Fill_Hashed(benchmark::State& state) {
    cold_event<oms_hashed, fill_event<>>(state);
}
BENCHMARK(BM_Cold_Fill_Hashed)->Apply(cold_args);

static void BM_Cold_Fill_UserData(benchmark::State& state) {
    cold_event<oms_user_data, fill_event<>>(state);
}
BENCHMARK(BM_Cold_Fill_UserData)->Apply(cold_args);

static void BM_Cold_Fill_Hosted(benchmark::State& state) {
    cold_event<oms_hosted, fill_event<>>(state);
}
BENCHMARK(BM_Cold_Fill_Hosted)->Apply(cold_args);

/// The order manager checks only the record's first line, so the stacker's
/// state on the second is a miss of its own rather than one the check took.
static void BM_Cold_Fill_HostedFirstLineOnly(benchmark::State& state) {
    cold_event<oms_hosted, fill_event<false>>(state);
}
BENCHMARK(BM_Cold_Fill_HostedFirstLineOnly)->Apply(cold_args);

// The same events, each handled after the event the second argument ahead of
// it has been prefetched, as a caller draining a queue would: the stacker's
// `prefetch`, plus the order manager's record for a report. Only hosting lets
// the stacker fetch its own state ahead; a pool slot sits behind a load that
// has to land first.
static void BM_Cold_QueuePosition_HashedPrefetch(benchmark::State& state) {
    cold_event<oms_hashed, queue_position_event, true>(state);
}
BENCHMARK(BM_Cold_QueuePosition_HashedPrefetch)->Apply(prefetch_args);

static void BM_Cold_QueuePosition_UserDataPrefetch(benchmark::State& state) {
    cold_event<oms_user_data, queue_position_event, true>(state);
}
BENCHMARK(BM_Cold_QueuePosition_UserDataPrefetch)->Apply(prefetch_args);

static void BM_Cold_QueuePosition_HostedPrefetch(benchmark::State& state) {
    cold_event<oms_hosted, queue_position_event, true>(state);
}
BENCHMARK(BM_Cold_QueuePosition_HostedPrefetch)->Apply(prefetch_args);

static void BM_Cold_Fill_HashedPrefetch(benchmark::State& state) {
    cold_event<oms_hashed, fill_event<>, true>(state);
}
BENCHMARK(BM_Cold_Fill_HashedPrefetch)->Apply(prefetch_args);

static void BM_Cold_Fill_UserDataPrefetch(benchmark::State& state) {
    cold_event<oms_user_data, fill_event<>, true>(state);
}
BENCHMARK(BM_Cold_Fill_UserDataPrefetch)->Apply(prefetch_args);

static void BM_Cold_Fill_HostedPrefetch(benchmark::State& state) {
    cold_event<oms_hosted, fill_event<>, true>(state);
}
BENCHMARK(BM_Cold_Fill_HostedPrefetch)->Apply(prefetch_args);

BENCHMARK_MAIN();
