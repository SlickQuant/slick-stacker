// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <slick/stacker/config.hpp>
#include <slick/stacker/types.hpp>

#include <cstdint>

SLICK_STACKER_NAMESPACE_BEGIN

/// The stacker's own per-order state, kept inside the executor's order object
/// when the executor opts into hosting (see `HasHostedOrders`).
///
/// Opaque to the executor: embed one per order object, value-initialise it
/// (all zero) when the order object is created, and never touch it again. All
/// zero means "not the stacker's".
struct alignas(8) order_state {
    price_t price = 0;       ///< price we want the order resting at
    qty_t order_qty = 0;     ///< quantity as of our most recent request
    qty_t canceled = 0;      ///< cumulative quantity the venue cancelled
    qty_t qty_in_front = 0;  ///< market quantity ahead, from `on_queue_position`
    std::int32_t linked_depth = 0;
    std::uint32_t owner = 0;  ///< tag of the stacker that owns it; 0 for none
    slot_index_t handle = 0;  ///< the stacker's index for this order
    order_state_t state = order_state_t::free;
    std::uint8_t inflight_modifies = 0;
    pending_action_t pending = pending_action_t::none;
    order_type_t order_type = order_type_t::limit;
    std::uint8_t flags = 0;
    std::uint8_t reserved = 0;
};
static_assert(sizeof(order_state) == 48, "order_state must stay 48 bytes");

/// What the executor hands back for one order: the stacker's `order_state`,
/// and the three fields of the executor's own order object the stacker reads.
///
/// The stacker never writes those three. The executor updates them after each
/// event call: `acked_price` and `acked_qty` to exactly what it passed to
/// `on_accepted`/`on_replaced`, `filled_qty` by exactly the `fill_qty` it
/// passed to `on_filled` when that was positive, and at no other time.
/// `acked_price` holds the executor's `unacked_price` until the first
/// acknowledgement; `acked_qty` and `filled_qty` start at zero. The object
/// they live in must not move or be reused while the stacker holds the order:
/// it keeps a pointer into it for the length of each event, across its own
/// calls to `place`, `modify` and `cancel`.
struct hosted_ref {
    order_state& state;
    const price_t& acked_price;
    const qty_t& acked_qty;
    const qty_t& filled_qty;
};

SLICK_STACKER_NAMESPACE_END
