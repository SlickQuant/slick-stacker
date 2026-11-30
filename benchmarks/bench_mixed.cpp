// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT
//
// A mixed event stream through the whole order-manager path, in bursts, with
// the rest of the process working between them.
//
// A fixed pseudo-random stream over 64 orders mixes market data (book updates
// at the stack's levels, 50%, and queue positions for its orders, 30%) with
// fills (20%) that arrive as execution reports: the order manager checks its
// record, the stacker sees the fill, the order manager writes the record. Every
// variant has the same record and does the same record work. Events come in
// bursts of 16, the way one poll of the network hands them over, and each
// burst ends with a reconcile whose acknowledgements are played back through
// the order manager. Between bursts the process streams the argument's KiB
// through a buffer far larger than the caches, untimed, so the stacker's state
// goes cold between two events on one order the way it does in a busy process.
//
// BM_Mixed_* times each burst whole, with no fences inside it, so independent
// misses in consecutive events overlap as they do in production. `ns/event`
// spreads the burst, its reconcile included, over its events.
// BM_Mixed_Baseline is the record work alone.
//
// BM_MixedLatency_* times each event on its own, between fenced timestamps,
// and reports percentiles per kind net of the timer's own cost. On AMD Zen the
// timestamp counter moves in 10 ns steps, so its percentiles are that coarse.

#include <benchmark/benchmark.h>
#include <slick/stacker/stacker.hpp>

#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "bench_support.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#define BENCH_HAVE_TSC 1
#endif

using namespace bench_support;
using slick::stacker::side_t;

namespace {

enum class event_kind : std::uint8_t { fill, queue_position, book };

struct mixed_event {
    event_kind kind;
    std::uint16_t order;
    qty_t value;
};

constexpr std::size_t k_stream = 4096;  // a power of two
constexpr std::size_t k_burst = 16;
constexpr std::int64_t k_bursts = 1000;          // per run, for BM_Mixed_*
constexpr std::int64_t k_latency_bursts = 5000;  // enough fills for a p99

std::vector<mixed_event> make_stream(std::size_t orders) {
    std::mt19937 rng{2026};
    std::vector<mixed_event> s(k_stream);
    for (auto& e : s) {
        const auto r = rng() % 100;
        e.kind =
            r < 20 ? event_kind::fill : (r < 50 ? event_kind::queue_position : event_kind::book);
        e.order = static_cast<std::uint16_t>(rng() % orders);
        e.value = static_cast<qty_t>(100 + rng() % 400);
    }
    return s;
}

/// What the rest of the process does between two bursts: stream a share of a
/// 64 MiB buffer, one load per line, carrying on where the last call stopped.
class other_work {
public:
    explicit other_work(std::size_t bytes) : lines_(bytes / 64) {}

    /// Then wait a few microseconds, so the prefetches the stream left in
    /// flight have landed before the next burst starts.
    void run() noexcept {
        if (lines_ == 0) {
            return;
        }
        const std::vector<std::uint64_t>& buf = buffer();
        std::uint64_t sum = sum_;
        std::size_t pos = pos_;
        for (std::size_t i = 0; i < lines_; ++i) {
            sum += buf[pos];
            pos = (pos + k_line_words) & (k_words - 1);
        }
        pos_ = pos;
        sum_ = sum;
        benchmark::DoNotOptimize(sum_);
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(5);
        while (std::chrono::steady_clock::now() < until) {
        }
    }

private:
    static constexpr std::size_t k_line_words = 64 / sizeof(std::uint64_t);
    static constexpr std::size_t k_words = (std::size_t{64} << 20) / sizeof(std::uint64_t);

    /// Filled once, so no page is first touched inside a run.
    static const std::vector<std::uint64_t>& buffer() {
        static const std::vector<std::uint64_t> buf(k_words, 1);
        return buf;
    }

    std::size_t lines_;
    std::size_t pos_ = 0;
    std::uint64_t sum_ = 0;
};

// -- timestamps ---------------------------------------------------------------

#ifdef BENCH_HAVE_TSC
inline std::uint64_t stamp_begin() noexcept {
    _mm_lfence();
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
}
inline std::uint64_t stamp_end() noexcept {
    unsigned aux = 0;
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}
#else
inline std::uint64_t stamp_begin() noexcept {
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}
inline std::uint64_t stamp_end() noexcept {
    return stamp_begin();
}
#endif

/// Nanoseconds per timestamp tick, measured once against the steady clock.
double ns_per_tick() {
    static const double v = [] {
        using clock = std::chrono::steady_clock;
        const auto c0 = clock::now();
        const std::uint64_t t0 = stamp_begin();
        while (clock::now() - c0 < std::chrono::milliseconds(20)) {
        }
        const std::uint64_t t1 = stamp_end();
        const auto c1 = clock::now();
        return std::chrono::duration<double, std::nano>(c1 - c0).count() /
               static_cast<double>(t1 - t0);
    }();
    return v;
}

/// Log-linear histogram of tick counts: exact below 256, then 32 buckets per
/// octave (about 3% wide) up to 2^24 ticks. 3 KiB, so recording a sample
/// costs one L1 access.
class tick_histogram {
public:
    void add(std::uint64_t ticks) noexcept {
        ++counts_[bucket(ticks)];
        ++total_;
    }

    /// Ticks at quantile `q`, as the midpoint of the bucket it falls in.
    [[nodiscard]] double quantile(double q) const noexcept {
        if (total_ == 0) {
            return 0;
        }
        const auto rank = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < k_buckets; ++i) {
            seen += counts_[i];
            if (seen > rank) {
                return midpoint(i);
            }
        }
        return midpoint(k_buckets - 1);
    }

private:
    static constexpr std::size_t k_exact = 256;
    static constexpr int k_sub_bits = 5;
    static constexpr int k_top_octave = 24;
    static constexpr std::size_t k_buckets =
        k_exact + static_cast<std::size_t>(k_top_octave - 8) * (std::size_t{1} << k_sub_bits);

    static std::size_t bucket(std::uint64_t v) noexcept {
        if (v < k_exact) {
            return static_cast<std::size_t>(v);
        }
        const int e = static_cast<int>(std::bit_width(v)) - 1;
        if (e >= k_top_octave) {
            return k_buckets - 1;
        }
        const auto sub = static_cast<std::size_t>(v >> (e - k_sub_bits)) & 31u;
        return k_exact + static_cast<std::size_t>(e - 8) * 32u + sub;
    }

    static double midpoint(std::size_t i) noexcept {
        if (i < k_exact) {
            return static_cast<double>(i);
        }
        const int e = 8 + static_cast<int>((i - k_exact) / 32);
        const auto sub = static_cast<double>((i - k_exact) % 32);
        const double width = static_cast<double>(std::uint64_t{1} << (e - k_sub_bits));
        return (32.0 + sub) * width + width / 2;
    }

    std::array<std::uint32_t, k_buckets> counts_{};
    std::uint64_t total_ = 0;
};

/// The median cost of an empty timed region, in ticks.
double timer_ticks() {
    tick_histogram h;
    for (int i = 0; i < 20000; ++i) {
        const std::uint64_t t0 = stamp_begin();
        const std::uint64_t t1 = stamp_end();
        h.add(t1 - t0);
    }
    return h.quantile(0.5);
}

// -- the workload -------------------------------------------------------------

/// One run's state: the stack, its orders, the stream over them, and where in
/// the stream the next burst starts.
template <class Executor>
struct mixed_setup {
    Executor exec;
    slick::stacker::stacker<Executor, side_t::buy> st{exec, spread_config()};
    std::vector<placed<Executor>> orders;
    std::vector<mixed_event> stream;
    std::size_t next = 0;

    mixed_setup() {
        orders = build(exec, st, k_spread_level_qty, k_any_order);
        if (!orders.empty()) {
            stream = make_stream(orders.size());
        }
    }

    const mixed_event& take() noexcept {
        const mixed_event& e = stream[next];
        next = (next + 1) & (k_stream - 1);
        return e;
    }

    /// The event `d` after the one `take` handed out last. `next` is already
    /// one past that event, hence the `- 1`.
    [[nodiscard]] const mixed_event& ahead(std::size_t d) const noexcept {
        return stream[(next + d - 1) & (k_stream - 1)];
    }

    /// What a caller draining the burst does for an event ahead of the one it
    /// is handling: the stacker's `prefetch` for an order's event, and both
    /// lines of the record for a fill, which the order manager reads.
    void prefetch(const mixed_event& e) const noexcept {
        if (e.kind == event_kind::book) {
            return;
        }
        const auto id = orders[e.order].id;
        if (e.kind == event_kind::fill) {
            const auto* r = reinterpret_cast<const char*>(&exec.rec(id));
            SLICK_STACKER_PREFETCH(r);
            SLICK_STACKER_PREFETCH(r + 64);
        }
        st.prefetch(id);
    }
};

/// One event through the order manager and the stacker.
struct with_stacker {
    static constexpr bool prefetch_ahead = false;

    template <class Setup>
    static void event(Setup& m, const mixed_event& e) {
        const auto& o = m.orders[e.order];
        switch (e.kind) {
            case event_kind::fill:
                report_fill(m.exec, m.st, o.id, 1, o.price);
                break;
            case event_kind::queue_position:
                m.st.on_queue_position(o.id, e.value);
                break;
            case event_kind::book:
                m.st.on_book_level(o.price, e.value);
                break;
        }
    }
    template <class Setup>
    static void end_burst(Setup& m) {
        m.st.reconcile();
        m.exec.drain(m.st);
    }
};

/// `with_stacker`, prefetching each event before handling the one before it.
struct with_stacker_prefetch : with_stacker {
    static constexpr bool prefetch_ahead = true;
};

/// The order manager's share alone: the same record check and write for a
/// fill, nothing for market data, no reconcile.
struct without_stacker {
    static constexpr bool prefetch_ahead = false;

    template <class Setup>
    static void event(Setup& m, const mixed_event& e) {
        if (e.kind != event_kind::fill) {
            return;
        }
        const auto id = m.orders[e.order].id;
        const auto& r = m.exec.rec(id);
        if (r.oid != id || r.status == k_status_canceled) [[unlikely]] {
            return;
        }
        m.exec.after_filled(id, 1);
    }
    template <class Setup>
    static void end_burst(Setup&) {}
};

template <class Executor, class Path>
void mixed(benchmark::State& state) {
    mixed_setup<Executor> m;
    if (m.orders.empty()) {
        state.SkipWithError("no orders were placed");
        return;
    }
    other_work work{static_cast<std::size_t>(state.range(0)) * 1024};
    // With prefetch, the second argument is how many events ahead.
    const std::size_t distance =
        Path::prefetch_ahead ? static_cast<std::size_t>(state.range(1)) : 0;
    const double scale = ns_per_tick() * 1e-9;
    for (auto _ : state) {
        work.run();
        benchmark::ClobberMemory();
        const std::uint64_t t0 = stamp_begin();
        for (std::size_t i = 0; i < k_burst; ++i) {
            const mixed_event& e = m.take();
            if constexpr (Path::prefetch_ahead) {
                if (i == 0) {
                    for (std::size_t j = 1; j < distance && j < k_burst; ++j) {
                        m.prefetch(m.ahead(j));
                    }
                }
                if (i + distance < k_burst) {
                    m.prefetch(m.ahead(distance));
                }
            }
            Path::event(m, e);
        }
        Path::end_burst(m);
        const std::uint64_t t1 = stamp_end();
        state.SetIterationTime(static_cast<double>(t1 - t0) * scale);
        keep(m.st, m.exec);
    }
    state.counters["ns/event"] = benchmark::Counter(
        static_cast<double>(k_burst),
        benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);
}

void report_quantiles(benchmark::State& state, const char* kind, const tick_histogram& h,
                      double overhead) {
    static constexpr std::pair<const char*, double> k_points[] = {
        {"p50", 0.5}, {"p90", 0.9}, {"p99", 0.99}};
    for (const auto& [name, q] : k_points) {
        const double ticks = h.quantile(q) - overhead;
        state.counters[std::string(kind) + "_" + name] = (ticks > 0 ? ticks : 0) * ns_per_tick();
    }
}

template <class Executor, class Path>
void mixed_latency(benchmark::State& state) {
    mixed_setup<Executor> m;
    if (m.orders.empty()) {
        state.SkipWithError("no orders were placed");
        return;
    }
    const double overhead = timer_ticks();
    other_work work{static_cast<std::size_t>(state.range(0)) * 1024};
    tick_histogram fills;
    tick_histogram positions;
    tick_histogram reconciles;
    const double scale = ns_per_tick() * 1e-9;
    for (auto _ : state) {
        work.run();
        benchmark::ClobberMemory();
        std::uint64_t timed = 0;
        for (std::size_t i = 0; i < k_burst; ++i) {
            const mixed_event& e = m.take();
            const std::uint64_t t0 = stamp_begin();
            Path::event(m, e);
            const std::uint64_t t1 = stamp_end();
            timed += t1 - t0;
            if (e.kind == event_kind::fill) {
                fills.add(t1 - t0);
            } else if (e.kind == event_kind::queue_position) {
                positions.add(t1 - t0);
            }
        }
        const std::uint64_t t0 = stamp_begin();
        Path::end_burst(m);
        const std::uint64_t t1 = stamp_end();
        reconciles.add(t1 - t0);
        state.SetIterationTime(static_cast<double>(timed + (t1 - t0)) * scale);
        keep(m.st, m.exec);
    }
    report_quantiles(state, "fill", fills, overhead);
    report_quantiles(state, "qpos", positions, overhead);
    report_quantiles(state, "reconcile", reconciles, overhead);
    state.counters["timer_ns"] = overhead * ns_per_tick();
}

/// KiB of other work between bursts: none; enough that an order's state has
/// left L2 before its next event; enough that much of it has left L3.
void work_args(benchmark::internal::Benchmark* b, std::int64_t bursts) {
    b->Arg(0)->Arg(64)->Arg(1024)->Iterations(bursts)->UseManualTime();
}
void throughput_args(benchmark::internal::Benchmark* b) {
    work_args(b, k_bursts);
}
void latency_args(benchmark::internal::Benchmark* b) {
    work_args(b, k_latency_bursts);
}
/// `throughput_args`, prefetching 1, 2, 4 or 8 events ahead.
void prefetch_args(benchmark::internal::Benchmark* b) {
    b->ArgsProduct({{0, 64, 1024}, {1, 2, 4, 8}})->Iterations(k_bursts)->UseManualTime();
}

}  // namespace

BENCHMARK(mixed<oms_hashed, without_stacker>)->Name("BM_Mixed_Baseline")->Apply(throughput_args);
BENCHMARK(mixed<oms_hashed, with_stacker>)->Name("BM_Mixed_Hashed")->Apply(throughput_args);
BENCHMARK(mixed<oms_user_data, with_stacker>)->Name("BM_Mixed_UserData")->Apply(throughput_args);
BENCHMARK(mixed<oms_hosted, with_stacker>)->Name("BM_Mixed_Hosted")->Apply(throughput_args);
BENCHMARK(mixed<oms_hashed, with_stacker_prefetch>)
    ->Name("BM_Mixed_HashedPrefetch")
    ->Apply(prefetch_args);
BENCHMARK(mixed<oms_user_data, with_stacker_prefetch>)
    ->Name("BM_Mixed_UserDataPrefetch")
    ->Apply(prefetch_args);
BENCHMARK(mixed<oms_hosted, with_stacker_prefetch>)
    ->Name("BM_Mixed_HostedPrefetch")
    ->Apply(prefetch_args);

BENCHMARK(mixed_latency<oms_hashed, without_stacker>)
    ->Name("BM_MixedLatency_Baseline")
    ->Apply(latency_args);
BENCHMARK(mixed_latency<oms_hashed, with_stacker>)
    ->Name("BM_MixedLatency_Hashed")
    ->Apply(latency_args);
BENCHMARK(mixed_latency<oms_user_data, with_stacker>)
    ->Name("BM_MixedLatency_UserData")
    ->Apply(latency_args);
BENCHMARK(mixed_latency<oms_hosted, with_stacker>)
    ->Name("BM_MixedLatency_Hosted")
    ->Apply(latency_args);

BENCHMARK_MAIN();
