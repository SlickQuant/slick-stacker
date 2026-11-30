# Performance

Treat these numbers as shape, not specification — re-run on your own hardware
before designing a budget around them.

## Environment

| | |
| --- | --- |
| Source | per section — see [Provenance](#provenance) |
| CPU | AMD Ryzen 9 5900HX, 8 cores / 16 threads, 32 KiB L1d, 512 KiB L2 per core, 16 MiB L3 |
| OS | Windows 11 Pro 10.0.26200 |
| Compiler | MSVC 19.44.35215, C++20 |
| Flags | Release: `/MD /O2 /Ob2 /DNDEBUG`, plus `/O2 /W4` from `benchmarks/CMakeLists.txt` |
| Library | google/benchmark v1.8.3 |
| `Traits` | default (`level_capacity = 256`, `max_orders = 256`, `max_levels = 64`) |
| Pinning | one logical CPU (affinity mask `0x10`), `HIGH_PRIORITY_CLASS` |

**The machine was not idle** while these were taken — other processes held it at
50–80% CPU. The figures are therefore upper bounds, and identical code measured
within ±15% of itself from one benchmark to the next (±3% in geometric mean).
Re-run on a quiet machine before quoting an absolute figure.

## Provenance

Each section was measured on the source tree of one commit, unmodified except
where noted. Later commits have not been re-measured, so check out the listed
commit before comparing a figure against your own run.

| Section | Measured on |
| --- | --- |
| [Quoting](#quoting), [Slicing](#slicing) | `78d2b7d` |
| [Events](#events) | `ab3fdeb` |
| [What resizing on reprice is worth](#what-resizing-on-reprice-is-worth) | `9643a24` (initial implementation); the "capped" variant is that tree with the reprice resizing taken out |
| [Cold order state](#cold-order-state), [Mixed workload](#mixed-workload) | `f9da5de` plus everything under Unreleased in `CHANGELOG.md` |

## Reproducing

```sh
git checkout <commit from the table above>
cmake -B build -DSLICK_STACKER_BUILD_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target run_benchmarks
```

Make sure `SLICK_STACKER_VALIDATE` is **not** defined. It turns on invariant
checks that are O(capacity) and will dominate every measurement.

## Method

Every figure below is a measured median, not an estimate or a projection. Each
benchmark was run on its own (`--benchmark_filter`), five repetitions of at least
0.05 s, and the best median of three rounds is reported:

```sh
start /wait /high /affinity 10 bench_quote.exe --benchmark_filter=^BM_WalkOneTick/4$ ^
    --benchmark_repetitions=5 --benchmark_min_time=0.05s --benchmark_report_aggregates_only=true
```

Variance *between* separate invocations on a loaded machine easily swamps a 10%
change, so never compare a number from one session against a number from
another. To attribute a change to a code change, build both variants and
alternate them benchmark by benchmark — A, B, A, B — so that load drift lands on
both equally, then compare best medians. `benchmarks/ab_compare.py` does exactly
this given two build directories, and CI runs it on every change against its base
commit.

Every benchmark ends each iteration in `bench_support::keep`, which escapes the
stacker and a running checksum of every message the executor was asked to send,
then clobbers memory. The optimiser therefore has to assume the stacker's state
and the messages are read afterwards, and cannot drop or simplify the measured
work. `msgs/iter` reports what each iteration actually sent, so a change in
behaviour shows up next to a change in time.

## Quoting

`Arg` is the number of rungs behind the quote.

| Benchmark | 1 | 4 | 8 | 16 | msgs/iter |
| --- | --- | --- | --- | --- | --- |
| `BM_RequoteUnchanged` | 5.7 ns | 5.7 ns | 5.8 ns | 5.8 ns | 0 |
| `BM_RequoteTopSizeOnly` | 194 ns | 216 ns | 285 ns | 385 ns | 1 |
| `BM_WalkOneTick` | 347 ns | 482 ns | 446 ns | 579 ns | 2 |
| `BM_JumpWholeStack` | 783 ns | 1348 ns | 2375 ns | 3811 ns | rungs + 1 |
| `BM_PullAndRebuild` | 573 ns | 1319 ns | 2275 ns | 4879 ns | 2 × (rungs + 1) |

`BM_WalkOneTick/4` above `/8` is the noise band described under
[Environment](#environment), not a property of the code.

`BM_WalkOneTick` includes draining the acknowledgements, and sends
**2 messages per tick regardless of ladder depth** — the reprice pass carries
the ladder along rather than rebuilding it, resizing the moved order to what its
destination wants so no separate order has to be placed behind it.

Re-asserting an unchanged quote is flat in the number of rungs because it does
not touch them: `quote()` compares against the quote already in force and
returns without marking the stacker dirty. Since that is what a strategy does on
most ticks, it is the number worth optimising, and the one worth watching for
regressions.

`BM_JumpWholeStack` is the worst case — a price move large enough that no level
survives, so every rung is repriced to its new price.

## Slicing

`Arg` is `max_order_qty` against a level target of 40 across 4 rungs, so smaller
values mean more orders for the same shape.

| `max_order_qty` | time | msgs/iter | live orders |
| --- | --- | --- | --- |
| 40 | 385 ns | 2 | 6 |
| 10 | 783 ns | 4 | 8 |
| 5 | 1803 ns | 8 | 16 |

Cost tracks order count rather than level count, which is what you would want:
the per-level work is amortised and the per-order work is what scales.

`BM_WalkDeepQueue` takes that to its limit: 4 rungs of 40 one-lot orders each,
200 orders live, so every one-tick walk moves 40 orders out of one level. It
runs at **7.0 µs, 40 messages per tick** — about 176 ns per order moved, sent
and acknowledged. The reprice pass walks each source queue once per pass rather
than restarting at its tail after every move, so a queue whose back orders
cannot move (being cancelled, too large for the surplus, or refused by the
executor) costs one look at each of them, not one per order moved.

## Events

| Benchmark | time |
| --- | --- |
| `BM_RouteEvent_Hashed` | 9.1 ns |
| `BM_RouteEvent_UserData` | 6.8 ns |
| `BM_QueueFeed_GateShut` | 17.8 ns |
| `BM_BookFeed_GateShut` | 23.0 ns |
| `BM_OnFilled` | 44.1 ns |
| `BM_EventBatchThenReconcile/1` | 124 ns |
| `BM_EventBatchThenReconcile/8` | 421 ns |
| `BM_EventBatchThenReconcile/32` | 1.44 µs |

This table was measured on `ab3fdeb`, after the rest of the file and in one
session of its own: each benchmark alternated against the previous build, pinned, best median of
four rounds of five repetitions, from google-benchmark's `real_time`. (On
Windows `cpu_time` comes from a clock that ticks every 15.6 ms, which quantizes
short runs to tens of percent; do not compare on it.)

`BM_RouteEvent_*` isolates identifier routing: look the order up and record a
new queue position, with the queue-gap gate off so nothing else happens. The
position changes on every call, so the unchanged-value early return is never
what is measured. The user-data variant is the same work with the hash probe
removed — see the README on `set_order_user_data`.

`BM_QueueFeed_GateShut` and `BM_BookFeed_GateShut` feed the queue-gap gate at
the levels it is holding back, with the gate staying shut — the common case at
a busy level. Each call has to decide that the update does not open the gate,
and mark nothing dirty. Both handlers test the gate's new state first, since
that is what fails, and reach its old state and the level's other conditions
only on the rare update that passes; that took the queue feed from 32 to 18 ns.
The book feed gained nothing measurable from the same reordering. It starts by
turning the price into a ring depth, which at the time was a 64-bit division by
`tick_size`. That is a shift and a multiply now (see `ARCHITECTURE.md`), which
took 7 to 18% off a fill.

`BM_OnFilled` fills each order a unit at a time at the price it rests at, as a
venue would, so every fill's target update lands on that order's own level.
The orders are sized so that none completes during a run.

`BM_RecordRoute_*` and `BM_RecordFill_*` are the same routing and fill for the
three ways the stacker finds its state, each behind an order manager with the
same record per order. A record fill is a whole execution report: the record
check, the handler, the record write. They have names of their own so that no
comparison ever pairs them with the thinner workloads above; see
[Cold order state](#cold-order-state) for them side by side.

`BM_EventBatchThenReconcile` is the shape the API is built around. Every event
is a fill, spread across all nine levels — an update the next reconcile
genuinely depends on — and the reconcile runs every pass over the band to
re-decide each level. With `refill_on_fill` off a fill takes the target down
with the resting quantity, so every level stays exactly at target and the
reconcile sends nothing. The state is not literally unchanged — each fill adds
to an order's filled quantity and takes one off its level's target — but the
orders are sized so that none completes and no target reaches zero during a
run, so every iteration walks the same levels and orders and reaches the same
decisions. One fill plus one reconcile costs 124 ns,
of which the reconcile is roughly 80; thirty-two fills plus one reconcile cost
1.44 µs, about 45 ns per event — the reconcile has been amortised down to a few
nanoseconds each. This is why the event handlers never send.

Book and queue updates that cannot change the next reconcile — the gate is off,
the value did not change, the level is not being held back, or the gate stays
shut after the update — record the value and do not mark the stacker dirty, so
they never cost a reconcile at all. Only an update that opens the gate does.

## Cold order state

The event benchmarks keep every slot in L1. `bench_cold` doesn't. Each
iteration streams `Arg` KiB through the cache and touches again only what stays
warm however busy the process is: the levels, the stacker's header and config.
Then it times one event on each of 63 orders in shuffled order, with an `lfence`
after each so one miss can't hide behind the next.

Every executor variant keeps the same 128-byte order record, the integrator's
80 bytes plus 48 for whatever the variant needs, and the record is cold like
everything else. A fill is a whole execution report: the order manager checks
the record (its identifier on the first line, its status on the second), the
stacker sees the fill, then the manager writes the record. So every fill row
pays for the record. A queue-position update comes from market data and reads
no record of its own. `HostedFirstLineOnly` is a manager whose check reads only
the first line.

These are medians of `ns/event` over three pinned runs of five repetitions, on a
machine busier than for the tables above.

| Benchmark | warm (`/0`) | state in L3 (`/4096`) | state in DRAM (`/65536`) |
| --- | --- | --- | --- |
| `BM_Cold_QueuePosition_Hashed` | 22.7 ns | 54.5 ns | 221 ns |
| `BM_Cold_QueuePosition_UserData` | 23.2 ns | 58.6 ns | 249 ns |
| `BM_Cold_QueuePosition_Hosted` | 19.2 ns | 31.0 ns | 133 ns |
| `BM_Cold_Fill_Hashed` | 71.9 ns | 99.8 ns | 272 ns |
| `BM_Cold_Fill_UserData` | 74.6 ns | 96.7 ns | 241 ns |
| `BM_Cold_Fill_Hosted` | 54.5 ns | 84.0 ns | 167 ns |
| `BM_Cold_Fill_HostedFirstLineOnly` | 58.5 ns | 66.7 ns | 162 ns |

With a pool, a queue-position update misses twice in a row: on the hash index,
or with user data on the record holding the slot index, then on the slot. A
hosted one misses once, on the record line that holds the stacker's state.

A fill pays the record miss in every variant. Hosted, that's nearly all of it:
the stacker's state shares the record's lines, so its loads overlap the
manager's own. With a pool the slot is a second miss, and with user data a
dependent one. `HostedFirstLineOnly` costs no more than `Hosted`. The stacker
finds the second line from the identifier alone, so its miss overlaps the
manager's first-line miss, and the manager doesn't need to have read both lines.

Hot, in the same session (medians of six runs):

| Benchmark | Hashed | UserData | Hosted |
| --- | --- | --- | --- |
| `BM_RecordRoute_*` | 11.7 ns | 10.7 ns | 10.0 ns |
| `BM_RecordFill_*` | 69.4 ns | 68.0 ns | 72.0 ns |

A hosted fill used to cost 10 to 15 ns more than a pooled one, hot. Two changes
closed most of that gap: the tick division became a multiply, and the handler now
asks the executor for the order once, then passes the answer along by value.

## Mixed workload

`bench_mixed` runs a fixed stream over the same 64 orders: book updates 50%,
queue positions 30%, fills 20%, the fills through the same order manager path.
Events come in bursts of 16, each burst ends with a reconcile, and between
bursts the process streams `Arg` KiB of other memory, untimed. It then waits a
few microseconds so that prefetches still in flight don't land on the next
burst. `BM_Mixed_*` times whole bursts, with no fences inside them, so misses in
consecutive events overlap as they do in production. `ns/event` spreads a
burst, its reconcile included, over its 16 events. `BM_Mixed_Baseline` is the
manager's record work alone. These are medians of six pinned runs.

| Benchmark | hot (`/0`) | 64 KiB between bursts | 1 MiB between bursts |
| --- | --- | --- | --- |
| `BM_Mixed_Baseline` | 5.8 ns | 13.6 ns | 28.1 ns |
| `BM_Mixed_Hashed` | 40.9 ns | 58.6 ns | 110 ns |
| `BM_Mixed_UserData` | 42.3 ns | 58.3 ns | 99.0 ns |
| `BM_Mixed_Hosted` | 44.6 ns | 58.2 ns | 103 ns |

Throughput barely separates the three. Hot, hosting is about 3 ns an event
slower, in five runs of six. Under load the spread between runs is as large as
the spread between variants.

`BM_MixedLatency_*` times each event on its own between fenced timestamps and
reports percentiles net of the timer, `p50 / p99` in ns (medians of three
runs). The timestamp counter on this CPU moves in 10 ns steps, so read these
to that grain.

| | fill `/0` | fill `/64` | fill `/1024` | queue pos. `/0` | queue pos. `/64` | queue pos. `/1024` |
| --- | --- | --- | --- | --- | --- | --- |
| Baseline | 20 / 61 | 61 / 210 | 152 / 548 | 10 / 20 | 10 / 20 | 10 / 41 |
| Hashed | 90 / 152 | 123 / 268 | 191 / 727 | 30 / 70 | 61 / 142 | 90 / 519 |
| UserData | 70 / 132 | 109 / 239 | 181 / 577 | 30 / 61 | 61 / 132 | 90 / 470 |
| Hosted | 90 / 142 | 100 / 305 | 162 / 591 | 20 / 51 | 41 / 90 | 61 / 383 |

The market-data side is where hosting clearly helps: under load a queue-position
update is a third faster at the median and a fifth faster at p99. Fills land
within noise of the pool, since their latency is mostly the record miss the
baseline already pays.

## Prefetching ahead

The `*Prefetch` variants of `bench_cold` and `bench_mixed` do what a caller
draining a queue of events would: before handling an event, call
`stacker::prefetch` for the one the second argument ahead of it, and for a
report also fetch both lines of the order manager's record. Each cell is the
change in `ns/event` at 1, 2, 4 and 8 events ahead against the same benchmark
without prefetch, so negative means faster. They come from a quieter session
than the tables above, so the baselines are left out rather than set beside
those. Each value uses the best of three pinned runs' medians over three
repetitions, since some benchmarks sit at one of two levels per process and the
median of three runs doesn't remove that.

| `bench_cold` | warm | L3 | DRAM |
| --- | --- | --- | --- |
| queue position, hashed | +1 / +1 / 0 / +1 | −7 / −9 / −10 / −7 | −43 / −59 / −55 / −48 |
| queue position, user data | 0 / +1 / 0 / 0 | +1 / +4 / +15 / +5 | −6 / −7 / −11 / +15 |
| queue position, hosted | +2 / +3 / +3 / +2 | −7 / −9 / −9 / −8 | −43 / −60 / −73 / −77 |
| fill, hashed | +1 / +6 / 0 / +6 | −8 / −7 / −10 / −7 | −60 / −72 / −64 / −63 |
| fill, user data | +5 / +4 / +13 / +2 | −15 / −13 / −9 / −18 | −69 / −79 / −77 / −90 |
| fill, hosted | +2 / +4 / +1 / +3 | −9 / +17 / −4 / −6 | −37 / −53 / −63 / −63 |

One event at a time from DRAM, prefetching cuts a hosted queue-position event
by about two thirds and a hosted fill by half. Four and eight ahead are within
each other's spread, and a separate run at 16 was no better. The stacker finds
its own state from the identifier, so the coming events' misses run under this
one. With the hash it reaches only the index entry, and with user data nothing,
since the slot index is itself in the record. Pool fills gain from the caller's
own record prefetch. A fill that finishes an order still misses on its
`link_entry`, which no prefetch can reach. The warm and L3 fill cells swing by
10 ns or more between runs, so read the trend from the DRAM column.

| `bench_mixed` | hot | 64 KiB | 1 MiB |
| --- | --- | --- | --- |
| hashed | +5 / +3 / +5 / +7 | +1 / +1 / +4 / −1 | −3 / 0 / −2 / −1 |
| user data | +5 / +6 / +6 / +7 | +4 / +4 / +5 / +4 | −1 / +1 / +4 / +8 |
| hosted | +4 / +4 / +5 / +6 | +3 / +4 / +6 / +9 | +1 / +8 / +7 / +10 |

In unfenced bursts the processor already overlaps much of each miss, so the
prefetches are extra work: hot, they cost 3 to 7 ns an event at every distance,
and here they never paid back, even with 1 MiB of other work between bursts.
An earlier, busier session saw them gain up to 25 ns an event at 1 MiB with the
hash, but not with user data. Neither session found a case for them inside a
burst, so use them only where the events themselves find their orders cold.

## What resizing on reprice is worth

The reprice pass sizes a moved order to what its destination wants rather than
capping it at what the order already held, which removes the separate order that
would otherwise be needed to top the destination up. Both variants built from
the same source and run back to back, five repetitions each, medians.

These were measured at the initial implementation (`9643a24`), with the
benchmark harness of that time (before the state sink described under [Method](#method)), on a
different session from the tables above. Read the relative column only.

| Benchmark | capped at order size | resized to destination | |
| --- | --- | --- | --- |
| `BM_WalkOneTick/1` | 171 ns | 152 ns | −11% |
| `BM_WalkOneTick/4` | 197 ns | 169 ns | −14% |
| `BM_WalkOneTick/8` | 225 ns | 199 ns | −12% |
| `BM_WalkOneTick/16` | 291 ns | 258 ns | −11% |
| `BM_JumpWholeStack/1` | 449 ns | 346 ns | −23% |
| `BM_JumpWholeStack/4` | 898 ns | 592 ns | −34% |
| `BM_JumpWholeStack/8` | 1493 ns | 912 ns | −39% |
| `BM_JumpWholeStack/16` | 2698 ns | 1570 ns | −42% |
| `BM_WalkWithSlicing/40` | 192 ns | 167 ns | −13% |
| `BM_WalkWithSlicing/10` | 339 ns | 333 ns | — |
| `BM_WalkWithSlicing/5` | 639 ns | 638 ns | — |

The gain grows with ladder depth on `JumpWholeStack` because more of the rebuild
becomes order reuse instead of cancel-and-place.

It disappears under heavy slicing, and that is expected rather than
disappointing: with `max_order_qty` at 10 or 5, growth is capped almost
immediately, so a top-up order is needed either way. Resizing on reprice buys
nothing when the configuration already forbids large orders.

## What costs what

- **Level work** is a contiguous scan of the live band. Bounded by the ladder
  plus slack plus recent price travel — typically well under thirty entries, and
  never more than `level_capacity`, since a ladder that does not fit in the ring
  is rejected by `validate` and clamped by the stacker.
- **Order work** is index-linked list traversal within a level. No pointer
  chasing between allocations; the whole slot pool is one array.
- **Accounting** is `detach`/`attach` around each mutation: at most three level
  counters touched, on cache lines the pass is already reading. Finding a
  level's depth is a shift and a multiply.
- **Routing** is one hash probe, or one indexed load with the user-data hook.
  Hosted, it's one call to `hosted()` per event, and the order's state is on a
  line the order manager reads anyway.

Nothing allocates after construction, and there are no locks, atomics or virtual
calls on any path.
