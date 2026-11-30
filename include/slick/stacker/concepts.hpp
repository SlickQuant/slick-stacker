// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <slick/stacker/config.hpp>
#include <slick/stacker/hosted.hpp>
#include <slick/stacker/types.hpp>

#include <concepts>
#include <cstdint>
#include <type_traits>

SLICK_STACKER_NAMESPACE_BEGIN

/// Order identifiers must be cheap to copy, compare and hash. Integers and
/// pointers both qualify, so an executor can hand back either a venue order id
/// or a pointer straight into its own order table.
template <class T>
concept OrderIdLike =
    std::equality_comparable<T> && std::is_trivially_copyable_v<T> &&
    (std::integral<T> || std::is_pointer_v<T>) && !std::same_as<std::remove_cv_t<T>, bool>;

/// The order-entry interface the stacker drives.
///
/// `place` returns the identifier the venue or gateway assigned, or
/// `invalid_order_id` if the request could not be sent at all (a gate, a
/// throttle, an exhausted order pool). Returning `invalid_order_id` is not an
/// error the stacker propagates -- it simply stops adding at that level and
/// tries again on the next reconcile.
///
/// `modify` and `cancel` return false if the request could not be sent. The
/// stacker leaves its accounting untouched in that case, so a later reconcile
/// retries.
///
/// None of the three may call back into the stacker.
/// `place` receives the configured `order_type_t`; a replace does not, because
/// changing an order's kind mid-life is not something the stacker ever asks for.
template <class E>
concept OrderExecutor = requires(E& e, side_t s, price_t px, qty_t q, order_type_t ot,
                                 const typename E::order_id_t& id) {
    typename E::order_id_t;
    requires OrderIdLike<typename E::order_id_t>;
    { E::invalid_order_id } -> std::convertible_to<typename E::order_id_t>;
    { e.place(s, px, q, ot) } -> std::same_as<typename E::order_id_t>;
    { e.modify(id, px, q) } -> std::same_as<bool>;
    { e.cancel(id) } -> std::same_as<bool>;
};

/// Optional. When present, the stacker calls it once per reconcile after the
/// last message, so an executor that batches into a single gateway write can
/// flush at exactly the right point.
template <class E>
concept HasFlush = requires(E& e) { e.flush(); };

/// Optional, and the single biggest win available to an integrator.
///
/// Because the executor owns the order identifier, routing an inbound event
/// back to the stacker's slot normally costs a hash probe. If the executor can
/// store one 32-bit word alongside its own order record, the stacker keeps its
/// slot index there instead and every event handler becomes a single indexed
/// load with no hashing and no extra cache line touched.
template <class E>
concept HasOrderUserData = requires(E& e, const typename E::order_id_t& id, std::uint32_t v) {
    e.set_order_user_data(id, v);
    { e.get_order_user_data(id) } -> std::convertible_to<std::uint32_t>;
};

/// Optional, and takes precedence over `HasOrderUserData`.
///
/// The executor keeps the stacker's per-order state, an `order_state`, inside
/// its own order object, so the stacker keeps only a small link per order and
/// an event touches only the order object the executor has just updated. The
/// stacker reads the executor's acknowledged price and quantity and its filled
/// quantity in place, and never writes them: see `hosted_ref` for the rules
/// the executor keeps them by. `release_hosted` tells the executor the stacker
/// is done with an order; the order object must not be reused before it, and
/// like `place`, it may not call back into the stacker.
///
/// `hosted(id)` is called for every identifier an event carries, so it must
/// return a real order object for each; one whose `order_state` is all zero
/// is simply not the stacker's. For an order the stacker placed, it must
/// return the same object from `place` until `release_hosted`, and that
/// object must not move or be reused in between. The stacker asks once per
/// event and holds a pointer into the object until the event is handled,
/// across its own calls to `place`, `modify` and `cancel`: keep order objects
/// in a container that never moves them, not a `std::vector` that grows in
/// `place`. In a build without `SLICK_STACKER_VALIDATE` it checks only the
/// owner tag and the handle in the object, so an event for an object moved or
/// reused early is applied to the live order its handle names rather than
/// dropped; `validate()` catches it.
///
/// The stacker releases nothing when it is destroyed. Pull and settle first;
/// any object it still held keeps its owner tag and is the executor's to
/// reclaim.
///
/// `unacked_price` must be a constant expression. An executor with a member
/// named `hosted` or `release_hosted` that does not satisfy the whole concept
/// is rejected at compile time, rather than quietly keeping a pool.
template <class E>
concept HasHostedOrders = requires(E& e, const typename E::order_id_t& id) {
    { e.hosted(id) } -> std::same_as<hosted_ref>;
    e.release_hosted(id);
    { E::unacked_price } -> std::convertible_to<price_t>;
    typename std::integral_constant<price_t, static_cast<price_t>(E::unacked_price)>;
};

namespace detail {

/// Has a member by each hosting name, so in a class deriving from this and
/// from `E`, either name is ambiguous exactly when `E` has it too.
struct hosting_names {
    void hosted();
    void release_hosted();
};

/// Never created. The destructor is declared so that the one `E` has, which may
/// be deleted or private, is not asked for.
template <class E>
struct hosting_probe : E, hosting_names {
protected:
    ~hosting_probe();
};

/// A virtual destructor may be `final` or deleted, and deriving from either is
/// an error. No trait tells those from any other, so none is derived from.
template <class E>
concept Derivable = std::is_class_v<E> && !std::is_final_v<E> && !std::has_virtual_destructor_v<E>;

/// For a class not to be derived from: a single member by either name, or
/// either call made with the identifier as an lvalue or an rvalue.
template <class E>
concept OffersHosting = requires { &E::hosted; } || requires { &E::release_hosted; } ||
                        requires(E& e, typename E::order_id_t& id) { e.hosted(id); } ||
                        requires(E& e, typename E::order_id_t& id) { e.release_hosted(id); } ||
                        requires(E& e) { e.hosted(typename E::order_id_t{}); } ||
                        requires(E& e) { e.release_hosted(typename E::order_id_t{}); };

}  // namespace detail

/// True when `E` has a member named `hosted` or `release_hosted`, whatever its
/// signature, access or constraints: both names are reserved for hosting. A
/// class that is final or has a virtual destructor can't be searched by name,
/// so there it takes a member that can be named or called with an identifier.
/// `unacked_price` alone is not enough: an executor may well name its own
/// sentinel that.
template <class E>
concept DeclaresHostedOrders =
    (detail::Derivable<E> && (!requires { &detail::hosting_probe<E>::hosted; } ||
                              !requires { &detail::hosting_probe<E>::release_hosted; })) ||
    (!detail::Derivable<E> && detail::OffersHosting<E>);

/// Optional. Lets the executor veto acting on an order the stacker believes is
/// actionable -- for example one the gateway knows is already being cancelled.
/// Absent, the stacker relies solely on its own order state.
template <class E>
concept HasCanAct = requires(E& e, const typename E::order_id_t& id) {
    { e.can_act(id) } -> std::convertible_to<bool>;
};

SLICK_STACKER_NAMESPACE_END
