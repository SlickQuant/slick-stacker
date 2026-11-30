// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT
//
// What only hosting has: the contract with the executor's order object. The
// rest of the behaviour is the same suite again, built against
// `mock_executor_hosted` into slick-stacker-tests-hosted.

#include <gtest/gtest.h>

#include <cstring>
#include <limits>

#include "harness.hpp"

using namespace testing_support;
using slick::stacker::k_null_price;
using slick::stacker::side_t;

namespace {

stacker_config top_only_cfg() {
    stacker_config cfg;
    cfg.tick_size = 10;
    cfg.levels = 0;
    cfg.ack_required = false;
    return cfg;
}

using hosted_harness = harness<side_t::buy, mock_executor_hosted>;
using pool_harness = harness<side_t::buy, mock_executor>;

constexpr price_t k_unacked = mock_executor_hosted::unacked_price;

mock_executor::order_id_t placed_at(const mock_executor& exec, price_t px) {
    for (const auto& m : exec.log) {
        if (m.type == mock_executor::kind::place && m.price == px) {
            return m.id;
        }
    }
    return mock_executor::invalid_order_id;
}

}  // namespace

// The stacker never fills the executor's acknowledged price in for it. Until
// the venue answers, the field keeps the executor's own sentinel.
TEST(StackerHosted, AckedPriceStaysUnackedUntilTheAck) {
    hosted_harness h{top_only_cfg()};
    h.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);
    ASSERT_NE(id, mock_executor::invalid_order_id);
    EXPECT_EQ(h.exec.object(id).acked_price, k_unacked);
    EXPECT_EQ(h.exec.object(id).acked_qty, 0u);
    EXPECT_EQ(h.working(1000), 25);
    ASSERT_CONSISTENT(h);

    h.ack_all();
    EXPECT_EQ(h.exec.object(id).acked_price, 1000);
    EXPECT_EQ(h.exec.object(id).acked_qty, 25u);
    EXPECT_EQ(h.acked(1000), 25);
    EXPECT_CONSISTENT(h);
}

// A fill that beats the acknowledgement is allowed for on read, so the
// executor's acked_qty stays what the venue acknowledged, and the levels match
// the stacker's own pool at every step.
TEST(StackerHosted, FillBeforeTheAckLeavesAckedQtyAlone) {
    hosted_harness h{top_only_cfg()};
    pool_harness p{top_only_cfg()};
    h.quote(1000, 25);
    p.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);
    ASSERT_EQ(id, placed_at(p.exec, 1000));

    h.fill(id, 10);
    p.fill(id, 10);
    EXPECT_EQ(h.exec.object(id).acked_qty, 0u);
    EXPECT_EQ(h.exec.object(id).filled_qty, 10u);
    EXPECT_EQ(h.working(1000), p.working(1000));
    EXPECT_EQ(h.acked(1000), p.acked(1000));
    ASSERT_CONSISTENT(h);

    h.ack_all();
    p.ack_all();
    EXPECT_EQ(h.exec.object(id).acked_qty, 25u);
    EXPECT_EQ(h.working(1000), p.working(1000));
    EXPECT_EQ(h.acked(1000), p.acked(1000));
    EXPECT_CONSISTENT(h);
}

// An acknowledgement for less than has already gone, as from a venue reporting
// a stale size, leaves nothing resting, and pool and hosting agree on it.
TEST(StackerHosted, UnderAcknowledgementAgreesWithThePool) {
    hosted_harness h{top_only_cfg()};
    pool_harness p{top_only_cfg()};
    h.quote(1000, 25);
    p.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);
    ASSERT_EQ(id, placed_at(p.exec, 1000));

    h.fill(id, 10);
    p.fill(id, 10);
    h.st.on_accepted(id, 1000, 5);
    p.st.on_accepted(id, 1000, 5);
    EXPECT_EQ(p.acked(1000), 0) << "nothing rests once more has gone than was acked";
    EXPECT_EQ(h.acked(1000), p.acked(1000));
    EXPECT_EQ(h.working(1000), p.working(1000));
    EXPECT_EQ(h.st.live_order_count(), p.st.live_order_count());
    EXPECT_CONSISTENT(h);
    EXPECT_CONSISTENT(p);
}

// An executor that gets the hosted interface nearly right -- here `hosted`
// returns its own struct -- is told so at compile time; the stacker
// static_asserts on exactly this pair.
struct near_miss_executor : mock_executor {
    struct my_ref {
        slick::stacker::order_state& state;
    };
    static constexpr price_t unacked_price = k_null_price;
    my_ref hosted(const order_id_t&);
    void release_hosted(const order_id_t&) {}
};
static_assert(slick::stacker::DeclaresHostedOrders<near_miss_executor>);
static_assert(!slick::stacker::HasHostedOrders<near_miss_executor>);
static_assert(!slick::stacker::DeclaresHostedOrders<mock_executor>);

// A pool executor naming its own sentinel `unacked_price` is not mistaken for a
// half-done hosting one, and builds a stacker as before.
struct sentinel_only_executor : mock_executor {
    static constexpr price_t unacked_price = k_null_price;
};
static_assert(!slick::stacker::DeclaresHostedOrders<sentinel_only_executor>);
static_assert(sizeof(slick::stacker::stacker<sentinel_only_executor, side_t::buy, test_traits>) >
              0);

// Every other way to get the calls wrong is told so too, not only the ones a
// call with a const identifier can see. `compile_fail_hosted.cpp` checks that
// the stacker refuses the first of these.
template <class Executor>
constexpr bool k_rejected =
    slick::stacker::DeclaresHostedOrders<Executor> && !slick::stacker::HasHostedOrders<Executor>;
using slick::stacker::hosted_ref;

struct mutable_id_executor : sentinel_only_executor {
    hosted_ref hosted(order_id_t&);
    void release_hosted(order_id_t&);
};
static_assert(k_rejected<mutable_id_executor>);

struct overloaded_hosted_executor : sentinel_only_executor {
    hosted_ref hosted(order_id_t&&);
    hosted_ref hosted(const order_id_t&, side_t);
};
static_assert(k_rejected<overloaded_hosted_executor>);

struct overloaded_release_executor : sentinel_only_executor {
    void release_hosted(order_id_t&&);
    void release_hosted(const order_id_t&, side_t);
};
static_assert(k_rejected<overloaded_release_executor>);

class private_hosting_executor : public sentinel_only_executor {
    hosted_ref hosted(const order_id_t&);
    void release_hosted(const order_id_t&);
};
static_assert(k_rejected<private_hosting_executor>);

// Nothing can derive from a final class, so one is probed by naming its
// members, then by calling them. Each of these only one probe can see.
struct final_hosted_executor final : sentinel_only_executor {
    hosted_ref hosted(const order_id_t&, side_t);
};
static_assert(k_rejected<final_hosted_executor>);

struct final_release_executor final : sentinel_only_executor {
    void release_hosted(const order_id_t&, side_t);
};
static_assert(k_rejected<final_release_executor>);

struct final_hosted_lvalue_executor final : sentinel_only_executor {
    hosted_ref hosted(order_id_t&);
    hosted_ref hosted(order_id_t&, side_t);
};
static_assert(k_rejected<final_hosted_lvalue_executor>);

struct final_release_lvalue_executor final : sentinel_only_executor {
    void release_hosted(order_id_t&);
    void release_hosted(order_id_t&, side_t);
};
static_assert(k_rejected<final_release_lvalue_executor>);

struct final_hosted_rvalue_executor final : sentinel_only_executor {
    hosted_ref hosted(order_id_t&&);
    hosted_ref hosted(order_id_t&&, side_t);
};
static_assert(k_rejected<final_hosted_rvalue_executor>);

struct final_release_rvalue_executor final : sentinel_only_executor {
    void release_hosted(order_id_t&&);
    void release_hosted(order_id_t&&, side_t);
};
static_assert(k_rejected<final_release_rvalue_executor>);

// Asking does not need `E` to be easy to derive from. Nothing can derive from
// the first three, though none is a final class. The second gets the calls
// wrong, and is still told.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wfinal-dtor-non-final-class"
#endif
struct final_destructor_executor : mock_executor {
    virtual ~final_destructor_executor() final = default;
};
static_assert(!slick::stacker::DeclaresHostedOrders<final_destructor_executor>);

struct final_destructor_hosting_executor : sentinel_only_executor {
    virtual ~final_destructor_hosting_executor() final = default;
    hosted_ref hosted(order_id_t&);
    void release_hosted(order_id_t&);
};
static_assert(k_rejected<final_destructor_hosting_executor>);
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct deleted_destructor_executor : mock_executor {
    virtual ~deleted_destructor_executor() = delete;
};
static_assert(!slick::stacker::DeclaresHostedOrders<deleted_destructor_executor>);
static_assert(
    sizeof(slick::stacker::stacker<deleted_destructor_executor, side_t::buy, test_traits>) > 0);

class awkward_executor : public mock_executor {
public:
    explicit awkward_executor(int& n) : n_{n} {}
    awkward_executor(const awkward_executor&) = delete;
    awkward_executor& operator=(const awkward_executor&) = delete;
    virtual void send() = 0;
    int& n_;

private:
    ~awkward_executor() = default;
};
static_assert(!slick::stacker::DeclaresHostedOrders<awkward_executor>);
static_assert(sizeof(slick::stacker::stacker<awkward_executor, side_t::buy, test_traits>) > 0);

TEST(StackerHosted, ExecutorWithAFinalDestructorKeepsAPool) {
    harness<side_t::buy, final_destructor_executor> h{top_only_cfg()};
    h.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);
    ASSERT_NE(id, mock_executor::invalid_order_id);
    h.ack_all();
    EXPECT_EQ(h.acked(1000), 25);
    h.fill(id, 5);
    EXPECT_EQ(h.working(1000), 20);
    EXPECT_CONSISTENT(h);
}

// A final executor that hosts nothing, and one that hosts properly, by value.
struct final_pool_executor final : mock_executor {};
static_assert(!slick::stacker::DeclaresHostedOrders<final_pool_executor>);
static_assert(sizeof(slick::stacker::stacker<final_pool_executor, side_t::buy, test_traits>) > 0);

struct final_by_value_executor final : sentinel_only_executor {
    hosted_ref hosted(order_id_t);
    void release_hosted(order_id_t);
};
static_assert(slick::stacker::HasHostedOrders<final_by_value_executor>);

// The whole interface, but a sentinel that is not a constant: rejected by the
// concept, so it reaches the friendly assert rather than failing deep inside.
struct runtime_sentinel_executor : mock_executor_hosted {
    static inline price_t unacked_price = k_null_price;
};
static_assert(slick::stacker::DeclaresHostedOrders<runtime_sentinel_executor>);
static_assert(!slick::stacker::HasHostedOrders<runtime_sentinel_executor>);

// Before the first ack only the stacker knows where the order was placed. A
// fill reported without a price consumes that level's target, as in pool mode.
TEST(StackerHosted, PlacedPriceStandsInBeforeTheAck) {
    hosted_harness h{top_only_cfg()};
    pool_harness p{top_only_cfg()};
    h.quote(1000, 25);
    p.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);

    h.st.on_filled(id, 5, k_null_price);
    p.st.on_filled(id, 5, k_null_price);
    EXPECT_EQ(p.target(1000), 20);
    EXPECT_EQ(h.target(1000), p.target(1000));
    EXPECT_CONSISTENT(h);
}

// The executor adds every fill whole, so its counter can run past 2^63 and
// wrap. Two fills of INT64_MAX before the ack leave it at UINT64_MAX - 1, and a
// third of 3 at 1. The stacker's total still saturates as the pool's does, so
// the ack retires the order in both.
TEST(StackerHosted, FillTotalSaturatesWhenTheExecutorCounterWraps) {
    hosted_harness h{top_only_cfg()};
    pool_harness p{top_only_cfg()};
    h.quote(1000, 25);
    p.quote(1000, 25);
    const auto id = placed_at(h.exec, 1000);
    ASSERT_EQ(id, placed_at(p.exec, 1000));

    constexpr qty_t k_huge = std::numeric_limits<qty_t>::max();
    for (const qty_t q : {k_huge, k_huge, qty_t{3}}) {
        h.st.on_filled(id, q, 1000);
        p.st.on_filled(id, q, 1000);
        EXPECT_EQ(h.working(1000), p.working(1000));
        EXPECT_EQ(h.acked(1000), p.acked(1000));
        ASSERT_CONSISTENT(h);
    }
    EXPECT_EQ(h.exec.object(id).filled_qty, 1u);

    h.ack_all();
    p.ack_all();
    EXPECT_EQ(p.st.live_order_count(), 0);
    EXPECT_EQ(h.st.live_order_count(), 0);
    EXPECT_EQ(h.exec.released[id], 1);
    EXPECT_CONSISTENT(h);
}

// The stacker asks the executor where an order lives once per event, however
// often the handler and what it calls reach the order.
TEST(StackerHosted, ResolvesTheOrderOncePerEvent) {
    hosted_harness h{top_only_cfg()};
    h.quote(1000, 25);
    h.ack_all();
    const auto id = placed_at(h.exec, 1000);

    h.exec.hosted_calls = 0;
    h.st.on_queue_position(id, 7);
    EXPECT_EQ(h.exec.hosted_calls, 1);

    h.exec.hosted_calls = 0;
    h.fill(id, 5);
    EXPECT_EQ(h.exec.hosted_calls, 1);

    h.exec.hosted_calls = 0;
    h.fill(id, 20);  // finishes it
    EXPECT_EQ(h.exec.hosted_calls, 1);
    EXPECT_EQ(h.exec.released[id], 1);
    EXPECT_CONSISTENT(h);
}

// `prefetch` is only a hint: it asks the executor where the order lives, once,
// and changes nothing in either mode, for a known id or an unknown one.
TEST(StackerHosted, PrefetchChangesNothing) {
    hosted_harness h{top_only_cfg()};
    pool_harness p{top_only_cfg()};
    h.quote(1000, 25);
    p.quote(1000, 25);
    h.settle();
    p.settle();
    ASSERT_FALSE(h.st.dirty());
    ASSERT_FALSE(p.st.dirty());
    const auto id = placed_at(h.exec, 1000);
    const auto before = h.exec.object(id).state;

    h.exec.hosted_calls = 0;
    h.st.prefetch(id);
    EXPECT_EQ(h.exec.hosted_calls, 1);
    h.st.prefetch(999);
    p.st.prefetch(id);
    p.st.prefetch(999);
    EXPECT_EQ(std::memcmp(&h.exec.object(id).state, &before, sizeof before), 0);
    EXPECT_EQ(h.working(1000), 25);
    EXPECT_EQ(p.working(1000), 25);
    EXPECT_FALSE(h.st.dirty());
    EXPECT_FALSE(p.st.dirty());
    EXPECT_CONSISTENT(h);
    EXPECT_CONSISTENT(p);
}

template <class H, class Event>
int hosted_calls_during(H& h, Event&& event) {
    h.exec.hosted_calls = 0;
    event();
    return h.exec.hosted_calls;
}

// Once per event also on the paths that hand the order to helpers: rolling an
// adjusted booking back, refusing a modify, firing what was deferred onto an
// acknowledgement, and a refused cancel.
TEST(StackerHosted, ResolvesTheOrderOncePerEventThroughItsHelpers) {
    {
        hosted_harness h{top_only_cfg()};
        h.quote(1000, 25);
        const auto id = placed_at(h.exec, 1000);
        EXPECT_EQ(hosted_calls_during(h, [&] { h.st.on_accepted(id, 1000, 20); }), 1)
            << "an acknowledgement booking less than asked";
        EXPECT_EQ(h.working(1000), 20);
        EXPECT_CONSISTENT(h);
    }
    {
        hosted_harness h{top_only_cfg()};
        h.quote(1000, 25);
        h.ack_all();
        const auto id = placed_at(h.exec, 1000);
        h.st.quote(1000, 20);
        h.reconcile();
        ASSERT_EQ(h.exec.count(mock_executor::kind::modify), 1u);
        h.ignore_pending();
        EXPECT_EQ(hosted_calls_during(h, [&] { h.reject_modify(id); }), 1) << "a modify reject";
        EXPECT_CONSISTENT(h);
    }
    {
        auto cfg = top_only_cfg();
        cfg.ack_required = true;
        hosted_harness h{cfg};
        h.quote(1000, 25);
        const auto id = placed_at(h.exec, 1000);
        h.st.pull();
        h.reconcile();
        ASSERT_EQ(h.exec.count(mock_executor::kind::cancel), 0u) << "deferred onto the ack";
        EXPECT_EQ(hosted_calls_during(h, [&] { h.st.on_accepted(id, 1000, 25); }), 1)
            << "an acknowledgement firing a deferred cancel";
        EXPECT_EQ(h.exec.count(mock_executor::kind::cancel), 1u);
        EXPECT_EQ(hosted_calls_during(h, [&] { h.reject_cancel(id); }), 1) << "a cancel reject";
        EXPECT_CONSISTENT(h);
    }
    {
        auto cfg = top_only_cfg();
        cfg.ack_required = true;
        hosted_harness h{cfg};
        h.quote(1000, 25);
        const auto id = placed_at(h.exec, 1000);
        h.st.quote(1000, 20);
        h.reconcile();
        ASSERT_EQ(h.exec.count(mock_executor::kind::modify), 0u) << "deferred onto the ack";
        EXPECT_EQ(hosted_calls_during(h, [&] { h.st.on_accepted(id, 1000, 25); }), 1)
            << "an acknowledgement firing a deferred modify";
        EXPECT_EQ(h.exec.count(mock_executor::kind::modify), 1u);
        EXPECT_CONSISTENT(h);
    }
}

// Retiring an order forgets where it lived. The next order in its slot is
// changed before any event has looked it up, and every write must land in
// its own object, not the retired one's.
TEST(StackerHosted, NextOrderInARetiredSlotUsesItsOwnObject) {
    hosted_harness h{top_only_cfg()};
    h.quote(1000, 25);
    h.ack_all();
    const auto first = placed_at(h.exec, 1000);
    h.fill(first, 25);
    ASSERT_EQ(h.exec.released[first], 1);
    const slick::stacker::order_state retired = h.exec.object(first).state;

    h.quote(1000, 25);
    const auto second = h.last_placed();
    ASSERT_NE(second, first);
    ASSERT_EQ(h.exec.object(second).state.handle, retired.handle) << "expected the same slot";
    h.quote(1000, 10);  // shrink it, still unacknowledged
    ASSERT_FALSE(h.exec.log.empty());
    EXPECT_EQ(h.exec.log.back().id, second);
    EXPECT_NE(h.exec.object(second).state.state, slick::stacker::order_state_t::pending_new);
    EXPECT_EQ(std::memcmp(&h.exec.object(first).state, &retired, sizeof retired), 0);
    EXPECT_CONSISTENT(h);
}

// Every retired order is handed back exactly once, and no live one is.
TEST(StackerHosted, ReleasesEachRetiredOrderOnce) {
    auto cfg = top_only_cfg();
    cfg.levels = 1;
    cfg.stack_qty = 10;
    hosted_harness h{cfg};
    h.quote(1000, 25);
    h.ack_all();
    const auto top = placed_at(h.exec, 1000);
    const auto rung = placed_at(h.exec, 990);

    h.fill(top, 25);  // done by a fill
    EXPECT_EQ(h.exec.released[top], 1);
    EXPECT_EQ(h.exec.released.count(rung), 0u);
    ASSERT_CONSISTENT(h);

    h.st.pull();
    h.settle();  // done by a cancel
    EXPECT_EQ(h.exec.released[rung], 1);

    h.quote(1000, 25);
    const auto refused = h.last_placed();
    h.reject_new(refused);  // done by a reject
    EXPECT_EQ(h.exec.released[refused], 1);

    for (const auto& m : h.exec.log) {
        if (m.type != mock_executor::kind::place) {
            continue;
        }
        const auto it = h.exec.released.find(m.id);
        const bool live = h.exec.object(m.id).state.owner != 0;
        EXPECT_EQ(it == h.exec.released.end(), live) << "order " << m.id;
        if (it != h.exec.released.end()) {
            EXPECT_EQ(it->second, 1) << "order " << m.id;
        }
    }
    EXPECT_CONSISTENT(h);
}

// One executor, two stackers: an event for one stacker's order delivered to
// the other changes nothing, and neither does one for an order nobody placed.
TEST(StackerHosted, IgnoresOrdersItDoesNotOwn) {
    using buy_stacker = slick::stacker::stacker<mock_executor_hosted, side_t::buy, test_traits>;
    using sell_stacker = slick::stacker::stacker<mock_executor_hosted, side_t::sell, test_traits>;
    mock_executor_hosted exec;
    buy_stacker buy{exec, top_only_cfg()};
    sell_stacker sell{exec, top_only_cfg()};
    buy.quote(1000, 25);
    buy.reconcile();
    sell.quote(1010, 25);
    sell.reconcile();
    const auto bid = placed_at(exec, 1000);
    const auto before = exec.snap(bid);

    sell.on_queue_position(bid, 7);
    sell.on_filled(bid, 5, 1000);
    sell.on_canceled(bid, 0);
    sell.on_rejected(bid, reject_reason_t::terminal);
    sell.on_accepted(bid, 1000, 25);
    EXPECT_EQ(sell.working_at(1010), 25);
    EXPECT_EQ(buy.working_at(1000), 25);
    EXPECT_EQ(exec.released.count(bid), 0u);
    EXPECT_TRUE(exec.snap(bid) == before);

    const mock_executor::order_id_t nobody = 999;
    buy.on_filled(nobody, 5, 1000);
    buy.on_accepted(nobody, 1000, 25);
    EXPECT_EQ(buy.working_at(1000), 25);
    EXPECT_EQ(exec.released.count(nobody), 0u);

    EXPECT_TRUE(buy.validate());
    EXPECT_TRUE(sell.validate());
}

// The levels rest on the executor keeping its fields by the contract. One that
// also lowers acked_qty on a partial cancel, as many order managers do on a
// restatement, counts the trim twice, and validate() says so.
TEST(StackerHosted, ValidateCatchesAnExecutorThatBreaksTheContract) {
    hosted_harness h{top_only_cfg()};
    h.quote(1000, 25);
    h.ack_all();
    const auto id = placed_at(h.exec, 1000);

    h.unsolicited_cancel(id, 5);
    EXPECT_EQ(h.acked(1000), 20);
    ASSERT_CONSISTENT(h);

    h.exec.object(id).acked_qty -= 5;
    EXPECT_FALSE(h.st.validate());
}
