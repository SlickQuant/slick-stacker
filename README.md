# slick-stacker

A standalone, header-only order stacker for low-latency trading.

Give it one price and one quantity. It places that quote, builds a configured
ladder of orders at the price levels behind it, and then keeps the whole
structure in agreement with the venue as acknowledgements, fills, cancels and
rejects come back.

It depends on nothing but the standard library. Order entry is a template
parameter, so the stacker drops into any strategy framework — or none.

```cpp
#include <slick/stacker/stacker.hpp>

using namespace slick::stacker;

struct my_executor {
    using order_id_t = std::uint64_t;
    static constexpr order_id_t invalid_order_id = 0;

    order_id_t place(side_t side, price_t price, qty_t qty, order_type_t type);
    bool       modify(const order_id_t& id, price_t price, qty_t qty);
    bool       cancel(const order_id_t& id);
};

stacker_config cfg;
cfg.tick_size = 25;
cfg.levels    = 3;      // three rungs behind the quote
cfg.stack_qty = 10;     // ten on each of them

my_executor exec;
stacker<my_executor, side_t::buy> bid{exec, cfg};

bid.quote(500'000, 25);
bid.reconcile();
```

That asks for:

| price     | quantity |
| --------- | -------- |
| 500'000   | 25       |
| 499'975   | 10       |
| 499'950   | 10       |
| 499'925   | 10       |

and sends exactly the four orders needed to establish it.

## Requirements

C++20, header-only, no dependencies. Tested on GCC, Clang and MSVC.

```cmake
find_package(slick-stacker CONFIG REQUIRED)
target_link_libraries(my_strategy PRIVATE slick::stacker)
```

or fetched at configure time:

```cmake
include(FetchContent)
FetchContent_Declare(slick-stacker
    GIT_REPOSITORY https://github.com/SlickQuant/slick-stacker.git
    GIT_TAG        v0.3.0
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(slick-stacker)

target_link_libraries(my_strategy PRIVATE slick::stacker)
```

or vendored:

```cmake
add_subdirectory(external/slick-stacker)
target_link_libraries(my_strategy PRIVATE slick::stacker)
```

Tests build only when slick-stacker is the top-level project, and benchmarks and
examples are off unless asked for, so consuming it any of these three ways costs
nothing but the headers.

## The shape

`quote(price, qty)` sets the top of the stack. Everything behind it comes from
the configuration:

```cpp
cfg.levels          = 4;    // rungs behind the quote
cfg.level_gap_ticks = 2;    // every other tick
cfg.stack_qty       = 10;   // uniform rung size

static constexpr std::array<qty_t, 4> profile{30, 20, 20, 10};
cfg.qty_profile = profile;  // ...or a size per rung, nearest first
```

The ladder always grows away from the market: down in price for a buy stack, up
for a sell stack.

Two ways to step back:

- `quote(price, 0)` pulls the top level and **leaves the ladder working**. Use
  it to come off the touch without giving up depth.
- `pull()` zeroes everything.

## Events, and why they never send

Every `on_*` handler updates state and marks the stacker dirty. None of them
sends a message. The work happens in `reconcile()`, which you call once after
draining a batch of events:

```cpp
for (const auto& ev : incoming) {
    switch (ev.type) {
        case accepted: bid.on_accepted(ev.id, ev.price, ev.qty);   break;
        case filled:   bid.on_filled(ev.id, ev.qty, ev.price);     break;
        case canceled: bid.on_canceled(ev.id, ev.qty);             break;
        case rejected: bid.on_rejected(ev.id, ev.reason);          break;
        // ...
    }
}
bid.reconcile();   // one pass for the whole batch
```

A burst of twenty fills costs one recalculation rather than twenty, and no
intermediate state ever reaches the wire. Re-asserting a quote that has not
changed costs a few nanoseconds and sends nothing at all.

Pass `on_accepted` and `on_replaced` the price and quantity the venue actually
booked, even when they differ from the request. Once the order owes no further
answers, the booked values become what the stacker believes is working, and
the next `reconcile()` reprices or tops up toward the target. A booked price
the grid cannot address — off the tick grid, or outside the
[value ranges](#value-ranges) — belongs to no level, so that order is cancelled
and the level rebuilt.

### Rejects

Pass every reject's `reject_reason_t` through; the stacker's response depends on
it.

- `throttled` and `retryable` (`is_retryable(reason)`) change nothing: the
  next `reconcile()` sends the same request again.
- Every other reason, `unknown` included, is terminal. A rejected new order, or
  a rejected modify that was moving an order to a new price, **latches** that
  price: nothing more is sent there until a quote changes that level's target
  or you call `clear_rejects()`. Re-asserting the same quote does not lift it,
  so an `invalid_price` or `risk_limit` cannot become a reject-and-resend loop.
  `target_at` still reports what you asked for; `rejected_at(price)` says
  whether the stacker is holding off.
- A terminally rejected modify also marks the order as one the venue will not
  amend. It is never modified again: where it would have been shrunk or
  repriced it is cancelled, and the add pass replaces what is still wanted.
  `too_late_to_act` does this too, but latches no price — the order was
  finishing, not misplaced.
- A rejected cancel is always retried, since a cancel only ever takes exposure
  off — except `too_late_to_act`, which waits for the fill or cancel already on
  its way.

Call `clear_rejects()` (on a `stacker_pair`, both sides) once whatever made the
venue refuse — a risk limit, a price band, a closed session — has been dealt
with.

## Configuration

| Field | Meaning |
| --- | --- |
| `tick_size` | Minimum price increment. All ladder prices are multiples of this. |
| `levels` | Rungs behind the quote. The quote itself is not counted. |
| `level_gap_ticks` | Tick spacing between rungs. `1` is a contiguous ladder. `(levels + slack_levels) * level_gap_ticks` must stay under `Traits::level_capacity`. |
| `stack_qty` | Uniform rung size, used when `qty_profile` is empty. |
| `qty_profile` | Per-rung sizes, nearest rung first. Copied, not retained. |
| `max_level_qty` | Cap on total resting quantity at any one price. |
| `max_order_qty` | Largest single order. A rung needing more is split. |
| `min_order_qty` | Smallest single order. Residuals below this go unquoted. |
| `qty_increment` | Order quantities round down to a multiple of this. |
| `max_orders_per_level` | Cap on concurrent orders at one price. |
| `slack_levels` | Rungs past the bottom that are kept rather than cancelled. |
| `qty_hysteresis` | Do not top a working level up for less than this. |
| `queue_gap` | Market quantity required behind our last order before adding another at that price. |
| `order_type` | `limit` (default) or `gtc`. Passed to `place`. |
| `ack_required` | The venue will not act on an order it has not acknowledged. |
| `max_inflight_modifies` | How many modifies may be outstanding against one order. 1 waits for each to be answered. |
| `prefer_modify` | Reprice surplus orders instead of cancel-and-replace. |
| `refill_on_fill` | Whether a fill re-arms the level automatically. |

`cfg.validate<Traits>()` returns a `config_error` describing the first problem,
or `config_error::ok`. Validate your config: a bad one is a bug in the caller.
The stacker will not be corrupted by one, though — it runs on
`cfg.sanitized<Traits>()`, which replaces the fields `validate` would reject
with the nearest usable value. `config()` returns the config actually in force,
including the stacker's own copy of the profile, and it always passes
`validate`:

- `tick_size <= 0` and `level_gap_ticks == 0` become 1. A tick of 1 is rarely
  the venue's grid, which is why validating is still on you.
- `levels` is clamped to `Traits::max_levels` and to what fits in the price ring
  at the configured gap and slack (`cfg.max_fitting_levels<Traits>()`), which
  `validate` reports as `ladder_exceeds_capacity`. A `qty_profile` sized for
  the requested `levels` keeps its leading entries; a profile of any other size
  is dropped in favour of `stack_qty`. Negative entries in the profile are
  clamped to 0 as the stacker copies it — `sanitized()` itself cannot rewrite a
  span it only borrows, so it is the one thing `validate` can still reject in
  its result.
- Negative quantities become 0, `qty_increment <= 0` becomes 1, a
  `max_order_qty` below `min_order_qty` is raised to it, and a zero
  `max_orders_per_level` or `max_inflight_modifies` becomes 1.
- `stack_qty`, `qty_profile` entries and a `max_level_qty` other than
  `k_no_qty_limit` are capped at `k_max_qty` (`validate` reports
  `qty_out_of_range`). As with negative entries, the profile is capped as the
  stacker copies it.

### Value ranges

`price_t` and `qty_t` are 64-bit, but the stacker works within narrower ranges so
that none of its arithmetic can overflow, whatever the caller or the venue
passes in:

| | Range | |
| --- | --- | --- |
| Prices | `[k_min_price, k_max_price]`, ±(2^62 − 1) | Any two are less than 2^63 apart, and the `k_null_price` sentinel is outside. |
| Quantities | `[0, k_max_qty]`, 2^42 − 1 (about 4.4e12) | Keeps a level's totals, summed over up to 2^16 orders, inside 2^62. |

- A `quote()` outside the price range, or whose ladder would reach past it,
  quotes nothing: the next `reconcile()` takes the stack out as if pulled. Its
  quantity is clamped to `k_max_qty`.
- A price outside the range anywhere else — an acknowledgement, a fill, a book
  update, a lookup such as `working_at` — matches no level. So does a price more
  than 2^30 ticks from the grid's anchor; a quote that far away rebuilds the
  grid, as any quote the ring cannot reach does.
- Acknowledged, filled and cancelled quantities are clamped to `k_max_qty`, and
  an order's cumulative fills and cancels saturate there. A negative book
  quantity reads as an empty book.

`price_in_range(p)` and `clamp_qty(q)` are the same checks the stacker applies,
for screening values at your own boundary.

### Things worth knowing

**`order_type`** — `limit` by default. Both kinds carry a price, so both are
limit orders in the FIX sense; what differs is how long the venue keeps them,
and that is the venue's business rather than the stacker's.

There is deliberately no immediate-or-cancel option. A level of a ladder is a
resting order by definition, and an order the venue kills on arrival cannot hold
one — the level would look short again straight away and the next reconcile
would send another, forever. Send those directly rather than through a stacker.

Changing it at runtime — `set_order_type(t)`, or a `configure()` carrying a
different one — cancels every working order and replaces it with the new kind on
the next `reconcile()`. A modify carries price and quantity only, so there is no
amending an order into a different kind; two messages per working order is what
the change costs. Between the cancel and its confirmation the venue is briefly
holding both, exactly as it is for any other cancel-and-replace. Set it once at
startup unless you mean to pay that.

**`ack_required`** — set it true unless you know your venue accepts a modify or
cancel against an order it has not yet acknowledged. When true, the stacker
records the action against the order and sends it from the acknowledgement. The
level's accounting drops the quantity immediately either way, so nothing
double-counts in the meantime.

**`max_inflight_modifies`** — 1 by default, meaning a change waits for the
modify already in flight to be answered. That is a round trip between the
strategy deciding and the venue hearing about it. Venues that chain replaces on
the client order id (CME among them) accept a modify against an order whose
previous one is unanswered; raise this to use that. Intent is never lost either
way — at 1 it is merely delayed — so this is a latency knob, and the price of
raising it is that until the chain drains the venue is working a quantity you no
longer intend. Independent of `ack_required`, which governs the *first* request
against an order rather than subsequent ones.

**`refill_on_fill`** — false by default. A fill reduces both the level's working
quantity and its target, so the stack settles at what is left and waits. The
alternative is a stacker that quietly re-arms size nobody re-authorised. Set it
true if automatic replenishment is what you want. The target consumed is the one
at the fill's reported price (the order's acked price if you pass `k_null_price`);
a fill at a price where the stack has no level consumes nothing.

**`queue_gap`** — needs `on_queue_position` to be fed. Without it a non-zero
`queue_gap` holds every level to a single order. Leave it at zero if you have no
queue-position feed. `on_book_level` and `on_queue_position` are cheap to call
either way: they record the value but only mark the stacker dirty when the gate
is on and the update opens it at a level it is holding back. An update that
leaves the gate shut costs a store, not a reconcile.

## Both sides

`stacker_pair` runs a bid and an offer stack and stops them stepping on each
other:

```cpp
#include <slick/stacker/stacker_pair.hpp>

stacker_pair<my_executor> book{exec, bid_cfg, ask_cfg};
book.on_top_of_book(market_bid, market_ask);
book.quote(bid_px, bid_qty, ask_px, ask_qty);
book.reconcile();

book.on_filled(side_t::buy, id, qty, price);   // side is explicit: no guessing
```

Each side is given a placement limit that is the tighter of the market's
opposite top and the nearest price the other side may still be holding, so the
bid ladder can never walk into a live offer of our own. The limit is refreshed
between the two sides within a single `reconcile()`, so a quote that crosses
itself — even on a book with no market top — never sends both sides: the bid
reconciles first and takes the contested prices, and the offer is held above
it. Because a resting order has to actually be withdrawn before the other side
may use its price, resolving a crossed quote takes a round trip; `dirty()`
stays true until it has settled. `on_top_of_book()` marks a side dirty when the
move changes its limit (so a level the market has just unblocked is picked up),
and is free when it does not.

## Threading

Single-threaded and lock-free: no mutexes, and no atomics or allocation after
construction. Deliver market data and order events on the same thread that calls
`quote` and `reconcile`. If they arrive on another thread, hand them across with
an SPSC queue — [slick-queue](https://github.com/SlickQuant/slick-queue) is
built for it — and drain it before reconciling.

## Sizing

Everything the stacker owns is a fixed array sized from a traits type:

```cpp
struct my_traits {
    static constexpr std::uint16_t level_capacity = 512;  // power of two
    static constexpr std::uint16_t max_orders     = 512;
    static constexpr std::uint16_t max_levels     = 64;
};

stacker<my_executor, side_t::buy, my_traits> bid{exec, cfg};
```

`level_capacity` bounds the *live* price range, not the absolute one: a quote
can walk arbitrarily far as long as it does not leave orders strewn across more
than that many ticks. If it ever does, or the tick grid shifts underneath the
stacker, the grid is rebuilt — everything working is cancelled and the stack
starts again around the new price. Those cancels follow the same rules as any
other: under `ack_required` an unacknowledged order is cancelled from its
acknowledgement, and a cancel the executor refuses or the venue rejects is
retried on the next `reconcile()`, with adds held back (`blocked_count()`)
until it goes out. `rebase_count()` reports how often a rebuild has happened;
in steady state it should stay at one.

## Making event routing free

Your executor owns the order identifier, so routing an event back to the
stacker's slot normally costs a hash probe. If the executor can store one 32-bit
word alongside its own order record, add two methods and the stacker will keep
its slot index there instead:

```cpp
void          set_order_user_data(const order_id_t& id, std::uint32_t v);
std::uint32_t get_order_user_data(const order_id_t& id) const;
```

The hash table then compiles away entirely and every event handler becomes a
single indexed load. Worth about 15-25% of the routing cost.

Two other optional methods are picked up the same way:

```cpp
void flush();                       // called once per reconcile, after the last message
bool can_act(const order_id_t& id); // veto acting on an order the gateway knows is finished
```

## Keeping the order state in your order object

Without this every order exists twice: your order object, and the stacker's own
80-byte slot. If the slot has gone cold by the time an event arrives, as it does
in a busy process, the event pays for a cache miss your order manager didn't.
Give the stacker 48 bytes of your order object instead. It then keeps only a
small link per order (queue links, id and placed price; 16 bytes with a 32-bit
id, 24 with a 64-bit one), which no event on an acknowledged order touches:

```cpp
struct alignas(128) order {                    // two cache lines
    // ... your 80 bytes, including acked_price, acked_qty, filled_qty ...
    slick::stacker::order_state stacker{};     // 48 bytes, zeroed when created
};

static constexpr price_t unacked_price = NULL_PRICE;  // acked_price before the first ack
slick::stacker::hosted_ref hosted(const order_id_t& id);  // {o.stacker, o.acked_price, o.acked_qty, o.filled_qty}
void release_hosted(const order_id_t& id);     // the stacker is done with this order
```

Use an identifier that finds the object in one load, such as its pool index.
The stacker reads your `acked_price`, `acked_qty` and `filled_qty` and never
writes them. In return you keep them by these rules:

- Call the stacker on each report **before** you update the order.
- Then set `acked_price` and `acked_qty` to exactly the price and quantity you
  passed to `on_accepted` or `on_replaced`, and add exactly the `fill_qty` you
  passed to `on_filled` to `filled_qty`. Skip a fill of zero or less: the
  stacker ignores it.
- Change them at no other time, partial cancels and restatements included.
- Don't move or reuse the order object before `release_hosted`. The stacker
  holds a pointer into it for the length of each event, across its own calls
  to `place`, `modify` and `cancel`, so keep order objects in a container that
  never moves them, not a `std::vector` that grows in `place`.
- Pull and settle before destroying a hosting stacker. It releases nothing on
  destruction; any object it still holds keeps its owner tag and is yours to
  reclaim.

Unsigned quantities bind with `reinterpret_cast<const std::int64_t&>`. Break a
rule and the level totals drift without an error, which `validate()` catches.
Hosting takes precedence over the user-data hook.

Both call names are reserved. Give your executor a member named `hosted` or
`release_hosted` without the rest of the interface, with the wrong types, or
with an `unacked_price` that isn't `constexpr`, and the stacker refuses to
compile rather than quietly keeping its pool. Turning hosting off with a
`requires` clause counts too, so put the calls in a derived executor instead.
An executor that is `final` or has a virtual destructor gets a narrower check,
which can miss overloads and private members.

With per-order state in DRAM, a queue-position event costs about 133 ns hosted
against 221 to 249 with a pool, and a fill through the order manager 167 against
241 to 272. Hot, a fill costs about the same either way, and a mixed stream runs
about 3 ns an event slower hosted, so it pays where orders go cold between
events. Every variant in those numbers keeps the same order record and does the
same work on it. See `docs/PERFORMANCE.md`.

### Prefetching ahead

Draining a queue of events, you know the orders coming up before you handle
this one. Tell the stacker a few events ahead, and fetch your own record too:

```cpp
constexpr std::size_t ahead = 4;
for (std::size_t i = 0; i < n; ++i) {
    if (i + ahead < n) {
        const order_id_t next = ev[i + ahead].id;
        st.prefetch(next);                    // a hint: changes nothing
        __builtin_prefetch(&orders[next]);    // your record; _mm_prefetch on MSVC
    }
    handle(ev[i]);
}
```

Hosted, the stacker fetches the lines holding its state and your three fields.
That only helps if `hosted(id)` finds your object with no load of its own,
like `&orders[id]`. If it probes a map, the probe is the miss.

With the state in DRAM and events handled one at a time, four ahead cuts a
queue-position event by about two thirds and a fill by half, and one ahead gets
more than half of that. Four and eight ahead can't be told apart, and 16 is no
better. With the hash the stacker can reach only the index entry; with the
user-data hook, nothing at all, since the slot index sits in your record and
only your own prefetch can reach it. A fill that finishes an order still misses
on the order's link entry, whose index is in the state and so can't be fetched
ahead.

Within a burst the processor already overlaps much of each miss, so the extra
prefetches cost 3 to 7 ns an event hot and at best broke even with a megabyte of
other work between bursts. Only a busier run saw them pay.

## Performance

MSVC 19.44 Release (`/O2`), one pinned core of a Ryzen 9 5900HX that was not
idle, so read these as upper bounds. See `docs/PERFORMANCE.md` for the full set,
the exact environment, and how to reproduce.

| Operation | 4 rungs |
| --- | --- |
| Re-assert an unchanged quote | ~6 ns |
| Change the top level size | ~220 ns |
| Walk the quote one tick | ~480 ns, 2 messages, nothing placed |
| Route an order event | ~9 ns hashed, ~7 ns with user data |
| Apply a fill | ~44 ns |

The library is header-only, so the stacker itself always compiles inside your
translation unit. Your executor is the part that may not: `get_order_user_data`
runs on every event and `place`/`modify`/`cancel` on every message, so define
them where the stacker can see them (in a header), or build with link-time
optimisation (`/GL` + `/LTCG`, `-flto`) if they live in a separate `.cpp`.

## Building and testing

```sh
cmake -B build -DSLICK_STACKER_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Benchmarks and examples are off by default:

```sh
cmake -B build -DSLICK_STACKER_BUILD_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target run_benchmarks

cmake -B build -DSLICK_STACKER_BUILD_EXAMPLES=ON
cmake --build build --target simple_stack && ./build/examples/simple_stack
```

`examples/simple_stack.cpp` is a complete integration in one file — an executor,
a stack, a price move, a fill and the recovery — and prints every message it
sends. With the tests also on, CTest runs it as a smoke test.

CI builds and tests on Linux, Windows and macOS. It also runs the suite under
AddressSanitizer and UndefinedBehaviorSanitizer (clang and gcc), checks
formatting with clang-format 20.1.8, and compares benchmarks against the base
commit. To reproduce the sanitizer run:

```sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
cmake -B build-san -DCMAKE_BUILD_TYPE=Debug -DSLICK_STACKER_BUILD_EXAMPLES=ON \
      "-DCMAKE_CXX_FLAGS=$SAN -O1" "-DCMAKE_EXE_LINKER_FLAGS=$SAN"
cmake --build build-san && ctest --test-dir build-san --output-on-failure
```

The formatting check runs locally as a build target whenever slick-stacker is the
top-level project and clang-format is on the `PATH` (or
`SLICK_STACKER_CLANG_FORMAT` points at it): build `format-check` to check, or
`format` to rewrite the sources in place. Neither is part of the
default build. Use the same clang-format release as CI — configure warns if it
differs — since formatting changes between releases:

```sh
cmake --build build --target format-check
cmake --build build --target format
```

The benchmark check builds the base and the change on one runner and runs
`benchmarks/ab_compare.py`, which alternates the two builds benchmark by
benchmark and fails on a confirmed slowdown: more than 5% in geometric mean, or
more than 25% on any one benchmark. To run it locally, point it at two benchmark
build directories:

```sh
python3 benchmarks/ab_compare.py --base build-base/benchmarks --head build/benchmarks
```

The test suite defines `SLICK_STACKER_VALIDATE` and calls `validate()` after
every step. That function rebuilds each level's counters from the orders feeding
them and compares against the values the fast path has been maintaining
incrementally — it is what keeps the incremental accounting honest. It is not
cheap; leave it out of production builds.

## Design

`ARCHITECTURE.md` covers how the levels are stored, how the accounting works,
and what each of the four reconcile passes is for.

## Licence

MIT. See `LICENSE`.
