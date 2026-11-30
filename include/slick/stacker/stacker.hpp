// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <slick/stacker/concepts.hpp>
#include <slick/stacker/config.hpp>
#include <slick/stacker/detail/hosted_slot.hpp>
#include <slick/stacker/detail/id_index.hpp>
#include <slick/stacker/detail/level.hpp>
#include <slick/stacker/detail/level_ring.hpp>
#include <slick/stacker/detail/order_slot.hpp>
#include <slick/stacker/detail/slot_pool.hpp>
#include <slick/stacker/stacker_config.hpp>
#include <slick/stacker/types.hpp>

#include <algorithm>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>

SLICK_STACKER_NAMESPACE_BEGIN

/// Maintains a stack of resting orders on one side of one instrument.
///
/// The caller supplies a single price and quantity; the stacker builds that
/// quote plus a configured ladder of levels behind it, and then keeps the whole
/// thing in agreement with the venue as acknowledgements, fills, cancels and
/// rejects arrive.
///
/// ### Usage
///
///     my_executor exec;
///     stacker_config cfg;
///     cfg.tick_size = 25;
///     cfg.levels = 3;
///     cfg.stack_qty = 10;
///     stacker<my_executor, side_t::buy> s{exec, cfg};
///
///     s.quote(500'000, 25);   // 25 at the top, 10 on each of the 3 below
///     s.reconcile();          // sends the orders
///
///     // ... later, from the order-entry callback thread ...
///     s.on_accepted(id, px, qty);
///     s.on_filled(id, 5, px);
///     s.reconcile();          // one pass for the whole event batch
///
/// ### Event handlers never send
///
/// Every `on_*` handler updates state and marks the stacker dirty; none of them
/// send a message. Work happens in `reconcile()`, which the caller runs once
/// after draining a batch of events. A burst of twenty fills therefore costs
/// one recalculation rather than twenty, and no intermediate state ever reaches
/// the wire.
///
/// ### Threading
///
/// Single-threaded and lock-free: no mutexes, and no atomics or allocation
/// after construction. Deliver market data and order events on the same thread that
/// calls `quote` and `reconcile`. If they arrive on another thread, hand them
/// across with an SPSC queue and drain it before reconciling.
template <OrderExecutor Executor, side_t Side, class Traits = default_traits>
class stacker {
public:
    using executor_type = Executor;
    using order_id_t = typename Executor::order_id_t;
    using traits_type = Traits;

    static constexpr side_t side = Side;

private:
    /// The executor keeps each order's state in its own order object, and the
    /// stacker only the queue links. See `HasHostedOrders`.
    static constexpr bool k_hosted = HasHostedOrders<Executor>;
    static_assert(k_hosted || !DeclaresHostedOrders<Executor>,
                  "the executor has a member named hosted or release_hosted but does not satisfy "
                  "HasHostedOrders: both must take a const order_id_t&, hosted must return "
                  "hosted_ref, and unacked_price must be constexpr; see concepts.hpp");

    using ring_type = detail::level_ring<Side, Traits::level_capacity>;
    using slot_type = detail::order_slot<order_id_t>;
    using hosted_slot_type = typename detail::hosted_slot_for<Executor>::type;
    using pool_type =
        detail::slot_pool<std::conditional_t<k_hosted, detail::link_entry<order_id_t>, slot_type>,
                          Traits::max_orders>;
    using level_type = detail::level;

    /// An order's state as the handlers see it: the stacker's own slot, or a
    /// view of one the executor hosts. The flag constants are `slot_type`'s in
    /// both cases.
    using slot_ref = std::conditional_t<k_hosted, hosted_slot_type, slot_type&>;
    using slot_cref = std::conditional_t<k_hosted, const hosted_slot_type&, const slot_type&>;
    /// How a helper that writes takes a `slot_ref` it is handed.
    using slot_mref = std::conditional_t<k_hosted, hosted_slot_type&, slot_type&>;

    /// Sized at twice the order pool so the table never runs above half load,
    /// which is where linear probing stays at roughly one probe per lookup.
    static constexpr std::uint32_t k_index_capacity =
        detail::next_pow2(static_cast<std::uint32_t>(Traits::max_orders) * 2u);

    using index_type = std::conditional_t<HasOrderUserData<Executor> || k_hosted,
                                          detail::null_id_index<order_id_t>,
                                          detail::id_index<order_id_t, k_index_capacity>>;

    /// What hosting adds: the event overlay and this stacker's owner tag.
    struct hosted_extra {
        detail::venue_overlay ovl{};
        std::uint32_t owner = 0;
    };
    struct no_extra {};
    using extra_type = std::conditional_t<k_hosted, hosted_extra, no_extra>;

    /// An event's order as `lookup` found it: its slot and, with hosting, where
    /// its state lives. A handler passes it on by value, so the order is
    /// resolved once per event and stays in registers.
    struct found_order {
        slot_index_t si = k_null_slot;
        SLICK_STACKER_NO_UNIQUE_ADDRESS
        std::conditional_t<k_hosted, detail::hosted_where, no_extra> where{};
    };

public:
    stacker(Executor& exec, const stacker_config& cfg) noexcept : exec_(&exec) {
        if constexpr (k_hosted) {
            extra_.owner = detail::next_owner_tag();
        }
        configure(cfg);
    }

    stacker(const stacker&) = delete;
    stacker& operator=(const stacker&) = delete;

    // -----------------------------------------------------------------------
    // Quoting
    // -----------------------------------------------------------------------

    /// Set the top of the stack. The levels behind it follow from the config.
    ///
    /// A `qty` of zero pulls the top level only and leaves the ladder behind it
    /// working -- useful for stepping away from the touch without giving up
    /// depth. Use `pull()` to take everything out.
    ///
    /// A `price` outside `price_in_range` quotes nothing, as does one whose
    /// ladder would reach past it: the next `reconcile()` takes the stack out
    /// as if it had been pulled. `qty` is clamped to `[0, k_max_qty]`.
    void quote(price_t price, qty_t qty) noexcept {
        if (!price_in_range(price)) [[unlikely]] {
            price = k_null_price;
        }
        if (qty < 0 || qty > k_max_qty) [[unlikely]] {
            qty = clamp_qty(qty);
        }
        // Re-asserting the quote already in force is the most common call there
        // is. It cannot change the shape, so it must not cost a pass over the
        // band -- and it must not mark the stacker dirty, or every quiet tick
        // would drag a reconcile behind it.
        //
        // Unless a fill has eaten into a target since the last pass: then the
        // identical quote is the caller asking for that size back, and the
        // shape has to be laid down again.
        if (price == quote_price_ && qty == quote_qty_ && !pulled_ && !target_consumed_)
            [[likely]] {
            return;
        }
        quote_price_ = price;
        quote_qty_ = qty;
        pulled_ = false;
        shape_dirty_ = true;
        dirty_ = true;
    }

    /// Zero every target. The next `reconcile()` cancels the whole stack.
    void pull() noexcept {
        pulled_ = true;
        shape_dirty_ = true;
        dirty_ = true;
    }

    /// Lift every reject latch, so the next `reconcile()` tries again at the
    /// prices the venue terminally refused -- for when whatever made it refuse
    /// them, a risk limit or a price band, has since been dealt with. A latch
    /// also lifts on its own when a quote changes that level's target. Orders
    /// the venue would not modify stay that way.
    void clear_rejects() noexcept {
        if (!anchored_ || ring_.band_empty()) {
            return;
        }
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            level_type* l = ring_.peek(d);
            if (l != nullptr && l->rejected) {
                l->rejected = false;
                dirty_ = true;
            }
        }
    }

    /// True when there is work outstanding for `reconcile()`.
    [[nodiscard]] bool dirty() const noexcept { return dirty_; }

    /// Bring the venue into agreement with the current targets.
    ///
    /// Runs four passes over the live band of levels: reprice surplus orders
    /// into levels that need quantity, shrink what is still over target, top up
    /// what is still short, and release the levels that have gone quiet. A
    /// change of `order_type` prepends a fifth, which takes out the orders left
    /// carrying the old kind.
    void reconcile() noexcept {
        if (!dirty_) {
            return;
        }
        dirty_ = false;
        // Reset before the shape is applied: a grid rebuild there can already
        // have a cancel refused.
        needs_retry_ = false;

        if (shape_dirty_) {
            shape_dirty_ = false;
            apply_shape();
        }
        if (!anchored_) [[unlikely]] {
            return;
        }

        // An order a grid rebuild left behind is exposure no level accounts
        // for. If its cancel was refused, nothing else will ever retry it.
        if (orphan_retry_) [[unlikely]] {
            orphan_pass();
        }
        // Before anything else: an order of the wrong kind is not a candidate
        // for repricing or trimming, it is a candidate for removal. Taking it
        // out first also frees the quantity for the add pass to put back.
        if (retype_pending_) [[unlikely]] {
            retype_pass();
        }
        if (cfg_.prefer_modify) {
            reprice_pass();
        }
        reduce_pass();
        add_pass();

        ring_.shrink_band();

        // A refused message leaves real work undone with no event coming to
        // wake us up again, so stay dirty and try once more on the next pass.
        dirty_ = needs_retry_;

        if constexpr (HasFlush<Executor>) {
            exec_->flush();
        }
    }

    // -----------------------------------------------------------------------
    // Market data
    // -----------------------------------------------------------------------

    /// Publish the quantity resting in the public book at one of our prices.
    /// Only the queue-gap gate consults it, so this can be skipped entirely
    /// when `queue_gap` is zero. Prices outside the live band are ignored.
    ///
    /// The value is always recorded, but the stacker is only marked dirty when
    /// it opens the gate at a level that is waiting on it. A busy book feed
    /// therefore never turns into reconciles that have nothing to do.
    void on_book_level(price_t price, qty_t qty) noexcept {
        if (!anchored_) {
            return;
        }
        // Only the floor matters: `gap_behind` subtracts a non-negative queue
        // position from this, which a negative book could overflow.
        qty = std::max<qty_t>(qty, 0);
        const std::int32_t d = ring_.depth_of(price);
        if (d == detail::k_invalid_depth) {
            return;
        }
        level_type* l = ring_.peek(d);
        if (l == nullptr || l->market_qty == qty) {
            return;
        }
        const qty_t before = l->market_qty;
        l->market_qty = qty;
        // Only an update that opens the gate is worth a reconcile. At a busy
        // level the gate stays shut far more often than not, so its new state
        // is tested first, and its old state and the rest of what holds the
        // level back only on the rare update that passes.
        if (dirty_ || cfg_.queue_gap <= 0 || l->order_count == 0) {
            return;
        }
        slot_cref last = slot(l->tail);
        if (gap_met(last, qty) && !gap_met(last, before) && subject_to_queue_gap(*l)) {
            dirty_ = true;
        }
    }

    /// Publish the best price on the other side of the book. The stacker will
    /// not place an order that would cross it. Pass `k_null_price` to disable
    /// the check.
    void on_opposite_top(price_t price) noexcept {
        if (opposite_top_ != price) {
            opposite_top_ = price;
            dirty_ = true;
        }
    }

    /// Start fetching what an event for `id` will read first, so a caller
    /// draining several events can overlap the next one's cache misses with
    /// the work on this one. A hint: it changes no state, and a wrong `id`
    /// costs a wasted fetch. With hosting it calls `hosted(id)`, so pass ids
    /// the executor knows.
    ///
    /// Only what needs no load of its own to find is fetched. With hosting
    /// that is the lines holding the stacker's state and the executor's three
    /// fields, whatever the layout. With the hash it is the identifier index
    /// entry, and with the user-data hook nothing, since the slot index sits
    /// in your own order record: prefetch that record yourself. A hosted
    /// order's `link_entry` can't be fetched ahead either, because its index
    /// is in the state. Only `retire` reads it, so a fill that finishes an
    /// order still takes that miss, and no other event does.
    ///
    /// Hosted, the gain needs `hosted(id)` to find the object with no load of
    /// its own, `&orders[id]` for example. If it probes a map, that probe is
    /// the miss, and the fetch after it comes too late to help.
    void prefetch(const order_id_t& id) const noexcept {
        if constexpr (k_hosted) {
            [[maybe_unused]] const hosted_ref h = exec_->hosted(id);
            SLICK_STACKER_PREFETCH(&h.state);
            SLICK_STACKER_PREFETCH(reinterpret_cast<const char*>(&h.state) + sizeof(order_state) -
                                   1);
            SLICK_STACKER_PREFETCH(&h.acked_price);
            SLICK_STACKER_PREFETCH(&h.acked_qty);
            SLICK_STACKER_PREFETCH(&h.filled_qty);
        } else if constexpr (!HasOrderUserData<Executor>) {
            index_.prefetch(id);
        } else {
            (void)id;
        }
    }

    /// Publish how much market quantity is ahead of one of our orders. Feeds
    /// the queue-gap gate; without it, a non-zero `queue_gap` will hold the
    /// stacker to one order per level.
    ///
    /// Like `on_book_level`, this only marks the stacker dirty when the update
    /// opens the gate: the order is the last one at a level that is waiting on
    /// it, which is the only order the gate looks at.
    void on_queue_position(const order_id_t& id, qty_t qty_in_front) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        slot_ref s = slot(f);
        if (cfg_.queue_gap <= 0 || dirty_) {
            // Nothing to decide: the gate is off, or a reconcile is due anyway.
            s.qty_in_front = qty_in_front;
            s.set_flag(slot_type::flag_qp_valid);
            return;
        }
        const qty_t before = s.qty_in_front;
        const bool had = s.has_flag(slot_type::flag_qp_valid);
        if (had && before == qty_in_front) {
            return;
        }
        s.qty_in_front = qty_in_front;
        s.set_flag(slot_type::flag_qp_valid);
        // Tested in the same order as `on_book_level`: the gate only looks at
        // a level's last order, and only once it is live; then whether it is
        // open now, whether it was shut before, and whether the level is
        // waiting on it at all.
        if (s.state != order_state_t::live || !s.has_flag(slot_type::flag_linked)) {
            return;
        }
        const level_type* l = ring_.peek(s.linked_depth);
        if (l == nullptr || l->tail != si || !gap_behind(l->market_qty, qty_in_front)) {
            return;
        }
        if (!(had && gap_behind(l->market_qty, before)) && subject_to_queue_gap(*l)) {
            dirty_ = true;
        }
    }

    // -----------------------------------------------------------------------
    // Order events
    // -----------------------------------------------------------------------

    /// A new order was accepted. `price` and `qty` are what the venue booked,
    /// which is normally but not necessarily what we asked for.
    void on_accepted(const order_id_t& id, price_t price, qty_t qty) noexcept {
        on_confirmed(id, price, qty, /*is_replace=*/false);
    }

    /// A modify was accepted. `qty` is the new total order quantity, on the
    /// same basis as the quantity passed to `Executor::modify`.
    void on_replaced(const order_id_t& id, price_t price, qty_t qty) noexcept {
        on_confirmed(id, price, qty, /*is_replace=*/true);
    }

    /// An execution. `fill_qty` is this fill alone, not a running total.
    void on_filled(const order_id_t& id, qty_t fill_qty, price_t fill_price) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot || fill_qty <= 0) {
            return;
        }
        const overlay_scope overlay{*this, f};
        slot_ref s = slot(f);
        fill_qty = std::min(fill_qty, k_max_qty);

        detach(s);
        s.filled = std::min<qty_t>(s.filled + fill_qty, k_max_qty);
        pull_up_acked(s);
        attach(s);

        if (!cfg_.refill_on_fill) {
            // The caller's quote authorised this size once. Consume it, so the
            // stack does not silently re-arm quantity nobody asked for a second
            // time; the next quote() decides whether to put it back.
            consume_target(fill_price != k_null_price ? fill_price : price_t{s.acked_price},
                           fill_qty);
        }

        if (is_done(s)) {
            retire(f);
        }
        dirty_ = true;
    }

    /// An order was cancelled, by us or by the venue. `canceled_qty` is the
    /// quantity removed; pass 0 to mean "whatever was left".
    void on_canceled(const order_id_t& id, qty_t canceled_qty,
                     cancel_reason_t reason = cancel_reason_t::requested) noexcept {
        (void)reason;
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        // No overlay: a cancel changes none of the executor's fields.
        slot_ref s = slot(f);

        detach(s);
        const qty_t removed = canceled_qty > 0 ? std::min(canceled_qty, k_max_qty) : s.resting();
        s.canceled = std::min(s.canceled + removed, k_max_qty);
        pull_up_acked(s);
        s.pending = pending_action_t::none;
        s.state = order_state_t::live;
        if (s.resting() > 0) {
            // A partial removal -- the venue trimmed the order but left it
            // working. Adopt what is left as our intent and let reconcile
            // decide whether to make the quantity up elsewhere.
            s.order_qty = s.acked_qty;
        } else {
            // Gone for good, whatever we last asked for.
            s.order_qty = s.filled + s.canceled;
        }
        attach(s);

        if (is_done(s)) {
            retire(f);
        } else if (s.has_flag(slot_type::flag_orphaned)) {
            // A partial removal left an orphan working with no cancel behind
            // it. It belongs to no level, so only the orphan pass will act.
            mark_blocked(f);
        }
        dirty_ = true;
    }

    /// A new order was rejected: it never existed at the venue. Unless the
    /// reason is retryable, the price it was sent at is latched and gets no
    /// new quantity until its target changes -- see `reject_reason_t`.
    void on_rejected(const order_id_t& id, reject_reason_t reason) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        if (!is_retryable(reason)) {
            // `acked_price` is where the order was placed. `price` may already
            // carry a reprice deferred onto the acknowledgement that never came.
            slot_cref s = slot(f);
            latch_reject(s, s.acked_price);
        }
        retire(f);
        dirty_ = true;
    }

    /// A modify was rejected. The order is still working at whatever the venue
    /// last confirmed, so intent is rolled back onto that and the slot is
    /// re-homed to the level it actually rests on. Unless the reason is
    /// retryable the order is never modified again, and a price it was being
    /// moved to is latched -- see `reject_reason_t`.
    void on_modify_rejected(const order_id_t& id, reject_reason_t reason) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        slot_ref s = slot(f);
        if (s.inflight_modifies > 0) {
            --s.inflight_modifies;
        }
        if (s.inflight_modifies > 0) {
            // A later request in the chain is still outstanding and carries the
            // real intent. Rolling back now would clobber it; whichever
            // response lands last decides what the venue is actually holding.
            dirty_ = true;
            return;
        }

        // Where the refused request was taking the order. The rollback
        // overwrites it.
        const price_t asked = s.price;
        rollback_to_acked(f);
        if (!is_retryable(reason)) {
            refuse_modify(f, asked, reason);
        }
        if (is_done(s)) {
            // The reject was "too late to act" in disguise: the order had
            // already finished. Nothing to roll back to.
            retire(f);
        } else {
            drain_pending(f);
        }
        dirty_ = true;
    }

    /// A cancel was rejected: the order is still working.
    void on_cancel_rejected(const order_id_t& id, reject_reason_t reason) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        if (reason == reject_reason_t::too_late_to_act) {
            // The order is already finishing; its fill or cancel is on the way.
            // Leaving the slot in `pending_cancel` keeps reconcile from
            // chasing it in the meantime.
            return;
        }
        slot_ref s = slot(f);
        detach(s);
        s.state = order_state_t::live;
        s.pending = pending_action_t::none;
        attach(s);
        if (is_done(s)) {
            retire(f);
        } else if (s.has_flag(slot_type::flag_orphaned)) {
            // The reduce pass will re-cancel a level's order; an orphan's has
            // to come from the orphan pass.
            mark_blocked(f);
        }
        dirty_ = true;
    }

    // -----------------------------------------------------------------------
    // Runtime configuration
    // -----------------------------------------------------------------------

    /// The configuration the stacker is running on, which always passes
    /// `validate<Traits>()`.
    ///
    /// Its `qty_profile` is the profile in force, and points at the stacker's
    /// own copy: valid for the stacker's lifetime, and rewritten by the next
    /// `configure`, `set_qty_profile` or `set_levels`. Passing the config
    /// straight to `configure` -- of this stacker or another -- is safe.
    [[nodiscard]] const stacker_config& config() const noexcept { return cfg_; }

    /// Replace the whole configuration. `tick_size` changes force the price
    /// grid to be rebuilt, which cancels everything currently working, and
    /// `order_type` changes cancel and replace it.
    ///
    /// The stacker runs on `cfg.sanitized<Traits>()`, so an unvalidated config
    /// cannot corrupt it; `config()` returns what it is actually running on.
    void configure(const stacker_config& cfg) noexcept {
        const stacker_config next = cfg.template sanitized<Traits>();
        const bool grid_changed = anchored_ && next.tick_size != cfg_.tick_size;
        const bool type_changed = next.order_type != cfg_.order_type;
        cfg_ = next;
        update_quote_limit();
        // Copies the caller's span and repoints `cfg_.qty_profile` at the copy.
        set_qty_profile(next.qty_profile);
        if (grid_changed) {
            // With no quote in force the old anchor is as good as any, and
            // unlike the null price it is one the grid can be built around.
            rebase(quote_price_ != k_null_price ? quote_price_ : ring_.anchor());
        }
        if (type_changed) {
            arm_retype();
        }
        shape_dirty_ = true;
        dirty_ = true;
    }

    /// Change the kind of order the stacker sends.
    ///
    /// A modify carries price and quantity only, so orders already at the venue
    /// cannot be amended into the new kind. The next `reconcile()` cancels them
    /// and the add pass re-establishes each level with the new one -- the same
    /// cancel-and-replace the stacker uses anywhere else an order cannot be
    /// changed in place, and it costs two messages per working order.
    void set_order_type(order_type_t type) noexcept {
        if (type == cfg_.order_type) {
            return;
        }
        cfg_.order_type = type;
        arm_retype();
        dirty_ = true;
    }

    void set_levels(std::uint16_t levels) noexcept {
        cfg_.levels = cfg_.template clamp_levels<Traits>(levels);
        update_quote_limit();
        if (profile_len_ == levels) {
            // Sized for the ladder asked for: keep the rungs that still fit.
            profile_len_ = cfg_.levels;
        } else if (profile_len_ != cfg_.levels) {
            profile_len_ = 0;  // a stale profile no longer describes the ladder
        }
        publish_profile();
        shape_dirty_ = true;
        dirty_ = true;
    }

    void set_stack_qty(qty_t qty) noexcept {
        cfg_.stack_qty = clamp_qty(qty);
        shape_dirty_ = true;
        dirty_ = true;
    }

    /// Per-level target quantities, index 0 being the level nearest the quote.
    /// An empty span reverts to the uniform `stack_qty`. The span is copied,
    /// with each entry clamped to `[0, k_max_qty]`.
    ///
    /// A profile whose size does not match `levels` is kept but not used --
    /// nor reported by `config()` -- until `set_levels` asks for a ladder it
    /// describes.
    void set_qty_profile(std::span<const qty_t> profile) noexcept {
        profile_len_ =
            static_cast<std::uint16_t>(std::min<std::size_t>(profile.size(), Traits::max_levels));
        for (std::uint16_t i = 0; i < profile_len_; ++i) {
            profile_[i] = clamp_qty(profile[i]);
        }
        publish_profile();
        shape_dirty_ = true;
        dirty_ = true;
    }

    // -----------------------------------------------------------------------
    // Introspection
    // -----------------------------------------------------------------------

    [[nodiscard]] qty_t target_at(price_t price) const noexcept {
        const level_type* l = level_or_null(price);
        return l != nullptr ? l->target : 0;
    }

    /// Quantity that will be resting at `price` once every outstanding request
    /// has been confirmed.
    [[nodiscard]] qty_t working_at(price_t price) const noexcept {
        const level_type* l = level_or_null(price);
        return l != nullptr ? l->working() : 0;
    }

    /// Quantity the venue has confirmed at `price`.
    [[nodiscard]] qty_t acked_at(price_t price) const noexcept {
        const level_type* l = level_or_null(price);
        return l != nullptr ? l->acked : 0;
    }

    [[nodiscard]] std::uint16_t order_count_at(price_t price) const noexcept {
        const level_type* l = level_or_null(price);
        return l != nullptr ? l->order_count : 0;
    }

    /// True when the venue terminally refused quantity at `price` and the
    /// stacker is holding off adding more there. See `clear_rejects()`.
    [[nodiscard]] bool rejected_at(price_t price) const noexcept {
        const level_type* l = level_or_null(price);
        return l != nullptr && l->rejected;
    }

    [[nodiscard]] std::uint16_t live_order_count() const noexcept { return pool_.in_use(); }

    /// Number of orders the stacker wanted to shrink or cancel but could not,
    /// because the executor refused the message -- including orders a grid
    /// rebuild left behind that are still working. Adds are suppressed while
    /// this is non-zero, so the stack cannot grow while it is already
    /// over-exposed.
    [[nodiscard]] std::uint16_t blocked_count() const noexcept { return blocked_count_; }

    /// How many times the price grid has been rebuilt from scratch. Should stay
    /// at one in steady state; anything more means the live price range keeps
    /// outgrowing `Traits::level_capacity`, or the tick size is wrong.
    [[nodiscard]] std::uint32_t rebase_count() const noexcept { return rebase_count_; }

    [[nodiscard]] price_t quote_price() const noexcept { return quote_price_; }
    [[nodiscard]] qty_t quote_qty() const noexcept { return quote_qty_; }

    /// Price of the level closest to the market that the venue may still be
    /// holding an order at, or `k_null_price` if there is nothing out. Counts
    /// acknowledged quantity as well as intended, so a level with a cancel in
    /// flight still reports -- until that cancel is confirmed the order can
    /// still trade.
    [[nodiscard]] price_t nearest_live_price() const noexcept {
        if (!anchored_ || ring_.band_empty()) {
            return k_null_price;
        }
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            const level_type* l = ring_.peek(d);
            if (l != nullptr && (l->acked > 0 || l->working() > 0)) {
                return l->price;
            }
        }
        return k_null_price;
    }

    /// Recompute every level's counters from the orders that feed them and
    /// compare against the incrementally maintained values, then check the
    /// intrusive lists. Returns false on any disagreement.
    ///
    /// Not cheap and not needed in production -- it exists so tests can assert
    /// after every step that the fast path has stayed honest.
    [[nodiscard]] bool validate() const noexcept;

private:
    // -----------------------------------------------------------------------
    // Level accounting
    //
    // Every mutation of a slot is bracketed by detach()/attach(). Rather than
    // hand-deriving a delta at each of the two dozen call sites -- which is
    // exactly where this kind of code rots -- the slot's contribution is
    // recomputed from one definition and applied twice with opposite signs.
    // It costs a handful of adds and it is what makes validate() meaningful.
    // -----------------------------------------------------------------------

    SLICK_STACKER_ALWAYS_INLINE void detach(slot_cref s) noexcept { apply_contribution(s, -1); }
    SLICK_STACKER_ALWAYS_INLINE void attach(slot_cref s) noexcept { apply_contribution(s, +1); }

    /// A hosted slot is a bundle of references, and handing it to a function
    /// that is not inlined would mean building it in memory first, then
    /// reading every field through it. So with hosting the whole of this is
    /// inlined at the call site, where the references fold into plain loads.
    /// Without, it calls `apply_slot` exactly as before.
    SLICK_STACKER_ALWAYS_INLINE void apply_contribution(slot_cref s, qty_t sign) noexcept {
        if constexpr (k_hosted) {
            if (!s.has_flag(slot_type::flag_orphaned)) {
                apply_levels(detail::contribution_of(s), sign);
            }
        } else {
            apply_slot(s, sign);
        }
    }

    void apply_slot(const slot_type& s, qty_t sign) noexcept {
        if (s.has_flag(slot_type::flag_orphaned)) {
            return;
        }
        apply_levels(detail::contribution_of(s), sign);
    }

    SLICK_STACKER_ALWAYS_INLINE void apply_levels(const detail::slot_contribution& c,
                                                  qty_t sign) noexcept {
        // Resolve each distinct price once: every level_for() is a runtime idiv
        // plus a non-inlined try_at() the compiler cannot merge. contribution_of
        // always takes out_* from the acked side (out_delta == -acked_delta), and
        // a same-level resize puts in_price there too, so one lookup usually
        // serves all three. Adding a zero delta is cheaper than branching on it.
        SLICK_STACKER_ASSERT(c.out_delta == 0 ||
                             (c.out_price == c.acked_price && c.out_delta == -c.acked_delta));
        const bool in_at_acked = c.in_delta != 0 && c.in_price == c.acked_price;
        if (c.acked_delta != 0 || in_at_acked) {
            if (level_type* l = level_for(c.acked_price)) {
                l->acked += sign * c.acked_delta;
                l->inflight += sign * (c.out_delta + (in_at_acked ? c.in_delta : 0));
            }
        }
        if (c.in_delta != 0 && !in_at_acked) {
            if (level_type* l = level_for(c.in_price)) {
                l->inflight += sign * c.in_delta;
            }
        }
    }

    /// Level for one of a live order's own prices, binding it if need be.
    ///
    /// Those prices are always addressable on the current grid: `price` is a
    /// level's own, and `on_confirmed` orphans an order the venue books
    /// anywhere `depth_of` would refuse. A rebuild orphans every order, and an
    /// orphan's prices are never looked up. So the depth needs no checking,
    /// only the ring slot.
    [[nodiscard]] level_type* level_for(price_t price) noexcept {
        if (!anchored_) [[unlikely]] {
            return nullptr;
        }
        return ring_.try_at(ring_.depth_of_known(price));
    }

    [[nodiscard]] const level_type* level_or_null(price_t price) const noexcept {
        if (!anchored_) {
            return nullptr;
        }
        const std::int32_t d = ring_.depth_of(price);
        if (d == detail::k_invalid_depth) {
            return nullptr;
        }
        return ring_.peek(d);
    }
    [[nodiscard]] level_type* level_or_null(price_t price) noexcept {
        return const_cast<level_type*>(std::as_const(*this).level_or_null(price));
    }

    // A target can only be consumed where one was set, so this peeks rather
    // than binds: a fill reported at a price with no level (an orphan's old
    // grid, a venue price off our band) must not claim a ring slot. That would
    // widen the band that the next apply_shape() tests for overflow -- before
    // shrink_band() gets a chance to drop it -- and could force a rebase.
    void consume_target(price_t price, qty_t qty) noexcept {
        if (level_type* l = level_or_null(price)) {
            l->target = l->target > qty ? l->target - qty : 0;
            target_consumed_ = true;
        }
    }

    /// Set a level's target from the caller's shape. A target that changes is
    /// the caller asking for something new at that price, which is what lifts
    /// a reject latch; re-asserting the same one leaves it in place.
    static void set_target(level_type& l, qty_t q) noexcept {
        l.rejected = l.rejected && l.target == q;
        l.target = q;
    }

    /// The venue terminally refused quantity at `price` on behalf of `s`.
    /// Latch the level so reconcile stops sending it more. An orphan's price
    /// belongs to a grid that no longer exists, so it latches nothing.
    void latch_reject(slot_cref s, price_t price) noexcept {
        if (s.has_flag(slot_type::flag_orphaned)) {
            return;
        }
        if (level_type* l = level_or_null(price)) {
            l->rejected = true;
        }
    }

    // -----------------------------------------------------------------------
    // Slot access
    //
    // Every handler reaches an order's state through `slot()`. Without hosting
    // that is the pool slot itself and compiles to exactly the indexing it
    // replaces. With hosting it is a `hosted_slot` over the executor's order
    // object; a handler that has the event's identifier passes it, so finding
    // the order object never reads the stacker's own `link_entry`.
    // -----------------------------------------------------------------------

    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE slot_ref slot(slot_index_t si) noexcept {
        if constexpr (k_hosted) {
            return hosted_view(si, where(si));
        } else {
            return pool_[si];
        }
    }

    /// The event's order, from what `lookup` found.
    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE slot_ref slot(const found_order& f) noexcept {
        if constexpr (k_hosted) {
            return hosted_view(f.si, f.where);
        } else {
            return pool_[f.si];
        }
    }

    /// `si` as `lookup` would have found it, for a caller that has only the
    /// slot index.
    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE found_order found_at(slot_index_t si) noexcept {
        if constexpr (k_hosted) {
            return {si, where(si)};
        } else {
            return {si};
        }
    }

    /// `slot()` for read-only callers. A hosted view writes nothing it is not
    /// told to, so lending it the mutable path is safe.
    [[nodiscard]] decltype(auto) cslot(slot_index_t si) const noexcept {
        if constexpr (k_hosted) {
            return const_cast<stacker*>(this)->slot(si);
        } else {
            return static_cast<const slot_type&>(pool_[si]);
        }
    }

    /// The queue links of `si`, without the rest of its state.
    [[nodiscard]] auto& link(slot_index_t si) noexcept { return pool_[si]; }

    /// Where hosted order `si` lives, asked of the executor by the identifier
    /// in the order's `link_entry`.
    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE detail::hosted_where where(slot_index_t si) noexcept {
        return detail::hosted_where::of(exec_->hosted(pool_[si].id));
    }

    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE hosted_slot_type
    hosted_view(slot_index_t si, const detail::hosted_where& w) noexcept {
        if (extra_.ovl.si == si) {
            return hosted_slot_type{pool_[si], *w.state, extra_.ovl};
        }
        return hosted_slot_type{pool_[si], w};
    }

    /// For the length of one handler, points the event's order at copies of
    /// the executor fields the event changes. The executor writes its order
    /// object only after the handler returns, so until then the handler, and
    /// everything it calls, has to see the new values somewhere else. Does
    /// nothing unless the executor hosts.
    class overlay_scope {
    public:
        overlay_scope(stacker& st, const found_order& f) noexcept : st_(st) {
            if constexpr (k_hosted) {
                const detail::hosted_where& w = f.where;
                detail::venue_overlay& ov = st.extra_.ovl;
                ov.acked_price = *w.acked_price;
                ov.acked_qty = *w.acked_qty;
                ov.filled = *detail::filled_source(*w.filled_qty, *w.state);
                ov.si = f.si;
            } else {
                (void)f;
            }
        }
        ~overlay_scope() {
            if constexpr (k_hosted) {
                st_.extra_.ovl.si = k_null_slot;
            }
        }
        overlay_scope(const overlay_scope&) = delete;
        overlay_scope& operator=(const overlay_scope&) = delete;

    private:
        stacker& st_;
    };

    // -----------------------------------------------------------------------
    // Level order lists
    // -----------------------------------------------------------------------

    // A helper takes the order as `lookup` or `found_at` found it, by value,
    // and rebuilds its view from that, so an event or a pass resolves an
    // order once however many helpers it goes through. Without hosting the
    // found order is the slot index and nothing else.

    void link_back(level_type& l, found_order f) noexcept {
        slot_ref s = slot(f);
        const slot_index_t si = f.si;
        s.next = k_null_slot;
        s.prev = l.tail;
        if (l.tail != k_null_slot) {
            link(l.tail).next = si;
        } else {
            l.head = si;
        }
        l.tail = si;
        ++l.order_count;
        s.linked_depth = l.depth;
        s.set_flag(slot_type::flag_linked);
        ring_.extend_band(l.depth);
    }

    SLICK_STACKER_ALWAYS_INLINE void unlink_slot(slot_mref s) noexcept {
        if (!s.has_flag(slot_type::flag_linked)) {
            return;
        }
        level_type* l = ring_.peek(s.linked_depth);
        if (l != nullptr) {
            if (s.prev != k_null_slot) {
                link(s.prev).next = s.next;
            } else {
                l->head = s.next;
            }
            if (s.next != k_null_slot) {
                link(s.next).prev = s.prev;
            } else {
                l->tail = s.prev;
            }
            --l->order_count;
        }
        s.next = k_null_slot;
        s.prev = k_null_slot;
        s.clear_flag(slot_type::flag_linked);
    }

    void relink(level_type& to, found_order f) noexcept {
        slot_ref s = slot(f);
        if (s.has_flag(slot_type::flag_linked) && s.linked_depth == to.depth) {
            return;
        }
        unlink_slot(s);
        link_back(to, f);
    }

    // -----------------------------------------------------------------------
    // Identifier lookup
    // -----------------------------------------------------------------------

    [[nodiscard]] SLICK_STACKER_ALWAYS_INLINE found_order lookup(const order_id_t& id) noexcept {
        if constexpr (k_hosted) {
            // The owner tag alone says the order is this stacker's and live:
            // a zeroed order object carries none, another stacker's carries
            // its own, and `retire` clears it.
            const hosted_ref h = exec_->hosted(id);
            const slot_index_t si = h.state.handle;
            if (h.state.owner != extra_.owner || si >= Traits::max_orders) {
                return {};
            }
            SLICK_STACKER_ASSERT(pool_[si].active() && pool_[si].id == id);
            return {si, detail::hosted_where::of(h)};
        } else if constexpr (HasOrderUserData<Executor>) {
            const std::uint32_t ud = exec_->get_order_user_data(id);
            if (ud >= Traits::max_orders) {
                return {};
            }
            const auto si = static_cast<slot_index_t>(ud);
            return {(pool_[si].active() && pool_[si].id == id) ? si : k_null_slot};
        } else {
            return {index_.find(id)};
        }
    }

    /// Hosting needs neither: `init_slot` and `retire` keep the order state's
    /// owner tag and handle instead.
    void bind_index(const order_id_t& id, slot_index_t si) noexcept {
        if constexpr (k_hosted) {
            (void)id;
            (void)si;
        } else if constexpr (HasOrderUserData<Executor>) {
            exec_->set_order_user_data(id, static_cast<std::uint32_t>(si));
        } else {
            index_.insert(id, si);
        }
    }

    void unbind_index(const order_id_t& id) noexcept {
        if constexpr (!HasOrderUserData<Executor> && !k_hosted) {
            index_.erase(id);
        } else {
            (void)id;
        }
    }

    // -----------------------------------------------------------------------
    // Slot lifecycle
    // -----------------------------------------------------------------------

    /// A fill or a cancel can beat the acknowledgement out of the venue, and an
    /// acknowledgement can arrive for less than has already gone. Whatever has
    /// gone was by definition working, so `acked_qty` is pulled up after every
    /// change to any of the three rather than letting `resting()` go negative.
    /// A hosted slot applies the pull-up on every read instead, so it stores
    /// nothing, and the two agree on every input.
    SLICK_STACKER_ALWAYS_INLINE static void pull_up_acked(slot_mref s) noexcept {
        if constexpr (k_hosted) {
            (void)s;
        } else {
            s.acked_qty = std::max(s.acked_qty, s.filled + s.canceled);
        }
    }

    [[nodiscard]] static bool is_done(slot_cref s) noexcept {
        if (s.pending == pending_action_t::modify || s.inflight_modifies != 0) {
            return false;
        }
        // A new order or a modify may still be confirmed for quantity we do not
        // know about yet. An outstanding cancel cannot -- sent or deferred -- it
        // can only ever remove quantity, so an order the venue has already
        // finished is finished even if a cancel for it is still owed. The
        // cancel reject that follows will find no slot, which is exactly right.
        if (s.state == order_state_t::pending_new || s.state == order_state_t::pending_modify) {
            return false;
        }
        const qty_t gone = s.filled + s.canceled;
        return gone >= s.acked_qty && gone >= s.order_qty;
    }

    /// Note that a message the stacker wanted to send did not go out, so the
    /// next reconcile must run even if nothing else happens in between.
    void note_retry() noexcept { needs_retry_ = true; }

    void mark_blocked(found_order f) noexcept {
        note_retry();
        slot_ref s = slot(f);
        if (s.has_flag(slot_type::flag_orphaned)) {
            // No level owns it, so no reconcile pass would ever come back to
            // it. Hand it to the orphan pass instead.
            orphan_retry_ = true;
        }
        if (!s.has_flag(slot_type::flag_blocked_decrement)) {
            s.set_flag(slot_type::flag_blocked_decrement);
            ++blocked_count_;
        }
    }

    SLICK_STACKER_ALWAYS_INLINE void clear_blocked_slot(slot_mref s) noexcept {
        if (s.has_flag(slot_type::flag_blocked_decrement)) {
            s.clear_flag(slot_type::flag_blocked_decrement);
            --blocked_count_;
        }
    }

    /// Take a finished order out. A caller must not touch the slot after this:
    /// with hosting, the executor may reuse the order object as soon as
    /// `release_hosted` returns.
    void retire(const found_order& f) noexcept {
        slot_ref s = slot(f);
        clear_blocked_slot(s);
        detach(s);
        unlink_slot(s);
        if constexpr (k_hosted) {
            const order_id_t id = s.id;
            s.state = order_state_t::free;
            f.where.state->owner = 0;
            pool_.release(f.si);
            exec_->release_hosted(id);
        } else {
            unbind_index(s.id);
            pool_.release(f.si);
        }
    }

    /// Bind a slot just acquired to the order `place` returned for it, placed
    /// at `placed` with nothing acknowledged yet. With hosting the executor's
    /// fields already say so, and only the stacker's own state is set.
    [[nodiscard]] found_order init_slot(slot_index_t si, const order_id_t& id,
                                        price_t placed) noexcept {
        if constexpr (k_hosted) {
            detail::link_entry<order_id_t>& ln = pool_[si];
            ln.id = id;
            ln.placed_price = placed;
            const detail::hosted_where w = detail::hosted_where::of(exec_->hosted(id));
            *w.state = order_state{};
            w.state->owner = extra_.owner;
            w.state->handle = si;
            return {si, w};
        } else {
            slot_type& s = pool_[si];
            s.id = id;
            s.acked_price = placed;
            s.acked_qty = 0;
            return {si};
        }
    }

    // -----------------------------------------------------------------------
    // Sending
    // -----------------------------------------------------------------------

    /// True when the venue will accept a modify or cancel for this order right
    /// now. At most one request per order is ever outstanding: chained modifies
    /// would need a per-order history of in-flight states, and the whole point
    /// of this design is not to keep one.
    [[nodiscard]] bool can_send_now(slot_cref s) const noexcept {
        switch (s.state) {
            case order_state_t::live:
                break;
            case order_state_t::pending_new:
                if (cfg_.ack_required) {
                    return false;
                }
                break;
            case order_state_t::pending_modify:
                // Venues that chain replaces on the client order id accept a
                // further modify while the previous one is unanswered. Waiting
                // for the acknowledgement instead would put a round trip
                // between the strategy deciding and the venue hearing it.
                if (s.inflight_modifies >= cfg_.max_inflight_modifies) {
                    return false;
                }
                break;
            default:
                return false;
        }
        if constexpr (HasCanAct<Executor>) {
            return exec_->can_act(s.id);
        } else {
            return true;
        }
    }

    /// True when we can express an intent against this order at all, whether by
    /// sending now or by deferring onto its acknowledgement.
    [[nodiscard]] static bool can_act(slot_cref s) noexcept {
        return s.state != order_state_t::pending_cancel;
    }

    /// As `can_act`, for a modify: the venue may have refused to amend this
    /// order at all, and then only a cancel will reach it.
    [[nodiscard]] static bool can_modify(slot_cref s) noexcept {
        return can_act(s) && !s.has_flag(slot_type::flag_no_modify);
    }

    [[nodiscard]] bool crossing_ok(price_t price) const noexcept {
        if (opposite_top_ == k_null_price) {
            return true;
        }
        if constexpr (Side == side_t::buy) {
            return price < opposite_top_;
        } else {
            return price > opposite_top_;
        }
    }

    bool issue_cancel(found_order f) noexcept {
        slot_ref s = slot(f);
        const auto prev_state = s.state;
        const auto prev_pending = s.pending;

        detach(s);
        s.pending = pending_action_t::none;
        s.state = order_state_t::pending_cancel;
        attach(s);

        if (!exec_->cancel(s.id)) [[unlikely]] {
            detach(s);
            s.state = prev_state;
            s.pending = prev_pending;
            attach(s);
            note_retry();
            return false;
        }
        clear_blocked_slot(s);
        return true;
    }

    bool issue_modify(found_order f, level_type& to, qty_t new_leaves) noexcept {
        slot_ref s = slot(f);
        const price_t prev_price = s.price;
        const qty_t prev_qty = s.order_qty;
        const auto prev_state = s.state;
        const auto prev_pending = s.pending;
        const qty_t new_order_qty = new_leaves + s.filled + s.canceled;

        detach(s);
        s.price = to.price;
        s.order_qty = new_order_qty;
        s.pending = pending_action_t::none;
        s.state = order_state_t::pending_modify;
        attach(s);

        if (!exec_->modify(s.id, to.price, new_order_qty)) [[unlikely]] {
            detach(s);
            s.price = prev_price;
            s.order_qty = prev_qty;
            s.state = prev_state;
            s.pending = prev_pending;
            attach(s);
            note_retry();
            return false;
        }

        ++s.inflight_modifies;
        relink(to, f);
        if (prev_price != to.price || new_order_qty > prev_qty) {
            // Moving price or increasing size loses queue position, so the
            // stale estimate must not gate the next add at this level.
            s.clear_flag(slot_type::flag_qp_valid);
            s.qty_in_front = 0;
        }
        clear_blocked_slot(s);
        return true;
    }

    /// Cancel now if the venue allows it, otherwise record the intent and send
    /// it from the acknowledgement. Either way the level's accounting drops the
    /// quantity immediately, so reconcile does not keep re-deciding.
    bool request_cancel(found_order f) noexcept {
        slot_ref s = slot(f);
        if (can_send_now(s)) {
            if (issue_cancel(f)) {
                return true;
            }
            mark_blocked(f);
            return false;
        }
        if (s.pending != pending_action_t::cancel) {
            detach(s);
            s.pending = pending_action_t::cancel;
            attach(s);
        }
        return true;
    }

    bool request_modify(found_order f, level_type& to, qty_t new_leaves) noexcept {
        slot_ref s = slot(f);
        if (can_send_now(s)) {
            if (issue_modify(f, to, new_leaves)) {
                return true;
            }
            if (new_leaves < s.desired()) {
                mark_blocked(f);
            }
            return false;
        }
        const qty_t new_order_qty = new_leaves + s.filled + s.canceled;
        detach(s);
        s.price = to.price;
        s.order_qty = new_order_qty;
        s.pending = pending_action_t::modify;
        attach(s);
        relink(to, f);
        return true;
    }

    /// Send whatever was deferred onto this order's acknowledgement.
    void drain_pending(found_order f) noexcept {
        slot_ref s = slot(f);
        switch (s.pending) {
            case pending_action_t::none:
                return;
            case pending_action_t::cancel:
                if (!issue_cancel(f)) {
                    mark_blocked(f);
                }
                return;
            case pending_action_t::modify: {
                level_type* to = level_for(s.price);
                if (to == nullptr) {
                    s.pending = pending_action_t::none;
                    return;
                }
                if (!can_send_now(s)) {
                    // Still no room in the chain. Leave the marker in place;
                    // the outstanding requests will bring us back here.
                    return;
                }
                if (!issue_modify(f, *to, s.order_qty - s.filled - s.canceled)) {
                    mark_blocked(f);
                }
                return;
            }
        }
    }

    bool send_new(level_type& l, qty_t leaves) noexcept {
        const slot_index_t si = pool_.acquire();
        if (si == k_null_slot) [[unlikely]] {
            note_retry();
            return false;
        }
        const order_id_t id = exec_->place(Side, l.price, leaves, cfg_.order_type);
        if (id == Executor::invalid_order_id) [[unlikely]] {
            pool_.release(si);
            note_retry();
            return false;
        }

        const found_order f = init_slot(si, id, l.price);
        slot_ref s = slot(f);
        s.price = l.price;
        s.order_qty = leaves;
        s.state = order_state_t::pending_new;
        s.order_type = cfg_.order_type;

        link_back(l, f);
        attach(s);
        bind_index(id, si);
        return true;
    }

    // -----------------------------------------------------------------------
    // Shape
    // -----------------------------------------------------------------------

    /// True when the stored profile describes the ladder and so overrides
    /// `stack_qty`.
    [[nodiscard]] bool profile_in_force() const noexcept {
        return profile_len_ != 0 && profile_len_ == cfg_.levels;
    }

    /// Point `cfg_.qty_profile` at the stored profile while it is in force,
    /// so `config()` reports what the shape is built from.
    void publish_profile() noexcept {
        cfg_.qty_profile = profile_in_force() ? std::span<const qty_t>{profile_, profile_len_}
                                              : std::span<const qty_t>{};
    }

    [[nodiscard]] qty_t shape_qty(std::uint16_t index) const noexcept {
        const qty_t q = profile_in_force() ? profile_[index] : cfg_.stack_qty;
        return cfg_.max_level_qty == k_no_qty_limit ? q : std::min(q, cfg_.max_level_qty);
    }

    /// Most a retained slack level may carry: the size of the ladder's own
    /// deepest rung.
    ///
    /// Without the cap, a level that used to be the quote would sit in slack
    /// still carrying quote size, several ticks behind the market and larger
    /// than any rung the configuration ever asks for. Trimming it costs the
    /// same one message that cancelling would have, and keeps the order and
    /// its place in the queue. A genuine tail level is already at this size,
    /// so for the case slack exists to serve the cap costs nothing.
    [[nodiscard]] qty_t slack_retain_qty() const noexcept {
        return cfg_.levels > 0 ? shape_qty(static_cast<std::uint16_t>(cfg_.levels - 1))
                               : cfg_.stack_qty;
    }

    /// The furthest toward the edge of `price_in_range` a quote may sit with
    /// its whole ladder still inside: the lowest bid, or the highest offer.
    /// Recomputed whenever the shape of the grid changes, so the check on
    /// every reshape is a single compare. Divides rather than multiplies, so a
    /// large tick cannot overflow it; a ladder too long to fit anywhere puts
    /// the limit beyond the far edge of the range, past every quote.
    void update_quote_limit() noexcept {
        const price_t span_ticks = static_cast<price_t>(cfg_.levels) * cfg_.level_gap_ticks;
        const price_t reach = span_ticks <= k_null_price / cfg_.tick_size
                                  ? span_ticks * cfg_.tick_size
                                  : k_null_price;
        quote_limit_ = (Side == side_t::buy) ? k_min_price + reach : k_max_price - reach;
    }

    /// True when every rung of the ladder behind the quote is still in
    /// `price_in_range`. Slack rungs need no check: they only keep levels that
    /// already exist.
    [[nodiscard]] bool ladder_in_range() const noexcept {
        return (Side == side_t::buy) ? quote_price_ >= quote_limit_ : quote_price_ <= quote_limit_;
    }

    void apply_shape() noexcept {
        target_consumed_ = false;
        if (pulled_ || quote_price_ == k_null_price || !ladder_in_range()) {
            zero_all_targets();
            return;
        }
        if (!prepare_window()) {
            return;
        }

        const auto gap = static_cast<std::int32_t>(cfg_.level_gap_ticks);
        const auto levels = static_cast<std::int32_t>(cfg_.levels);
        const std::int32_t last_slack = levels + static_cast<std::int32_t>(cfg_.slack_levels);
        std::int32_t lo = top_depth_;
        std::int32_t hi = top_depth_ + levels * gap;
        if (!ring_.band_empty()) {
            lo = std::min(lo, ring_.min_depth());
            hi = std::max(hi, ring_.max_depth());
        }

        // Only rungs -- `top_depth_ + index * gap` -- can carry a target, so the
        // walk steps a rung cursor alongside the depth rather than dividing at
        // every depth: `level_gap_ticks` is a runtime value, and the division
        // would cost more than the rest of the loop body. Everything in front
        // of the quote, between rungs and past the ladder is zeroed.
        //
        // Rungs just past the bottom of the ladder are slack: a level already
        // working there is kept rather than cancelled, so a one-tick flicker
        // does not churn the tail.
        std::int32_t rung = top_depth_;
        std::int32_t index = 0;
        for (std::int32_t d = lo; d <= hi; ++d) {
            qty_t want = 0;
            bool slack = false;
            if (d == rung) {
                if (index == 0) {
                    want = std::min(quote_qty_, cfg_.max_level_qty);
                } else if (index <= levels) {
                    want = shape_qty(static_cast<std::uint16_t>(index - 1));
                } else {
                    slack = index <= last_slack;
                }
                rung += gap;
                ++index;
            }
            level_type* l = (want != 0) ? ring_.try_at(d) : ring_.peek(d);
            if (l == nullptr) {
                continue;
            }
            if (slack && l->working() > 0) {
                set_target(*l, std::min(l->target, slack_retain_qty()));
                continue;
            }
            set_target(*l, want);
        }
    }

    void zero_all_targets() noexcept {
        if (!anchored_ || ring_.band_empty()) {
            return;
        }
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            if (level_type* l = ring_.peek(d)) {
                set_target(*l, 0);
            }
        }
    }

    /// Make sure the ring can address the quote and the whole ladder behind it,
    /// rebuilding the price grid if it cannot.
    bool prepare_window() noexcept {
        if (!anchored_) [[unlikely]] {
            ring_.reset(quote_price_, cfg_.tick_size);
            anchored_ = true;
            ++rebase_count_;
        }

        std::int32_t d = ring_.depth_of(quote_price_);
        const auto span = static_cast<std::int32_t>(cfg_.levels) *
                          static_cast<std::int32_t>(cfg_.level_gap_ticks);

        if (d == detail::k_invalid_depth || ring_.would_overflow(d) ||
            ring_.would_overflow(d + span)) [[unlikely]] {
            rebase(quote_price_);
            d = 0;
        }
        top_depth_ = d;
        return true;
    }

    /// Rebuild the price grid around `anchor_price`.
    ///
    /// Reached when the live price range outgrows the ring or the tick grid
    /// shifts underneath us. Everything working is orphaned: cancelled and
    /// detached from level accounting, tracked only so its terminal events can
    /// be matched and its slot reclaimed.
    SLICK_STACKER_COLD SLICK_STACKER_NEVER_INLINE void rebase(price_t anchor_price) noexcept {
        for (slot_index_t si = 0; si < Traits::max_orders; ++si) {
            if (!pool_[si].active()) {
                continue;
            }
            const found_order f = found_at(si);
            if (!slot(f).has_flag(slot_type::flag_orphaned)) {
                orphan(f);
            }
        }
        ring_.reset(anchor_price, cfg_.tick_size);
        anchored_ = true;
        top_depth_ = 0;
        ++rebase_count_;
    }

    /// Take an order out of the book for good: out of level accounting and its
    /// level's list, and cancelled. The cancel goes through `request_cancel`
    /// like any other, so an unacknowledged order under `ack_required` has it
    /// deferred onto the acknowledgement, and a refused one blocks adds and
    /// arms the orphan pass until it goes out.
    SLICK_STACKER_COLD SLICK_STACKER_NEVER_INLINE void orphan(found_order f) noexcept {
        slot_ref s = slot(f);
        detach(s);
        unlink_slot(s);
        clear_blocked_slot(s);
        s.pending = pending_action_t::none;
        s.set_flag(slot_type::flag_orphaned);
        if (s.state != order_state_t::pending_cancel) {
            request_cancel(f);
        }
    }

    /// Retry the cancel of every orphan whose cancel the executor refused or
    /// the venue rejected. Driven off the slots, like `retype_pass`, so it
    /// stays armed only while one of them is still refused.
    SLICK_STACKER_COLD SLICK_STACKER_NEVER_INLINE void orphan_pass() noexcept {
        bool remaining = false;
        for (slot_index_t si = 0; si < Traits::max_orders; ++si) {
            if (!pool_[si].active()) {
                continue;
            }
            const found_order f = found_at(si);
            slot_cref s = slot(f);
            if (!s.has_flag(slot_type::flag_orphaned) ||
                !s.has_flag(slot_type::flag_blocked_decrement)) {
                continue;
            }
            if (!request_cancel(f)) {
                remaining = true;
            }
        }
        orphan_retry_ = remaining;
    }

    // -----------------------------------------------------------------------
    // Reconcile passes
    // -----------------------------------------------------------------------

    /// Note that the configured order type no longer matches what the working
    /// orders were sent as, so the next reconcile has to take them out.
    void arm_retype() noexcept { retype_pending_ = pool_.in_use() != 0; }

    /// Cancel every working order the venue is holding as the wrong kind.
    ///
    /// The level's accounting drops each one the moment the cancel is formed,
    /// exactly as it does for a cancel-and-replace anywhere else, so the add
    /// pass later in the same reconcile puts the quantity back as the new kind.
    /// Until those cancels are confirmed the venue is briefly holding both --
    /// the price of a kind that cannot be modified in place.
    ///
    /// The pass is driven off the slots rather than a list of what to do, so it
    /// is idempotent: it stays armed while any stale order is still standing,
    /// and a refused cancel is simply retried on the next pass.
    SLICK_STACKER_COLD SLICK_STACKER_NEVER_INLINE void retype_pass() noexcept {
        bool remaining = false;
        for (slot_index_t si = 0; si < Traits::max_orders; ++si) {
            if (!pool_[si].active()) {
                continue;
            }
            const found_order f = found_at(si);
            slot_cref s = slot(f);
            if (s.has_flag(slot_type::flag_orphaned) || s.order_type == cfg_.order_type) {
                continue;
            }
            // Nothing of it is still wanted -- the cancel has gone out, or is
            // booked against the acknowledgement. Either way it is on its way
            // off the level and needs no second request.
            if (s.desired() <= 0) {
                continue;
            }
            if (!request_cancel(f)) {
                remaining = true;
            }
        }
        retype_pending_ = remaining;
    }

    [[nodiscard]] bool wants_more(const level_type& l) const noexcept {
        const qty_t d = l.delta();
        if (d <= 0 || l.rejected) {
            return false;
        }
        // Hysteresis only suppresses topping up a level that is already
        // working; a level with nothing on it is always established.
        return l.working() <= 0 || d > cfg_.qty_hysteresis;
    }

    /// Move whole orders out of levels that are over target and into levels
    /// that are under it, rather than cancelling and re-sending. One message
    /// instead of two, and one order slot instead of two.
    ///
    /// The two cursors walk inward from opposite edges of the band and are
    /// allowed to cross: a quote that improved leaves the surplus deep and the
    /// deficit shallow, and a quote that backed away leaves it the other way
    /// round. Whichever cursor cannot make progress advances, so the pass is
    /// linear in the width of the band no matter which case it is in.
    ///
    /// The same holds within a source level: `cursor` walks its queue back to
    /// front once per pass rather than restarting at the tail after every move.
    void reprice_pass() noexcept {
        if (ring_.band_empty()) {
            return;
        }
        const std::int32_t lo = ring_.min_depth();
        const std::int32_t hi = ring_.max_depth();
        std::int32_t to_d = lo;
        std::int32_t from_d = hi;
        std::int32_t cursor_d = hi + 1;  // the level `cursor` walks; none yet
        slot_index_t cursor = k_null_slot;
        // What `to_d` can take, worked out once per destination and again only
        // after a move changes it -- not on every step of the source cursor.
        std::int32_t take_d = lo - 1;
        level_type* to = nullptr;
        qty_t take = 0;

        while (to_d <= hi && from_d >= lo) {
            if (take_d != to_d) {
                take_d = to_d;
                to = ring_.peek(to_d);
                take = (to != nullptr && wants_more(*to)) ? reprice_take(*to) : 0;
            }
            if (take == 0) {
                ++to_d;
                continue;
            }
            level_type* from = ring_.peek(from_d);
            if (from == nullptr || from == to || from->delta() >= 0 || from->order_count == 0) {
                --from_d;
                continue;
            }
            if (cursor_d != from_d) {
                cursor_d = from_d;
                cursor = from->tail;
            }
            if (move_one(*from, *to, take, cursor)) {
                take = wants_more(*to) ? reprice_take(*to) : 0;
            } else {
                --from_d;
            }
        }
    }

    /// Size of the order a reprice into `to` would carry, or zero when `to`
    /// cannot take one at all -- which is the destination cursor's problem, so
    /// the sources are not given up on because of it.
    ///
    /// The order is resized to what the destination wants, growing as readily
    /// as shrinking. A reprice sends the order to the back of the destination's
    /// queue whatever its size, so carrying extra quantity across in the same
    /// message is free -- and it saves the separate new order that topping the
    /// level up afterwards would need.
    [[nodiscard]] qty_t reprice_take(const level_type& to) const noexcept {
        if (!crossing_ok(to.price) || to.order_count >= cfg_.max_orders_per_level) {
            return 0;
        }
        const qty_t need = to.delta();
        const qty_t room = level_room(to);
        if (need <= 0 || room <= 0) {
            return 0;
        }
        const qty_t take = std::min({need, room, cfg_.max_order_qty});
        return take < cfg_.min_order_qty ? 0 : take;
    }

    /// Reprice one order of `from` into `to`, resized to `take`, resuming the
    /// walk of `from`'s queue at `cursor`. Returns false once nothing left in
    /// `from` can move.
    ///
    /// Take from the back of the queue: those are the orders we would give up
    /// first anyway, so repricing them costs the least queue position. An order
    /// carrying more than `from` can spare is left alone -- moving it would take
    /// the source level below its own target.
    ///
    /// Whatever the cursor steps past stays unmovable for the rest of the pass:
    /// the surplus only shrinks as orders leave, an order being cancelled stays
    /// so, and one the executor just refused would only be refused again.
    ///
    /// `request_modify` rather than `issue_modify`, so an order the venue has
    /// not acknowledged yet is still worth moving: booking the reprice now and
    /// sending it from the acknowledgement costs one message, where giving up
    /// and starting again costs a cancel and a new order.
    bool move_one(level_type& from, level_type& to, qty_t take, slot_index_t& cursor) noexcept {
        const qty_t surplus = -from.delta();
        while (cursor != k_null_slot) {
            const found_order f = found_at(cursor);
            slot_ref s = slot(f);
            cursor = s.prev;  // read before a move relinks the order
            const qty_t have = s.desired();
            if (have > 0 && have <= surplus && can_modify(s) && request_modify(f, to, take)) {
                return true;
            }
        }
        return false;
    }

    void reduce_pass() noexcept {
        if (ring_.band_empty()) {
            return;
        }
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            level_type* l = ring_.peek(d);
            if (l == nullptr) {
                continue;
            }
            const qty_t excess = -l->delta();
            if (excess > 0 && l->order_count != 0) {
                reduce_level(*l, excess);
            }
        }
    }

    /// Shed `excess` from `l`, back of the queue first. An order that straddles
    /// the boundary is shrunk with a modify rather than cancelled, which keeps
    /// its place in the queue.
    void reduce_level(level_type& l, qty_t excess) noexcept {
        for (slot_index_t si = l.tail; si != k_null_slot && excess > 0;) {
            const found_order f = found_at(si);
            slot_ref s = slot(f);
            const slot_index_t prev = s.prev;
            const qty_t have = s.desired();
            if (have <= 0 || !can_act(s)) {
                si = prev;
                continue;
            }
            if (have <= excess) {
                if (request_cancel(f)) {
                    excess -= have;
                }
            } else {
                const qty_t keep = have - excess;
                if (keep >= cfg_.min_order_qty && !s.has_flag(slot_type::flag_no_modify)) {
                    if (request_modify(f, l, keep)) {
                        excess = 0;
                    }
                } else if (request_cancel(f)) {
                    // The remainder would be below the minimum order size, or
                    // the venue will not amend this order, so nothing can hold
                    // it: take the whole thing out and let the add pass
                    // re-establish the level if the target still justifies one.
                    excess -= have;
                }
            }
            si = prev;
        }
    }

    void add_pass() noexcept {
        if (ring_.band_empty()) {
            return;
        }
        if (blocked_count_ != 0) [[unlikely]] {
            // We are already carrying more than we want somewhere and could not
            // shed it. Growing anywhere else would compound the exposure.
            return;
        }
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            level_type* l = ring_.peek(d);
            if (l == nullptr || !wants_more(*l)) {
                continue;
            }
            add_to_level(*l);
        }
    }

    /// Headroom left at a level before `max_level_qty` bites, and never more
    /// than `k_max_qty`. Every new order and every reprice is sized within
    /// this, so no order ever carries more than `k_max_qty` new quantity --
    /// which is what bounds every order's counters, and so every level's
    /// totals.
    [[nodiscard]] qty_t level_room(const level_type& l) const noexcept {
        if (cfg_.max_level_qty == k_no_qty_limit) {
            return k_max_qty;
        }
        return std::min(cfg_.max_level_qty - l.working(), k_max_qty);
    }

    void add_to_level(level_type& l) noexcept {
        // Cheapest quantity available is quantity we already have here but had
        // decided to cancel. Reinstating a deferred cancel costs no message at
        // all, so it is always tried before sending anything.
        reclaim_deferred_cancels(l);

        qty_t need = std::min(l.delta(), level_room(l));
        if (need <= 0 || !crossing_ok(l.price)) {
            return;
        }

        while (need > 0 && l.order_count < cfg_.max_orders_per_level) {
            if (!queue_gap_ok(l)) {
                return;
            }
            qty_t slice = std::min(need, cfg_.max_order_qty);
            slice = round_down(slice, cfg_.qty_increment);
            if (slice <= 0 || slice < cfg_.min_order_qty) {
                return;
            }
            if (!send_new(l, slice)) {
                return;
            }
            need -= slice;
        }
    }

    /// Un-cancel orders at `l` whose removal has not gone out yet, up to what
    /// the level now wants back.
    void reclaim_deferred_cancels(level_type& l) noexcept {
        qty_t need = l.delta();
        if (need <= 0) {
            return;
        }
        for (slot_index_t si = l.head; si != k_null_slot && need > 0;) {
            slot_ref s = slot(si);
            const slot_index_t next = s.next;
            // An order held back for a retype is not free quantity: it is the
            // wrong kind, and reinstating it would undo the very cancel the
            // retype pass just formed.
            if (s.pending == pending_action_t::cancel && s.order_type == cfg_.order_type) {
                const qty_t back = s.order_qty - s.filled - s.canceled;
                if (back > 0 && back <= need) {
                    detach(s);
                    s.pending = pending_action_t::none;
                    attach(s);
                    need -= back;
                }
            }
            si = next;
        }
    }

    /// Do not stack another order behind our own unless enough market quantity
    /// has queued up behind the last one. Without this a level fills with our
    /// own orders sitting back to back, all of them behind the same queue.
    [[nodiscard]] bool queue_gap_ok(const level_type& l) const noexcept {
        if (cfg_.queue_gap <= 0 || l.order_count == 0 || l.depth == top_depth_) {
            return true;
        }
        return gap_met(cslot(l.tail), l.market_qty);
    }

    /// True when `market_qty` in the book leaves at least `queue_gap` behind
    /// an order with `in_front` ahead of it. `market_qty` is never negative --
    /// `on_book_level` floors it -- so taking a non-negative position off it
    /// cannot overflow, however large either is.
    [[nodiscard]] bool gap_behind(qty_t market_qty, qty_t in_front) const noexcept {
        return market_qty - std::max<qty_t>(in_front, 0) >= cfg_.queue_gap;
    }

    /// True when the gate lets another order in behind `last`, a level's last
    /// order, with `market_qty` in the book at that price.
    [[nodiscard]] bool gap_met(slot_cref last, qty_t market_qty) const noexcept {
        return last.state == order_state_t::live && last.has_flag(slot_type::flag_qp_valid) &&
               gap_behind(market_qty, last.qty_in_front);
    }

    /// True when `l` wants to grow and the queue-gap gate decides whether it
    /// may, whatever state the gate is in.
    ///
    /// The feeds mark the stacker dirty only when an update takes the gate
    /// from shut to open at such a level. One that leaves it shut -- the
    /// common case at a busy level -- changes nothing the next reconcile
    /// would do, and nor does one at a level whose gate was already open,
    /// since whatever is holding that level back is not the queue.
    [[nodiscard]] bool subject_to_queue_gap(const level_type& l) const noexcept {
        return cfg_.queue_gap > 0 && l.order_count != 0 &&
               l.order_count < cfg_.max_orders_per_level && l.depth != top_depth_ && wants_more(l);
    }

    [[nodiscard]] static constexpr qty_t round_down(qty_t v, qty_t increment) noexcept {
        return increment <= 1 ? v : (v / increment) * increment;
    }

    // -----------------------------------------------------------------------
    // Event helpers
    // -----------------------------------------------------------------------

    void on_confirmed(const order_id_t& id, price_t price, qty_t qty, bool is_replace) noexcept {
        const found_order f = lookup(id);
        const slot_index_t si = f.si;
        if (si == k_null_slot) {
            return;
        }
        const overlay_scope overlay{*this, f};
        slot_ref s = slot(f);

        // A booking the grid cannot address -- off the tick grid, out of
        // range, or absurdly far from the anchor -- belongs to no level, so
        // the order is taken out like one a grid rebuild left behind. This is
        // the one way a price we did not choose reaches an order, which is
        // what lets `level_for` trust every price it is given. The prices the
        // order already has are addressable, so they need no check.
        if (price != s.acked_price && price != s.price && !s.has_flag(slot_type::flag_orphaned) &&
            ring_.depth_of(price) == detail::k_invalid_depth) [[unlikely]] {
            orphan(f);
        }

        detach(s);
        s.acked_price = price;
        s.acked_qty = clamp_qty(qty);
        pull_up_acked(s);
        if (is_replace && s.inflight_modifies > 0) {
            --s.inflight_modifies;
        }
        // With a chain outstanding this is only an intermediate confirmation --
        // the venue still owes us answers, so the order is not settled yet.
        if (s.inflight_modifies == 0 &&
            (s.state == order_state_t::pending_new || s.state == order_state_t::pending_modify)) {
            s.state = order_state_t::live;
        }
        attach(s);

        if (s.has_flag(slot_type::flag_orphaned)) {
            // Confirmation for an order the grid rebuild left behind. It
            // belongs to no level; all that is left is the cancel it may still
            // be owed, deferred until the venue would take it.
            if (is_done(s)) {
                retire(f);
            } else {
                drain_pending(f);
            }
            dirty_ = true;
            return;
        }

        if (is_done(s)) {
            retire(f);
            dirty_ = true;
            return;
        }

        if (s.state == order_state_t::live && s.pending == pending_action_t::none && !s.settled()) {
            // The last answer the venue owed us, and it booked something other
            // than what we asked for. Its word is final: adopt it as our intent
            // so the level is credited with what is really working there, and
            // let the next reconcile reprice or top up toward the target. Left
            // alone, the slot would report the requested quantity as working
            // forever and nothing would ever correct it.
            rollback_to_acked(f);
            if (is_done(s)) {
                // It booked no more than has already gone, so with intent
                // adopted nothing of it is left working.
                retire(f);
                dirty_ = true;
                return;
            }
        }

        if (s.pending != pending_action_t::none) {
            drain_pending(f);
        }
        dirty_ = true;
    }

    /// Make the venue's last confirmed price and quantity our intent, and file
    /// the order under the level it actually rests at. Used when a modify is
    /// rejected and when an acknowledgement books something we did not ask for.
    void rollback_to_acked(found_order f) noexcept {
        slot_ref s = slot(f);

        if (s.has_flag(slot_type::flag_orphaned)) {
            // The grid was rebuilt underneath this order. It belongs to no
            // level and must not be booked into one -- even when its old price
            // happens to still exist on the new grid. Roll its intent back all
            // the same, so it can be retired once the venue is done with it,
            // and leave a cancel already sent in flight; one still owed is
            // drained or retried by the caller and the orphan pass.
            s.price = s.acked_price;
            s.order_qty = s.acked_qty;
            if (s.state != order_state_t::pending_cancel) {
                s.state = order_state_t::live;
            }
            return;
        }

        level_type* home = level_for(s.acked_price);

        detach(s);
        s.state = order_state_t::live;
        s.price = s.acked_price;
        s.order_qty = s.acked_qty;
        attach(s);

        if (home != nullptr) {
            relink(*home, f);
        } else {
            // The level it rests on is no longer addressable. Nothing sensible
            // is left to do with the order except take it out.
            orphan(f);
        }
    }

    /// The venue terminally refused a modify that was taking `si` to `asked`,
    /// and intent has already been rolled back. Sending the same request again
    /// would only be refused again, so the order is not modified from here on.
    /// Unless the venue only said the order is already finishing, the price it
    /// refused gets no more quantity either -- otherwise the add pass would
    /// carry the same move straight back there as a new order.
    void refuse_modify(found_order f, price_t asked, reject_reason_t reason) noexcept {
        slot_ref s = slot(f);
        s.set_flag(slot_type::flag_no_modify);
        if (s.pending == pending_action_t::modify) {
            // Queued behind the refused request, and now aimed at an order the
            // venue will not amend.
            detach(s);
            s.pending = pending_action_t::none;
            attach(s);
        }
        // An order that has finished was too late to act on, whatever reason
        // the venue gave.
        if (reason != reject_reason_t::too_late_to_act && asked != s.acked_price && !is_done(s)) {
            latch_reject(s, asked);
        }
    }

    // -----------------------------------------------------------------------
    // Members
    // -----------------------------------------------------------------------

    Executor* exec_;
    stacker_config cfg_{};
    qty_t profile_[Traits::max_levels]{};
    std::uint16_t profile_len_ = 0;

    ring_type ring_{};
    pool_type pool_{};
    SLICK_STACKER_NO_UNIQUE_ADDRESS index_type index_{};

    price_t quote_price_ = k_null_price;
    qty_t quote_qty_ = 0;
    price_t opposite_top_ = k_null_price;
    std::int32_t top_depth_ = 0;

    std::uint16_t blocked_count_ = 0;
    std::uint32_t rebase_count_ = 0;

    bool anchored_ = false;
    bool dirty_ = false;
    bool shape_dirty_ = false;
    bool pulled_ = false;
    bool needs_retry_ = false;
    bool target_consumed_ = false;
    bool retype_pending_ = false;
    bool orphan_retry_ = false;

    // Last, so it moves none of the fields above. See `update_quote_limit`.
    price_t quote_limit_ = 0;

    // After it, for the same reason. Takes no space unless the executor hosts.
    SLICK_STACKER_NO_UNIQUE_ADDRESS extra_type extra_{};
};

// ---------------------------------------------------------------------------

template <OrderExecutor Executor, side_t Side, class Traits>
bool stacker<Executor, Side, Traits>::validate() const noexcept {
    if (!anchored_) {
        return pool_.in_use() == 0;
    }

    struct accumulator {
        std::int32_t depth = 0;
        qty_t acked = 0;
        qty_t inflight = 0;
        bool used = false;
    };
    accumulator acc[Traits::level_capacity]{};
    constexpr std::uint32_t mask = Traits::level_capacity - 1;

    auto bucket = [&](price_t price, std::int32_t& out_depth) -> accumulator* {
        const std::int32_t d = ring_.depth_of(price);
        if (d == detail::k_invalid_depth) {
            return nullptr;
        }
        out_depth = d;
        accumulator& a = acc[static_cast<std::uint32_t>(d) & mask];
        if (a.used && a.depth != d) {
            return nullptr;  // two live depths aliased onto one ring slot
        }
        a.used = true;
        a.depth = d;
        return &a;
    };

    // Rebuild every level's counters from the orders that feed them.
    for (slot_index_t si = 0; si < Traits::max_orders; ++si) {
        if (!pool_[si].active()) {
            continue;
        }
        const auto& s = cslot(si);
        if (s.has_flag(slot_type::flag_orphaned)) {
            continue;
        }
        const auto c = detail::contribution_of(s);
        std::int32_t d = 0;
        if (c.acked_delta != 0) {
            accumulator* a = bucket(c.acked_price, d);
            if (a == nullptr) {
                return false;
            }
            a->acked += c.acked_delta;
        }
        if (c.out_delta != 0) {
            accumulator* a = bucket(c.out_price, d);
            if (a == nullptr) {
                return false;
            }
            a->inflight += c.out_delta;
        }
        if (c.in_delta != 0) {
            accumulator* a = bucket(c.in_price, d);
            if (a == nullptr) {
                return false;
            }
            a->inflight += c.in_delta;
        }
    }

    // Compare against what the incremental path has been maintaining, and check
    // the intrusive lists while we are here.
    std::uint16_t linked_total = 0;
    if (!ring_.band_empty()) {
        for (std::int32_t d = ring_.min_depth(); d <= ring_.max_depth(); ++d) {
            const level_type* l = ring_.peek(d);
            if (l == nullptr) {
                continue;
            }
            const accumulator& a = acc[static_cast<std::uint32_t>(d) & mask];
            const qty_t expect_acked = (a.used && a.depth == d) ? a.acked : 0;
            const qty_t expect_inflight = (a.used && a.depth == d) ? a.inflight : 0;
            if (l->acked != expect_acked || l->inflight != expect_inflight) {
                return false;
            }
            if (l->price != ring_.price_at(d)) {
                return false;
            }

            std::uint16_t n = 0;
            slot_index_t prev = k_null_slot;
            for (slot_index_t si = l->head; si != k_null_slot;) {
                if (si >= Traits::max_orders || !pool_[si].active()) {
                    return false;
                }
                const auto& s = cslot(si);
                if (!s.has_flag(slot_type::flag_linked) || s.linked_depth != d) {
                    return false;
                }
                if (s.prev != prev) {
                    return false;
                }
                if (++n > Traits::max_orders) {
                    return false;  // cycle
                }
                prev = si;
                si = s.next;
            }
            if (n != l->order_count || prev != l->tail) {
                return false;
            }
            linked_total = static_cast<std::uint16_t>(linked_total + n);
        }
    }

    // Every non-orphaned order must be reachable from exactly one level.
    std::uint16_t expect_linked = 0;
    std::uint16_t blocked = 0;
    for (slot_index_t si = 0; si < Traits::max_orders; ++si) {
        if (!pool_[si].active()) {
            continue;
        }
        if constexpr (k_hosted) {
            // The order object still carries this stacker's tag and handle.
            const order_state& st = exec_->hosted(pool_[si].id).state;
            if (st.owner != extra_.owner || st.handle != si || st.state == order_state_t::free) {
                return false;
            }
        }
        const auto& s = cslot(si);
        if (s.has_flag(slot_type::flag_blocked_decrement)) {
            ++blocked;
        }
        if (s.inflight_modifies > cfg_.max_inflight_modifies) {
            return false;
        }
        // An order with modifies outstanding cannot have been settled, so it
        // must still be in one of the states that says the venue owes us an
        // answer.
        if (s.inflight_modifies > 0 && s.state != order_state_t::pending_modify &&
            s.state != order_state_t::pending_cancel) {
            return false;
        }
        // Every fill, cancel and acknowledgement pulls `acked_qty` up to what
        // has gone, so no order rests at less than nothing. A hosted view
        // applies the pull-up on read, where it holds by construction, and the
        // level totals below catch an executor that lowers its fields.
        if constexpr (!k_hosted) {
            if (s.acked_qty < s.filled + s.canceled) {
                return false;
            }
        }
        if (s.has_flag(slot_type::flag_orphaned)) {
            if (s.has_flag(slot_type::flag_linked)) {
                return false;
            }
            continue;
        }
        if (!s.has_flag(slot_type::flag_linked)) {
            return false;
        }
        ++expect_linked;
    }
    return linked_total == expect_linked && blocked == blocked_count_;
}

SLICK_STACKER_NAMESPACE_END
