# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[semantic versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.3.0] - 2026-11-29

### Added

- Hosted order state. An executor that satisfies `HasHostedOrders` keeps the
  stacker's per-order state, a 48-byte `order_state`, in its own order object,
  and the stacker keeps only a small link per order. The stacker reads the
  executor's acknowledged price, acknowledged quantity and filled quantity in
  place and never writes them, and asks `hosted()` once per event. An executor
  with a member named `hosted` or `release_hosted` that does not satisfy the
  concept is a compile error. The README lists the rules the executor keeps
  them by.
- `bench_cold`, which times events with per-order state evicted to L3 and to
  DRAM, and `bench_mixed`, a mixed stream of market data and fills in bursts
  with other work between them, timed per burst and as per-event percentiles.
  Every executor variant in them keeps the same order manager record and does
  the same work on it, as do `BM_RecordRoute_*` and `BM_RecordFill_*` in
  `bench_events`.
- `prefetch(id)` on `stacker` and `stacker_pair`: a hint that starts fetching
  what the next event for `id` reads, so a caller draining several events can
  overlap that event's misses with the current one's work.

### Changed

- Turning a price into a ring depth is a shift and a multiply by the tick's
  inverse instead of a 64-bit division, which takes 7 to 18% off a fill.
- `ab_compare.py` also compares `bench_cold` and `bench_mixed` by default, and
  takes `--filter`.

### Fixed

- An acknowledgement for less than has already filled or been cancelled left
  a negative quantity resting on the level, and an order it finished was never
  retired. Nothing rests now, the finished order leaves, and `validate()`
  asserts `acked_qty >= filled + canceled`.

## [0.2.0] - 2026-10-01

### Added

- Reject latching. `clear_rejects()` lifts every latch (on `stacker` and
  `stacker_pair`), and `rejected_at(price)` reports whether the stacker is
  holding off a price the venue terminally refused.
- Value bounds: `k_min_price`/`k_max_price` (±(2^62 − 1)) and `k_max_qty`
  (2^42 − 1), with `price_in_range()` and `clamp_qty()`. Within them no
  arithmetic the stacker does can overflow, whatever the caller or venue sends.
- `stacker_config::sanitized<Traits>()` — a copy with every field `validate`
  would reject replaced by the nearest usable value. Also
  `max_fitting_levels<Traits>()` and `clamp_levels<Traits>()`.
- `config_error::ladder_exceeds_capacity`, for a ladder
  (`(levels + slack_levels) * level_gap_ticks`) that does not fit in
  `Traits::level_capacity`, and `config_error::qty_out_of_range`, for a
  `stack_qty`, `qty_profile` entry or `max_level_qty` above `k_max_qty`.

### Changed

- A terminal reject is no longer resent. A rejected new order, or a rejected
  modify moving an order to a new price, latches that price until a quote
  changes the level's target or `clear_rejects()` is called; re-asserting the
  same quote does not lift it. A terminally rejected modify also marks the order
  as one the venue will not amend: it is cancelled rather than modified from
  then on. `throttled` and `retryable` still resend, and rejected cancels are
  still retried (except `too_late_to_act`).
- The stacker runs on `cfg.sanitized<Traits>()`, so an unvalidated config can
  no longer corrupt it, and `config()` always passes `validate`. `config()` now
  reports the `qty_profile` in force (pointing at the stacker's own copy)
  rather than an empty span.
- `validate()` rejects ladders wider than the price ring, which previously
  aliased rungs and rebuilt the grid on every quote move. At runtime `levels` is
  clamped to what fits, keeping the leading entries of a `qty_profile` sized
  for the requested ladder.
- `quote()` with a price outside `price_in_range`, or whose ladder would reach
  past it, quotes nothing. Acknowledged, filled and cancelled quantities are
  clamped to `k_max_qty`, and cumulative fills and cancels saturate there.
- An acknowledgement that books a different price or quantity from the request
  is adopted as live state once the order owes no further answers, and the next
  `reconcile()` reprices or tops up toward the target. A booked price the grid
  cannot address cancels the order.
- `on_book_level` and `on_queue_position` mark the stacker dirty only when the
  update opens the queue-gap gate at a level it is holding back, so a busy book
  feed no longer turns into empty reconciles.
- `stacker_pair::on_top_of_book` marks a side dirty when the move changes that
  side's placement limit, so a level the market has just unblocked is picked
  up.
- Performance: Fibonacci hashing in the order-id index, a hot-first
  `order_slot` layout, a rung-stepping walk in the shape pass, de-duplicated
  level lookups in the accounting, and a single queue cursor per source level in
  the reprice pass.

### Fixed

- `stacker_pair` could send both sides of a self-crossing quote in one
  `reconcile()` when the book had no market top. Each side's limit is now
  refreshed immediately before it reconciles; the bid takes contested prices.
- Cancels of orders left behind by a grid rebuild were never retried when
  refused, and under `ack_required` were sent to unacknowledged orders. They
  now go through the normal cancel path: deferred onto the acknowledgement,
  retried on refusal, and counted in `blocked_count()` until they go out.
- A destination level that could not take a reprice stopped the reprice pass
  from moving orders into levels behind it.
- A fill reported at a price with no level claimed a ring slot, which could
  force a needless grid rebuild.
- A `configure()` that changed `tick_size` after a `quote(k_null_price, ...)`
  rebuilt the grid around the null price. It now keeps the old anchor.

## [0.1.1] - 2026-08-19

### Added

- `SLICK_STACKER_VERSION_STRING` — the version as a string literal.
- `SLICK_STACKER_VERSION` — the version as one comparable integer
  (`major * 10000 + minor * 100 + patch`), so a dependent can gate on a release
  with `#if SLICK_STACKER_VERSION >= 10200`.

### Changed

- The version macros moved out of `config.hpp` into `version.hpp`, generated by
  CMake from `cmake/version.hpp.in`. The version is now written down once, in
  the `project()` call, and the header cannot drift from it. The generated file
  is committed alongside the hand-written headers, so `include/` still stands on
  its own for anyone consuming it without CMake.
- `k_null_price` is now the top of `price_t`'s range rather than the bottom,
  matching the shape of `k_no_qty_limit` and the "no price" sentinel used by
  common trading frameworks, which removes a translation step at the integration
  boundary. Every use of the constant inside the library is an equality test
  evaluated before any ordering comparison, so behaviour is unchanged — but any
  consumer that hardcoded the literal instead of using the constant must be
  updated.

## [0.1.0] - 2026-08-10

First release.

### Added

- `stacker<Executor, Side, Traits>` — single-sided order stacker. Takes one
  price and quantity and maintains a configured ladder of orders behind it.
- Order entry as a compile-time policy, constrained by the `OrderExecutor`
  concept. Optional `flush()`, `can_act()` and user-data hooks are detected and
  used when present.
- `order_type` — `limit` (default) or `gtc`, passed to `Executor::place`. Only
  resting kinds are offered: an order the venue kills on arrival cannot hold a
  level of a ladder. Changing it at runtime, through `set_order_type()` or a
  `configure()` carrying a different kind, cancels every working order and
  replaces it with the new one — a modify cannot change an order's kind.
- Ladder shape: `levels`, `level_gap_ticks`, a uniform `stack_qty` or a per-rung
  `qty_profile`, and `max_level_qty`.
- Order sizing: `max_order_qty`, `min_order_qty`, `qty_increment` and
  `max_orders_per_level`.
- Reprice pass — surplus orders are moved into levels that need quantity rather
  than cancelled and re-sent, and are resized to what the destination wants on
  the way. A ladder walking one tick costs two messages at any depth and places
  no new orders.
- Deferred actions for venues that will not act on an unacknowledged order
  (`ack_required`), including free reinstatement of a deferred cancel when the
  target returns.
- `max_inflight_modifies` — chained replaces for venues that accept a modify
  against an order whose previous one is still unanswered, removing a round trip
  between the strategy deciding and the venue hearing about it. Defaults to 1,
  which is the wait-for-the-answer behaviour.
- Queue-gap gating (`queue_gap`, fed by `on_queue_position`), slack retention
  (`slack_levels`) and quantity hysteresis (`qty_hysteresis`).
- Crossing protection via `on_opposite_top`.
- Overfill guard: adds are suppressed while a reduction the executor refused to
  send is outstanding.
- `stacker_pair` — both sides plus the guard that keeps them off each other's
  prices.
- `function_executor` — a `std::function`-backed adapter for non-hot-path use.
- `validate()` — rebuilds level accounting from the underlying orders and
  compares against the incrementally maintained values.
- 164 unit tests and two benchmark suites.

[Unreleased]: https://github.com/SlickQuant/slick-stacker/compare/v0.3.0...HEAD
[0.3.0]: https://github.com/SlickQuant/slick-stacker/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/SlickQuant/slick-stacker/compare/v0.1.1...v0.2.0
[0.1.1]: https://github.com/SlickQuant/slick-stacker/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/SlickQuant/slick-stacker/releases/tag/v0.1.0
