// Pipeline: a gateway thread sends orders at a fixed rate into a ring, the
// matching thread applies them and pushes a result into a second ring, and a
// consumer records end-to-end latency. The consumer is either its own thread
// (3 threads) or the gateway itself, polling for results between sends (2
// threads, which fits machines with only two performance cores).
//
// Latency is measured from each order's scheduled send time, not from when
// the gateway actually got to it, so a stall anywhere in the pipeline shows up
// in the numbers instead of being hidden (no coordinated omission).

#include <atomic>
#include <thread>

#include "common.h"
#include "ob/spsc_ring.h"

struct In {
    bench::Msg m;
    std::uint64_t t0;
};
struct Out {
    std::uint64_t t0;
    std::uint32_t trades;
};

static ob::SpscRing<In, 1 << 16> in_ring;
static ob::SpscRing<Out, 1 << 16> out_ring;

static void run(const std::vector<bench::Msg>& flow, double rate, double tick_ns, ob::Price lo, ob::Price hi,
                bool own_consumer) {
    const std::size_t n = flow.size();
    std::vector<std::uint64_t> lat(n);
    ob::OrderBook book(lo, hi, 1 << 22);

    std::thread engine([&] {
        bench::prefer_performance_core();
        bench::Counts c;
        In in;
        for (std::size_t done = 0; done < n;) {
            if (!in_ring.try_pop(in)) continue;
            std::uint64_t before = c.trades;
            bench::apply(book, in.m, c);
            Out o{in.t0, static_cast<std::uint32_t>(c.trades - before)};
            while (!out_ring.try_push(o)) {
            }
            ++done;
        }
    });
    std::size_t received = 0;
    auto drain = [&] {
        Out o;
        while (out_ring.try_pop(o)) lat[received++] = bench::ticks() - o.t0;
    };
    std::thread sink;
    if (own_consumer) {
        sink = std::thread([&] {
            bench::prefer_performance_core();
            while (received < n) drain();
        });
    }
    auto wait = [&] {
        if (!own_consumer) drain();
    };

    bench::prefer_performance_core();
    const double interval = rate > 0 ? 1e9 / rate / tick_ns : 0;  // ticks between sends
    std::uint64_t start = bench::ticks() + 1000;
    while (bench::ticks() < start) {
    }
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t due = start + static_cast<std::uint64_t>(static_cast<double>(i) * interval);
        while (bench::ticks() < due) wait();
        In in{flow[i], rate > 0 ? due : bench::ticks()};
        while (!in_ring.try_push(in)) wait();
    }
    if (own_consumer) sink.join();
    else
        while (received < n) drain();
    engine.join();
    double secs = static_cast<double>(bench::ticks() - start) * tick_ns / 1e9;
    char label[96];
    const int threads = own_consumer ? 3 : 2;
    if (rate > 0) std::snprintf(label, sizeof label, "%d thr, %.0fK msgs/s offered", threads, rate / 1e3);
    else
        std::snprintf(label, sizeof label, "%d thr, max (%.1fM msgs/s)", threads, static_cast<double>(n) / secs / 1e6);
    // Drop the first 1% as warm-up (page faults on first touch of the pool).
    std::vector<std::uint64_t> steady(lat.begin() + static_cast<long>(n / 100), lat.end());
    bench::report(label, steady, tick_ns);
}

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::stoull(argv[1]) : 5'000'000;
    const ob::Price lo = 0, hi = 1 << 16;
    const double tick_ns = bench::ns_per_tick();
    auto flow = bench::make_flow(n, 7, lo, hi);
    std::printf("end-to-end latency, gateway -> ring -> matching engine -> ring -> consumer (timer tick %.1f ns)\n",
                tick_ns);
    for (bool own_consumer : {false, true}) {
        for (double rate : {100e3, 1e6, 5e6}) run(flow, rate, tick_ns, lo, hi, own_consumer);
        run(flow, 0, tick_ns, lo, hi, own_consumer);
    }
}
