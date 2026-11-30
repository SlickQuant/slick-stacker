// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <benchmark/benchmark.h>
#include <slick/stacker/stacker.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace bench_support {

using slick::stacker::order_type_t;
using slick::stacker::price_t;
using slick::stacker::qty_t;
using slick::stacker::side_t;
using slick::stacker::stacker_config;

/// An executor that keeps an order manager's records (`oms_executor`).
template <class E>
concept KeepsRecords = requires(E& e, typename E::order_id_t id) { e.after_filled(id, qty_t{}); };

/// The order manager's writes after the stacker has seen a report. Nothing for
/// an executor without records.
template <class Executor>
inline void after_confirm(Executor& exec, typename Executor::order_id_t id, price_t price,
                          qty_t qty) {
    if constexpr (KeepsRecords<Executor>) {
        exec.after_confirmed(id, price, qty);
    }
}

template <class Executor>
inline void after_cancel(Executor& exec, typename Executor::order_id_t id) {
    if constexpr (KeepsRecords<Executor>) {
        exec.after_canceled(id);
    }
}

/// The thinnest executor that still behaves like one: hands out sequential
/// identifiers and queues what it was asked to do so the benchmark can play the
/// venue back. Nothing here allocates once `pending` has grown.
struct bench_executor {
    using order_id_t = std::uint64_t;
    static constexpr order_id_t invalid_order_id = 0;

    enum : std::uint8_t { k_place, k_modify, k_cancel };

    struct message {
        std::uint8_t kind;
        order_id_t id;
        price_t price;
        qty_t qty;
    };

    bench_executor() { pending.reserve(4096); }

    order_id_t place(side_t, price_t price, qty_t qty, order_type_t) {
        const order_id_t id = next_id++;
        send({k_place, id, price, qty});
        return id;
    }

    bool modify(const order_id_t& id, price_t price, qty_t qty) {
        send({k_modify, id, price, qty});
        return true;
    }

    bool cancel(const order_id_t& id) {
        send({k_cancel, id, 0, 0});
        return true;
    }

    /// Queue a message and fold it into `checksum`, so every message the
    /// stacker decides to send is part of what the benchmark observes.
    void send(const message& m) {
        pending.push_back(m);
        checksum = checksum * 31 + (m.id ^ static_cast<std::uint64_t>(m.price) ^
                                    (static_cast<std::uint64_t>(m.qty) << 32) ^ m.kind);
        ++sent;
    }

    /// Acknowledge everything queued.
    template <class Stacker>
    void drain(Stacker& st) {
        play_back(*this, st);
    }

    /// The loop behind `drain`, for this executor or one derived from it, so an
    /// executor with records writes them too. Draining an acknowledgement can
    /// itself produce a message -- a deferred action firing -- so the loop
    /// re-reads the size and copies each entry rather than holding a reference.
    template <class Self, class Stacker>
    static void play_back(Self& self, Stacker& st) {
        for (std::size_t i = 0; i < self.pending.size(); ++i) {
            const message m = self.pending[i];
            switch (m.kind) {
                case k_place:
                    st.on_accepted(m.id, m.price, m.qty);
                    after_confirm(self, m.id, m.price, m.qty);
                    break;
                case k_modify:
                    st.on_replaced(m.id, m.price, m.qty);
                    after_confirm(self, m.id, m.price, m.qty);
                    break;
                default:
                    st.on_canceled(m.id, 0);
                    after_cancel(self, m.id);
                    break;
            }
        }
        self.pending.clear();
    }

    std::vector<message> pending;
    order_id_t next_id = 1;
    std::uint64_t checksum = 0;  ///< running hash of every message sent
    std::uint64_t sent = 0;      ///< messages sent since construction
};

/// End-of-iteration sink. Escapes the stacker and the executor's message
/// checksum and clobbers memory, so the optimiser has to assume the stacker's
/// state is read afterwards and can neither drop nor simplify the work the
/// iteration did to it.
template <class Stacker, class Executor>
inline void keep(Stacker& st, Executor& exec) {
    benchmark::DoNotOptimize(st);
    benchmark::DoNotOptimize(exec.checksum);
    benchmark::ClobberMemory();
}

/// Messages per iteration, reported as a counter so a change in what a
/// benchmark actually sends is visible next to a change in its time.
template <class Executor>
inline void report_messages(benchmark::State& state, const Executor& exec,
                            std::uint64_t sent_before) {
    const auto iters = state.iterations() != 0 ? state.iterations() : 1;
    state.counters["msgs/iter"] =
        static_cast<double>(exec.sent - sent_before) / static_cast<double>(iters);
}

/// Adds the optional user-data slot, kept in a dense array of its own, which
/// replaces the identifier hash with a direct index on every event.
struct bench_executor_ud : bench_executor {
    static constexpr std::uint64_t k_mask = (1u << 16) - 1;

    bench_executor_ud() { user_data.assign(k_mask + 1, 0); }

    void set_order_user_data(const order_id_t& id, std::uint32_t v) { user_data[id & k_mask] = v; }
    [[nodiscard]] std::uint32_t get_order_user_data(const order_id_t& id) const {
        return user_data[id & k_mask];
    }

    std::vector<std::uint32_t> user_data;
};

/// `acked_price` of a record the venue has not acknowledged yet.
inline constexpr price_t k_unacked = std::numeric_limits<price_t>::min();

enum : std::uint8_t { k_status_new, k_status_live, k_status_part_filled, k_status_canceled };

/// An order manager's record, laid out like an integrator's: 80 bytes of its own
/// fields, then 48 bytes for whatever the executor keeps per order. Two cache
/// lines, the second starting at `status`.
template <class Tail>
struct alignas(128) order_record {
    std::uint64_t oid = 0;
    std::uint64_t exchange_order_id = 0;
    price_t price = 0;
    std::uint64_t quantity = 0;
    std::uint64_t filled_qty = 0;
    price_t acked_price = k_unacked;
    std::uint64_t acked_qty = 0;
    std::uint32_t pool_index = 0;
    std::uint16_t instrument_id = 0;
    std::uint16_t sid = 0;
    std::uint8_t status = k_status_new;
    std::uint8_t side = 0;
    std::uint8_t ord_type = 0;
    std::uint8_t tif = 0;
    std::uint8_t strategy_id = 0;
    std::uint8_t pad = 0;
    void* route = nullptr;
    Tail tail{};
};

struct no_tail {
    std::uint8_t unused[48]{};
};
struct user_data_tail {
    std::uint32_t user_data = 0;
    std::uint8_t unused[44]{};
};
struct hosted_tail {
    slick::stacker::order_state stacker{};
};

/// The three ways the stacker can find its per-order state, each behind the
/// same order manager: one record per order, written the same way on every
/// report. Only where the stacker's state lives differs. The identifier is the
/// record's index.
template <class Tail>
struct oms_executor : bench_executor {
    using record = order_record<Tail>;
    static_assert(sizeof(record) == 128);
    static_assert(offsetof(record, filled_qty) == 32 && offsetof(record, acked_price) == 40 &&
                  offsetof(record, acked_qty) == 48 && offsetof(record, status) == 64 &&
                  offsetof(record, tail) == 80);

    static constexpr std::uint64_t k_mask = (1u << 12) - 1;

    oms_executor() : objects(k_mask + 1) {}

    order_id_t place(side_t s, price_t price, qty_t qty, order_type_t type) {
        const order_id_t id = bench_executor::place(s, price, qty, type);
        record& r = rec(id);
        r = record{};
        r.oid = id;
        r.price = price;
        r.quantity = static_cast<std::uint64_t>(qty);
        r.pool_index = static_cast<std::uint32_t>(id & k_mask);
        return id;
    }

    [[nodiscard]] record& rec(order_id_t id) noexcept { return objects[id & k_mask]; }
    [[nodiscard]] const record& rec(order_id_t id) const noexcept { return objects[id & k_mask]; }

    // What the order manager writes once the stacker has seen a report.
    void after_confirmed(order_id_t id, price_t price, qty_t qty) noexcept {
        record& r = rec(id);
        r.acked_price = price;
        r.acked_qty = static_cast<std::uint64_t>(qty);
        r.status = k_status_live;
    }
    void after_filled(order_id_t id, qty_t qty) noexcept {
        record& r = rec(id);
        r.filled_qty += static_cast<std::uint64_t>(qty);
        r.status = k_status_part_filled;
    }
    void after_canceled(order_id_t id) noexcept { rec(id).status = k_status_canceled; }

    template <class Stacker>
    void drain(Stacker& st) {
        play_back(*this, st);
    }

    std::vector<record> objects;
};

/// The stacker finds its pool slot through its identifier hash.
struct oms_hashed : oms_executor<no_tail> {};

/// The record carries the stacker's slot index, on its second line.
struct oms_user_data : oms_executor<user_data_tail> {
    void set_order_user_data(const order_id_t& id, std::uint32_t v) noexcept {
        rec(id).tail.user_data = v;
    }
    [[nodiscard]] std::uint32_t get_order_user_data(const order_id_t& id) const noexcept {
        return rec(id).tail.user_data;
    }
};

/// The record hosts the stacker's state, on its second line.
struct oms_hosted : oms_executor<hosted_tail> {
    static constexpr price_t unacked_price = k_unacked;

    slick::stacker::hosted_ref hosted(const order_id_t& id) noexcept {
        record& r = rec(id);
        return {r.tail.stacker, r.acked_price, as_signed(r.acked_qty), as_signed(r.filled_qty)};
    }
    void release_hosted(const order_id_t&) noexcept {}

private:
    static const std::int64_t& as_signed(const std::uint64_t& v) noexcept {
        return reinterpret_cast<const std::int64_t&>(v);
    }
};

/// A fill as an execution report through the order manager: find the record
/// and check it, let the stacker see the fill, then write the record. The check
/// reads the record's identifier on its first line and, unless `ReadsStatus` is
/// off, its status on the second. Without records, the stacker alone.
template <bool ReadsStatus = true, class Executor, class Stacker>
inline void report_fill(Executor& exec, Stacker& st, typename Executor::order_id_t id, qty_t qty,
                        price_t price) {
    if constexpr (KeepsRecords<Executor>) {
        const auto& r = exec.rec(id);
        if (r.oid != id || (ReadsStatus && r.status == k_status_canceled)) [[unlikely]] {
            return;
        }
        st.on_filled(id, qty, price);
        exec.after_filled(id, qty);
    } else {
        st.on_filled(id, qty, price);
    }
}

inline stacker_config make_config(int levels) {
    stacker_config cfg;
    cfg.tick_size = 25;
    cfg.levels = static_cast<std::uint16_t>(levels);
    cfg.stack_qty = 10;
    cfg.ack_required = false;
    cfg.prefer_modify = true;
    return cfg;
}

inline constexpr price_t k_base = 1'000'000;

/// An order the stack placed, with the price it rests at.
template <class Executor>
struct placed {
    typename Executor::order_id_t id;
    price_t price;
};

/// Build the stack for `quote_qty` and return the orders it placed whose price
/// satisfies `keep_order`.
template <class Executor, class Pred>
std::vector<placed<Executor>> build(Executor& exec,
                                    slick::stacker::stacker<Executor, side_t::buy>& st,
                                    qty_t quote_qty, Pred keep_order) {
    st.quote(k_base, quote_qty);
    st.reconcile();
    std::vector<placed<Executor>> orders;
    orders.reserve(exec.pending.size());
    for (const auto& m : exec.pending) {
        if (m.kind == Executor::k_place && keep_order(m.price)) {
            orders.push_back({m.id, m.price});
        }
    }
    exec.drain(st);
    return orders;
}

inline constexpr auto k_any_order = [](price_t) { return true; };

inline stacker_config event_config(int levels, qty_t slice) {
    auto cfg = make_config(levels);
    cfg.stack_qty = 100;
    cfg.max_order_qty = slice;
    cfg.max_orders_per_level = 64;
    return cfg;
}

/// Resting size large enough that no order completes however many unit fills a
/// run delivers. Rebuilding the stack mid-run would need PauseTiming, whose own
/// cost is two orders of magnitude larger than the thing being measured, and an
/// order that finished would turn every later fill into a failed lookup.
inline constexpr qty_t k_bottomless = 1'000'000'000'000;

inline stacker_config fill_config() {
    auto cfg = event_config(8, k_bottomless);
    cfg.stack_qty = k_bottomless;
    return cfg;
}

/// 64 orders, 8 at each of 8 levels, so events spread over orders whose state
/// can go cold between two of them. No run of unit fills finishes one.
inline constexpr qty_t k_spread_slice = 100'000'000'000;
inline constexpr qty_t k_spread_level_qty = 8 * k_spread_slice;

inline stacker_config spread_config() {
    auto cfg = event_config(7, k_spread_slice);
    cfg.stack_qty = k_spread_level_qty;
    return cfg;
}

}  // namespace bench_support
