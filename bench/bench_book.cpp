// Single-thread matching-engine benchmark: throughput over the whole flow,
// then the latency of each operation timed individually.

#include "common.h"

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::stoull(argv[1]) : 10'000'000;
    const ob::Price lo = 0, hi = 1 << 16;
    bench::prefer_performance_core();
    const double tick_ns = bench::ns_per_tick();
    std::printf("generating %zu messages...\n", n);
    auto flow = bench::make_flow(n, 42, lo, hi);

    // Throughput: no per-op timing.
    {
        ob::OrderBook book(lo, hi, 1 << 22);
        bench::Counts c;
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& m : flow) bench::apply(book, m, c);
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("throughput: %.1f M msgs/s (%.1f ns/msg); %llu trades, %llu cancels, %llu rejects, %u resting at end\n",
                    static_cast<double>(n) / s / 1e6, s * 1e9 / static_cast<double>(n), (unsigned long long)c.trades,
                    (unsigned long long)c.cancels, (unsigned long long)c.rejects, book.resting_orders());
    }

    // Latency per message, by type. Timer resolution is one tick.
    ob::OrderBook book(lo, hi, 1 << 22);
    bench::Counts c;
    std::vector<std::uint64_t> all, limit, market, cancel;
    all.reserve(n);
    for (const auto& m : flow) {
        std::uint64_t a = bench::ticks();
        bench::apply(book, m, c);
        std::uint64_t d = bench::ticks() - a;
        all.push_back(d);
        (m.op == bench::Op::Limit ? limit : m.op == bench::Op::Market ? market : cancel).push_back(d);
    }
    // Cost of reading the timer itself, from back-to-back calls.
    {
        const int reps = 10'000'000;
        std::uint64_t a = bench::ticks(), sink = 0;
        for (int i = 0; i < reps; ++i) sink += bench::ticks();
        std::uint64_t d = bench::ticks() - a;
        std::printf("timer resolution: %.1f ns per tick; one timer read costs %.1f ns (checksum %llu)\n", tick_ns,
                    static_cast<double>(d) * tick_ns / reps, (unsigned long long)(sink & 1));
    }
    bench::report("all messages", all, tick_ns);
    bench::report("limit (add, may match)", limit, tick_ns);
    bench::report("market", market, tick_ns);
    bench::report("cancel", cancel, tick_ns);

    // Single messages are close to the timer's resolution, so also time blocks
    // of 64 consecutive messages and report the mean per message in each block.
    ob::OrderBook book2(lo, hi, 1 << 22);
    std::vector<std::uint64_t> blocks;
    constexpr std::size_t kBlock = 64;
    for (std::size_t i = 0; i + kBlock <= flow.size(); i += kBlock) {
        std::uint64_t a = bench::ticks();
        for (std::size_t j = i; j < i + kBlock; ++j) bench::apply(book2, flow[j], c);
        blocks.push_back(bench::ticks() - a);
    }
    bench::report("64-message blocks, ns per message", blocks, tick_ns / kBlock);
}
