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
    std::printf("timer resolution: %.1f ns per tick\n", tick_ns);
    bench::report("all messages", all, tick_ns);
    bench::report("limit (add, may match)", limit, tick_ns);
    bench::report("market", market, tick_ns);
    bench::report("cancel", cancel, tick_ns);
}
