# order-book

A price-time priority limit order book and matching engine in C++20, header-only, with a lock-free single-producer single-consumer (SPSC) ring buffer for handing orders between threads. It uses only the standard library, and a test checks that the order path makes no heap allocation.

## Run it

```sh
make test                              # GoogleTest suite: unit, differential, no-allocation and ring tests
make sanitize                          # the same tests under AddressSanitizer + UBSan, then ThreadSanitizer
make replay                            # replay a recorded NASDAQ ITCH feed (downloads 849 MB once), gate on p99
make bench                             # engine benchmark, then the pipeline benchmark with lock-free rings
./build/bench_pipeline 5000000 mutex   # the pipeline with mutex-guarded queues instead, for comparison
python3 scripts/summarize_pipeline.py  # per-configuration summary of the October runs
```

The Makefile builds with `-std=c++20 -O3 -march=native` and needs GoogleTest (`brew install googletest`, or `libgtest-dev` on Ubuntu). It builds warning-free with `-Werror` under Apple clang 21, GCC 13 and clang 18.

## Results

Measured on 2026-10-20 on an Apple M6 Mac mini running macOS 27 with Apple clang 21. `sysctl` reports 12 cores in three tiers: 2 of the fastest kind (named "Super"), 4 performance and 6 efficiency. The machine was running other work at the same time, with a load average of about 5. Every run is saved in `results/`, and `results/pipeline_summary.txt` is the output of the summary script.

The order flow is synthetic: 50% limit orders priced around a drifting mid (about one in eight cross the spread), 40% cancels of orders still resting, and 10% small market orders. Prices span 65,536 ticks, and orders priced outside the band are clamped to its edge.

### Matching engine, one thread, 10 million messages

| Measurement | Result |
|---|---|
| Throughput, untimed loop over pre-generated messages | 36.0 million messages/s, 27.8 ns per message |
| Latency per message, timed one at a time | p50 42 ns, p99 167 ns, p99.9 292 ns, p99.99 583 ns |
| Mean per message in each block of 64 messages | p50 23 ns, p99 41 ns, p99.9 176 ns, p99.99 363 ns, max 432 ns |

The macOS timer (`mach_absolute_time`) ticks every 41.7 ns, and one read of it costs 3.8 ns. A single message takes less than a tick on average, so the one-at-a-time percentiles are mostly timer quantization. The 64-message blocks give a finer picture, but a block mean hides how the time is split within the block.

### Pipeline: gateway thread to matching engine to consumer

Latency here is end to end, from the time each order was scheduled to be sent (evenly spaced at the offered rate) to the time the consumer reads the engine's result. With 3 threads the consumer is its own thread. With 2 threads the gateway is also the consumer, polling for results between sends, so its polling time is part of the latency. The table gives the p99 of each of 6 runs, in microseconds, with lock-free rings between the threads.

| Threads | Offered rate | p50 | p99, each run | p99.9 range |
|---|---|---|---|---|
| 2 | 100K/s | 0.25 to 0.29 | 3.38, 0.92, 0.96, 0.92, 5.46, 0.96 | 7.6 to 134 |
| 2 | 1M/s | 0.25 | 0.62, 0.54, 0.88, 0.54, 5.54, 0.58 | 6.0 to 38 |
| 2 | 5M/s | 0.25 | 0.83, 2.92, 1.83, 0.88, 0.71, 0.71 | 6.5 to 44 |
| 3 | 100K/s | 0.29 | 0.92, 1.79, 0.92, 5.17, 1.83, 4.62 | 8.2 to 162 |
| 3 | 1M/s | 0.25 to 0.29 | 1.12, 0.58, 1.21, 12, 0.58, 1.83 | 6.2 to 78 |
| 3 | 5M/s | 0.25 | 1.71, 0.79, 0.88, 1238, 1.25, 4.58 | 7.0 to 3,213 |

In these October runs p99 was under 5 µs in 31 of the 36 measurements. The five misses were 5.17, 5.46, 5.54 and 12 µs, and one 3-thread run at 5M/s that stalled badly enough to push its p99 to 1.2 ms. Past p99 the tail is long: p99.9 is 6 to 162 µs in most runs. The likely cause is the operating system. Every pipeline thread spins, macOS has no way to pin a thread to a core, only two of the twelve cores are of the fastest kind, and the machine was busy. The threads ask for the highest scheduling class (`QOS_CLASS_USER_INTERACTIVE`), which steers them toward the faster cores but does not reserve one. The p50 stayed at 0.25 to 0.29 µs in every run while p99 ranged from 0.54 µs to 1.2 ms.

The p99 on macOS depends heavily on what else the machine is running. Eight more runs of the same program on 2026-12-23, with virtual machines and other jobs active (load average 4 to 9), kept the p50 at 0.25 to 0.38 µs in 47 of 48 measurements, but p99 was under 5 µs in only 4 of the 48 and over 1 ms in 20. In the four runs that also recorded system counters, the scheduler interrupted the threads 383,000 to 638,000 times in about two minutes. The one checked for paging had 5 page faults, so memory was not the cause there. The October runs did not record those counters, so I cannot show that the difference between the two days is scheduling alone. Replacing the scheduling class with fixed-priority threads (`SCHED_RR`), alternated with the original over three runs, did not help: p99 was under 5 µs in 2 of 18 measurements. All of these runs are in `results/rerun-2026-12-23/`. Pinning the threads on Linux is what kept the tail short (see Linux below).

At saturation, the gateway sends as fast as the ring accepts: 15.1 to 22.7 million messages/s with 2 threads, 11.0 to 12.4 million with 3. The latencies at saturation are queueing time and are left out of the table.

### Lock-free ring compared with a mutex

The baseline wraps the same ring in a `std::mutex`, locked on every push and pop, with the same spinning threads. Because the consumer polls in a loop, it takes the lock millions of times a second even when the queue is empty, so the producer contends for the lock at every rate. That is what this baseline measures: a polled locked queue, the design the lock-free ring replaces. A queue that blocks on a condition variable would contend less but pay for a thread wakeup on each message. It ran 3 times, against 6 for the lock-free rings, to save machine time.

| Threads | Offered rate | Lock-free p99 (6 runs) | Mutex p99 (3 runs) |
|---|---|---|---|
| 2 | 100K/s | 0.92 to 5.46 µs | 49 to 57 µs |
| 2 | 1M/s | 0.54 to 5.54 µs | 0.84 to 1.02 ms |
| 2 | 5M/s | 0.71 to 2.92 µs | cannot keep up, the queue grows |
| 3 | 100K/s | 0.92 to 5.17 µs | 83 to 84 µs |
| 3 | 1M/s | 0.58 to 12 µs | 2.8 to 3.1 ms |
| 3 | 5M/s | 0.79 µs to 1.2 ms | cannot keep up, the queue grows |

With the mutex, saturation throughput drops to 4.2 to 4.4 million messages/s with 2 threads and 0.2 million with 3, where three spinning threads fight over two locks.

### Replay of a recorded NASDAQ feed

`scripts/fetch_itch.sh` downloads NASDAQ's public ITCH 5.0 sample file for its PSX exchange on 2018-12-28 (848,675,534 bytes compressed, 63,002,689 messages, from emi.nasdaq.com/ITCH). `tools/itch_extract.cpp` pulls out one symbol's order events. For SPY, the most active symbol in the file, that is 1,405,768 adds, executions, partial cancels, deletes and replaces. The feed file is not in the repository, and the download page states no license terms.

`bench/bench_replay.cpp` replays those events through the book and checks it stays consistent with the exchange. Every execution, cancel and replace must find its order (0 unknown references), and no add may cross the book, since the exchange already matched it (0 crossing adds). The book must also be empty at the close. All three hold. Per message on the Mac, p99 is 83 to 125 ns (two or three timer ticks), and in 64-message blocks p99 is 20 to 37 ns per message, over five runs on 2026-12-23 (`results/rerun-2026-12-23/replay.txt`). The book holds at most 117 resting orders for SPY on this venue, so the replay is a small book.

### Linux

The same benchmarks ran in a Linux VM on the same Mac (Ubuntu kernel 6.8 under colima, 6 virtual CPUs, GCC 13), where the pipeline threads can be pinned to cores (`pthread_setaffinity_np`). Output is in `results/linux/`.

| Measurement | Result |
|---|---|
| Engine throughput, one thread | 28.7 million messages/s |
| Engine, 64-message blocks | p50 28 ns, p99 54 ns, p99.99 2.1 µs per message |
| Pipeline p99, 3 pinned threads, 100K to 5M messages/s, 3 runs each | 0.60 to 1.35 µs in all 9 measurements |
| Pipeline p99, 2 threads, same rates | under 5 µs in 7 of 9; the misses were 5.58 µs and 100 µs |
| Mutex baseline p99, 2 threads | 2.8 to 9.8 ms |

With pinned threads the pipeline's p99 stayed between 0.60 and 1.35 µs in every 3-thread run, which fits the explanation above that the macOS tail comes from scheduling. The VM still shares the host's cores, so this is not an isolated-core measurement. The mutex baseline fares much worse in the VM than on macOS. With 3 threads it nearly livelocks, most likely because two spinning threads keep retaking the lock and starve the third, though I have not traced it. The gap there therefore reflects how poor a polled mutex is, more than how good the ring is.

## Continuous integration

`.github/workflows/ci.yml` builds and runs the GoogleTest suite with GCC and with clang (`-Werror`), runs it under both sanitizers, then runs `scripts/latency_gate.sh`. The gate builds the replay benchmark from the base commit and from the change, replays the feed with each on the same runner, and fails the job if the change's p99 (median over 7 replays, in 64-message blocks) is more than 1.5 times the base's. Comparing against the base commit on the same machine avoids storing a baseline from different hardware. On unchanged code the ratio stayed between 0.74 and 1.13 over five runs on the Mac. A deliberately slowed engine, 20 ns added to each add, failed the gate at 1.97 times on the Mac (both in `results/rerun-2026-12-23/latency_gate.txt`) and 3.23 times on Linux.

It runs on every push to main and every pull request. On GitHub's runner on 2026-10-23 the gate measured 48.7 ns per message at block p99 against 46.8 ns for the base commit (1.04x, limit 1.5x; [run](https://github.com/wguo7/order-book/actions/runs/39911480095)). An Ubuntu 24.04 container run of the same steps is in `results/linux/ci_rehearsal.txt`.

## Design

Prices are integer ticks in a fixed band set at construction. Each tick has a level holding a FIFO queue of resting orders, an intrusive doubly linked list of pool indexes. Orders live in a pool allocated once up front. Each node is exactly 64 bytes and 64-byte aligned (a `static_assert` checks the size), so one order never straddles a cache line, whether lines are 64 bytes (most x86 chips) or 128 (Apple silicon).

Adding an order to a level, cancelling it, and each fill are O(1). One step is not constant: when a fill or cancel empties the best level, the engine finds the next best price by scanning a bitmap with one bit per level, a 64-bit word at a time with count-leading-zeros or count-trailing-zeros. Its worst case is linear in the number of words, 1,024 per side for a 65,536-tick band. A two-level bitmap would bound it. The benchmarks keep the book dense near the mid, so they do not exercise long scans across a sparse book.

Order ids map to pool slots through an open-addressing hash table with linear probing, sized at construction to at least twice the pool, so it is never more than half full and never grows. Deletion shifts later entries back into the gap instead of leaving tombstones. The benchmarks use a pool of 4,194,304 orders and rings of 65,536 slots.

Trades, cancels and rejects go to a sink object passed as a template parameter, so the hot path has no virtual calls. Rejects cover a duplicate id, a price outside the band, a zero quantity, a full pool, and cancelling an unknown id.

The SPSC ring (`include/ob/spsc_ring.h`) has a power-of-two capacity. The producer writes only the tail index and the consumer only the head index, each published with a release store and read with an acquire load. Each side caches the other's index and rereads it only when the ring looks full or empty, so most operations touch no cache line the other core is writing. The indexes are padded to 128 bytes on Apple silicon and 64 bytes elsewhere.

## Testing

The differential test runs 20 seeds of 200,000 random operations (adds, cancels, partial reductions and market orders) against a reference book built from `std::map` and `std::deque`. After every operation it compares each trade (maker, taker, price, quantity) and the best bid and ask. Every 1,000 operations it compares both sides of the book order by order. Prices cluster in a narrow band so that orders cross often. In total that is 4 million operations and about 2.4 million trades compared.

The no-allocation test replaces global `operator new` with a counting version and runs 1 million random adds, cancels, reductions and market orders on a constructed book. It requires the count to stay at zero. The ring tests push 5 million sequence numbers from one thread and check that the other thread receives them in order, and check the full and empty cases. The suite is GoogleTest, 29 tests in all, counting each differential seed as one. All pass under AddressSanitizer with UBSan and under ThreadSanitizer, except the allocation count, which is skipped there because the sanitizers bring their own allocator.

## Benchmark method

`bench/bench_book.cpp` runs the flow once untimed for throughput, then times each message on its own, then times blocks of 64.

`bench/bench_pipeline.cpp` has a gateway thread send each order at its scheduled time into a ring. The engine thread matches it and pushes a result into a second ring, and a consumer records the latency. The consumer is either a third thread or the gateway itself, polling for results while it waits for the next send time. Latency is measured from the scheduled send time rather than the actual one, so a stall delays every message queued behind it and shows up in the percentiles, to avoid coordinated omission. The first 1% of messages in each run is dropped as warm-up.

## Limits

One instrument per book, integer prices in a fixed band, and only limit and immediate-or-cancel market orders. There is no order modify, no persistence and no network gateway. The pipeline benchmark measures hand-off between threads in one process, not tick-to-trade over a network.
