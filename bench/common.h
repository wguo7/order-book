#pragma once
// Shared benchmark pieces: a cycle-counter clock, a workload generator, and
// percentile reporting.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread/qos.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#include "ob/order_book.h"

namespace bench {

// On macOS, mach_absolute_time: on Apple silicon it ticks at 24 MHz (41.7 ns
// per tick), so single-operation timings are quantized to that. (Reading the
// cntvct_el0 register directly was tried and gave non-monotonic, wrongly
// scaled values on this machine.) Elsewhere, steady_clock.
#if defined(__APPLE__)
inline std::uint64_t ticks() { return mach_absolute_time(); }
inline double ns_per_tick() {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
}
#else
inline std::uint64_t ticks() {
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}
inline double ns_per_tick() { return 1.0; }
#endif

// On Linux, pin this thread to one CPU. macOS has no affinity API, so there
// the thread only asks for the highest scheduling class, which steers it
// toward the fastest cores.
inline void prefer_performance_core([[maybe_unused]] int linux_cpu = -1) {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
    if (linux_cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(linux_cpu, &set);
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    }
#endif
}

enum class Op : std::uint8_t { Limit, Market, Cancel };

struct Msg {
    Op op;
    ob::Side side;
    ob::Price price;
    ob::Qty qty;
    ob::OrderId id;
};

// A synthetic order flow: limit orders priced around a slowly drifting mid
// (about 1 in 8 cross the spread), cancels of random resting orders, and small
// market orders. Cancel targets are orders still resting in a shadow book that
// replays the same flow, so every cancel hits a live order.
inline std::vector<Msg> make_flow(std::size_t n, std::uint64_t seed, ob::Price lo, ob::Price hi) {
    std::mt19937_64 rng(seed);
    ob::OrderBook shadow(lo, hi, 1 << 22);
    struct Null {
        void on_trade(const ob::Trade&) {}
        void on_cancel(ob::OrderId, ob::Qty) {}
        void on_reject(ob::OrderId, ob::Reject) {}
    } sink;
    std::vector<Msg> out;
    out.reserve(n);
    std::vector<ob::OrderId> live;
    ob::OrderId next = 1;
    double mid = static_cast<double>(lo + hi) / 2;
    std::normal_distribution<double> offset(0.0, 6.0);
    while (out.size() < n) {
        mid += (rng() % 3 == 0 ? 0.05 : 0.0) * ((rng() & 1) ? 1 : -1);
        unsigned r = static_cast<unsigned>(rng() % 100);
        if (r < 50 || live.empty()) {
            Msg m{Op::Limit, (rng() & 1) ? ob::Side::Buy : ob::Side::Sell, 0, 1 + static_cast<ob::Qty>(rng() % 100), next++};
            // Passive by default: bids below mid, asks above; offset can cross.
            double off = std::abs(offset(rng)) * ((rng() % 8 == 0) ? -1 : 1);
            double px = m.side == ob::Side::Buy ? mid - 1 - off : mid + 1 + off;
            m.price = std::clamp(static_cast<ob::Price>(px), lo, hi);
            if (shadow.add_limit(m.id, m.side, m.price, m.qty, sink) > 0) live.push_back(m.id);
            out.push_back(m);
        } else if (r < 90) {
            std::size_t k = rng() % live.size();
            Msg m{Op::Cancel, ob::Side::Buy, 0, 0, live[k]};
            live[k] = live.back();
            live.pop_back();
            // Orders filled since they rested are dropped from `live` here.
            if (shadow.cancel(m.id, sink)) out.push_back(m);
        } else {
            Msg m{Op::Market, (rng() & 1) ? ob::Side::Buy : ob::Side::Sell, 0, 1 + static_cast<ob::Qty>(rng() % 50), next++};
            shadow.add_market(m.id, m.side, m.qty, sink);
            out.push_back(m);
        }
    }
    return out;
}

struct Counts {
    std::uint64_t trades = 0, cancels = 0, rejects = 0;
    void on_trade(const ob::Trade&) { ++trades; }
    void on_cancel(ob::OrderId, ob::Qty) { ++cancels; }
    void on_reject(ob::OrderId, ob::Reject) { ++rejects; }
};

template <typename Sink>
inline void apply(ob::OrderBook& b, const Msg& m, Sink& s) {
    switch (m.op) {
        case Op::Limit: b.add_limit(m.id, m.side, m.price, m.qty, s); break;
        case Op::Market: b.add_market(m.id, m.side, m.qty, s); break;
        case Op::Cancel: b.cancel(m.id, s); break;
    }
}

// Prints percentiles of samples given in timer ticks; returns them in ns.
inline std::vector<double> report(const char* label, std::vector<std::uint64_t>& t, double tick_ns) {
    std::sort(t.begin(), t.end());
    auto at = [&](double q) { return static_cast<double>(t[static_cast<std::size_t>(q * static_cast<double>(t.size() - 1))]) * tick_ns; };
    std::vector<double> p = {at(0.5), at(0.9), at(0.99), at(0.999), at(0.9999), static_cast<double>(t.back()) * tick_ns};
    std::printf("%-34s n=%zu  p50 %.0f ns  p90 %.0f  p99 %.0f  p99.9 %.0f  p99.99 %.0f  max %.0f ns\n", label, t.size(), p[0],
                p[1], p[2], p[3], p[4], p[5]);
    return p;
}

}  // namespace bench
