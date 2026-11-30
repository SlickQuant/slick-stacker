// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <slick/stacker/concepts.hpp>
#include <slick/stacker/config.hpp>
#include <slick/stacker/detail/order_slot.hpp>
#include <slick/stacker/hosted.hpp>
#include <slick/stacker/types.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>

SLICK_STACKER_NAMESPACE_BEGIN
namespace detail {

/// What the stacker keeps itself for a hosted order: its place in a level's
/// queue, its identifier, and the price it was placed at. Only list walks,
/// sends and the paths before the first acknowledgement read it, so an event
/// on an acknowledged order never touches it.
template <OrderIdLike Id>
struct link_entry {
    /// Price the order was placed at; `k_null_price` while the entry is free.
    price_t placed_price = k_null_price;
    Id id{};
    slot_index_t next = k_null_slot;
    slot_index_t prev = k_null_slot;

    [[nodiscard]] constexpr bool active() const noexcept { return placed_price != k_null_price; }
    constexpr void mark_free() noexcept { placed_price = k_null_price; }
};
static_assert(sizeof(link_entry<std::uint32_t>) == 16 && sizeof(link_entry<std::uint64_t>) == 24,
              "link_entry sizes are documented");

/// Where one hosted order's state lives: a `hosted_ref` as pointers, so the
/// stacker can keep it from finding the order to the end of the event.
struct hosted_where {
    order_state* state = nullptr;
    const price_t* acked_price = nullptr;
    const qty_t* acked_qty = nullptr;
    const qty_t* filled_qty = nullptr;

    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE static hosted_where of(const hosted_ref& h) noexcept {
        return {&h.state, &h.acked_price, &h.acked_qty, &h.filled_qty};
    }
};

/// Copies of the executor fields an event changes, held for that one handler.
/// The executor writes its order object only after the handler returns, so the
/// handler, and everything it calls, reads and writes these instead.
struct venue_overlay {
    slot_index_t si = k_null_slot;  ///< the order the copies belong to, or none
    price_t acked_price = 0;
    qty_t acked_qty = 0;
    qty_t filled = 0;
};

/// `clamp_qty` without a branch on the sign. The executor's quantities are read
/// several times on every event, and are next to never out of range.
[[nodiscard]] SLICK_STACKER_ALWAYS_INLINE constexpr qty_t clamp_read(qty_t q) noexcept {
    q &= ~(q >> 63);  // a negative quantity reads as zero
    return q < k_max_qty ? q : k_max_qty;
}

// The three executor fields below are views a `hosted_slot` holds by value.
// Each copies like the pointers it is, so the slot can be passed and
// returned, but assigning one to another is deleted: `a = b` must copy the
// value `b` reads, never re-point `a`.

/// The executor's `acked_price`, which holds `Unacked` until the venue first
/// acknowledges the order. Until then the price the order was placed at
/// stands in for it.
template <price_t Unacked>
struct acked_price_ref {
    const price_t* read;
    price_t* write;  ///< the overlay, or null: the order object is never written
    const price_t* placed;

    constexpr acked_price_ref(const price_t* r, price_t* w, const price_t* p) noexcept
        : read(r), write(w), placed(p) {}
    acked_price_ref(const acked_price_ref&) = default;

    SLICK_STACKER_ALWAYS_INLINE constexpr operator price_t() const noexcept {
        return *read == Unacked ? *placed : *read;
    }
    constexpr acked_price_ref& operator=(price_t v) noexcept {
        SLICK_STACKER_ASSERT(write != nullptr);
        *write = v;
        return *this;
    }
    acked_price_ref& operator=(const acked_price_ref&) = delete;
};

/// What a fill total that has saturated reads as.
inline constexpr qty_t k_saturated_fill = k_max_qty;

/// Where to read the executor's `filled_qty` from. The executor adds every fill
/// whole, so past `k_max_qty` its counter can run beyond 2^63 and wrap to
/// anything. Once the stacker's own total gets there, `flag_fill_saturated`
/// sends the read to `k_saturated_fill` instead. Chosen once per view, so each
/// read stays a plain load.
[[nodiscard]] SLICK_STACKER_ALWAYS_INLINE const qty_t* filled_source(
    const qty_t& raw, const order_state& st) noexcept {
    return (st.flags & slot_flags::flag_fill_saturated) != 0 ? &k_saturated_fill : &raw;
}

/// The executor's `acked_qty`, raised to what has already gone. A fill or a
/// cancel can beat the acknowledgement out of the venue, and whatever it did
/// was by definition working. `order_slot` stores that pull-up; here it is
/// applied on read, so the executor's field stays exactly what the venue
/// acknowledged. The executor stores quantities as they arrived, so both are
/// clamped to `[0, k_max_qty]` here, where `order_slot` clamps on the way in.
struct acked_qty_ref {
    const qty_t* read;
    qty_t* write;
    const qty_t* filled;
    const qty_t* canceled;

    constexpr acked_qty_ref(const qty_t* r, qty_t* w, const qty_t* f, const qty_t* c) noexcept
        : read(r), write(w), filled(f), canceled(c) {}
    acked_qty_ref(const acked_qty_ref&) = default;

    SLICK_STACKER_ALWAYS_INLINE constexpr operator qty_t() const noexcept {
        return std::max(clamp_read(*read), clamp_read(*filled) + *canceled);
    }
    constexpr acked_qty_ref& operator=(qty_t v) noexcept {
        SLICK_STACKER_ASSERT(write != nullptr);
        *write = v;
        return *this;
    }
    acked_qty_ref& operator=(const acked_qty_ref&) = delete;
};

/// The executor's `filled_qty` from `filled_source`, clamped like
/// `acked_qty_ref`. Writing the saturated total sets `flag_fill_saturated`,
/// which outlives the event's overlay.
struct filled_ref {
    const qty_t* read;
    qty_t* write;
    std::uint8_t* flags;

    constexpr filled_ref(const qty_t* r, qty_t* w, std::uint8_t* fl) noexcept
        : read(r), write(w), flags(fl) {}
    filled_ref(const filled_ref&) = default;

    SLICK_STACKER_ALWAYS_INLINE constexpr operator qty_t() const noexcept {
        return clamp_read(*read);
    }
    constexpr filled_ref& operator=(qty_t v) noexcept {
        SLICK_STACKER_ASSERT(write != nullptr);
        *write = v;
        if (v >= k_max_qty) [[unlikely]] {
            *flags |= slot_flags::flag_fill_saturated;
        }
        return *this;
    }
    filled_ref& operator=(const filled_ref&) = delete;
};

/// One hosted order seen as an `order_slot`: the same member names, each
/// referring to wherever that field lives -- the `order_state` in the
/// executor's order object, the stacker's `link_entry`, or the executor's own
/// fields. The stacker's handlers are written once against either.
template <OrderIdLike Id, price_t Unacked>
struct hosted_slot : slot_logic<hosted_slot<Id, Unacked>> {
    Id& id;
    qty_t& qty_in_front;
    std::int32_t& linked_depth;
    slot_index_t& next;
    slot_index_t& prev;
    order_state_t& state;
    std::uint8_t& inflight_modifies;
    pending_action_t& pending;
    order_type_t& order_type;
    std::uint8_t& flags;
    price_t& price;
    acked_price_ref<Unacked> acked_price;
    qty_t& order_qty;
    acked_qty_ref acked_qty;
    filled_ref filled;
    qty_t& canceled;

    /// Executor fields read from the order object, never written.
    SLICK_STACKER_ALWAYS_INLINE hosted_slot(link_entry<Id>& ln, const hosted_where& w) noexcept
        : hosted_slot(ln, *w.state, w.acked_price, w.acked_qty,
                      filled_source(*w.filled_qty, *w.state), nullptr, nullptr, nullptr) {}

    /// Executor fields read from and written to the event's overlay.
    SLICK_STACKER_ALWAYS_INLINE hosted_slot(link_entry<Id>& ln, order_state& st,
                                            venue_overlay& ov) noexcept
        : hosted_slot(ln, st, &ov.acked_price, &ov.acked_qty, &ov.filled, &ov.acked_price,
                      &ov.acked_qty, &ov.filled) {}

private:
    SLICK_STACKER_ALWAYS_INLINE hosted_slot(link_entry<Id>& ln, order_state& st, const price_t* ap,
                                            const qty_t* aq, const qty_t* f, price_t* ap_w,
                                            qty_t* aq_w, qty_t* f_w) noexcept
        : id(ln.id),
          qty_in_front(st.qty_in_front),
          linked_depth(st.linked_depth),
          next(ln.next),
          prev(ln.prev),
          state(st.state),
          inflight_modifies(st.inflight_modifies),
          pending(st.pending),
          order_type(st.order_type),
          flags(st.flags),
          price(st.price),
          acked_price{ap, ap_w, &ln.placed_price},
          order_qty(st.order_qty),
          acked_qty{aq, aq_w, f, &st.canceled},
          filled{f, f_w, &st.flags},
          canceled(st.canceled) {}
};

/// Placeholder for `hosted_slot_for` when the executor does not host.
struct no_hosted_slot {};

template <class E, bool = HasHostedOrders<E>>
struct hosted_slot_for {
    using type = no_hosted_slot;
};
template <class E>
struct hosted_slot_for<E, true> {
    using type = hosted_slot<typename E::order_id_t, static_cast<price_t>(E::unacked_price)>;
};

/// A tag no other stacker in the process holds, marking the order states it
/// owns. Taken once, at construction; 0 is never handed out.
[[nodiscard]] inline std::uint32_t next_owner_tag() noexcept {
    static std::atomic<std::uint32_t> next{1};
    std::uint32_t tag = next.fetch_add(1, std::memory_order_relaxed);
    while (tag == 0) [[unlikely]] {
        tag = next.fetch_add(1, std::memory_order_relaxed);
    }
    return tag;
}

}  // namespace detail
SLICK_STACKER_NAMESPACE_END
