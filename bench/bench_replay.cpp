// Replays one symbol's order events from a recorded NASDAQ ITCH 5.0 feed
// through the book, checks the book stays consistent with the feed, and
// reports per-message latency. With --baseline it fails (exit 1) when the p99
// of 64-message blocks regresses by more than --max-ratio against the stored
// numbers, so a CI job can gate on it.
//
// Each run replays the feed --repeat times (default 7) and gates on the median
// p99 across those replays, since one replay's p99 moves by tens of percent
// on a shared machine.
//
//   ./build/bench_replay data/replay.bin [--baseline FILE] [--max-ratio 1.5] [--write-baseline FILE] [--repeat 7]

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <string>

#include "common.h"
#include "replay.h"

struct Sink {
    std::uint64_t trades = 0;
    void on_trade(const ob::Trade&) { ++trades; }
    void on_cancel(ob::OrderId, ob::Qty) {}
    void on_reject(ob::OrderId, ob::Reject) {}
};

// Prints a log2 histogram of the samples, in ns.
static void histogram(const std::vector<std::uint64_t>& t, double tick_ns) {
    std::map<int, std::size_t> bins;
    for (std::uint64_t x : t) {
        const double ns = static_cast<double>(x) * tick_ns;
        bins[ns < 1 ? 0 : 1 + static_cast<int>(std::log2(ns))]++;
    }
    for (auto [b, c] : bins)
        std::printf("  %7.0f ns and up: %9zu  %6.3f%%\n", b == 0 ? 0.0 : std::exp2(b - 1), c,
                    100.0 * static_cast<double>(c) / static_cast<double>(t.size()));
}

static std::map<std::string, double> read_kv(const char* path) {
    std::map<std::string, double> kv;
    std::ifstream in(path);
    std::string k;
    double v;
    while (in >> k >> v) kv[k] = v;
    return kv;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: bench_replay FILE [--baseline FILE] [--max-ratio R] [--write-baseline FILE]\n");
        return 2;
    }
    const char *baseline = nullptr, *write_baseline = nullptr;
    double max_ratio = 1.5;
    int repeat = 7;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--baseline")) baseline = argv[i + 1];
        else if (!std::strcmp(argv[i], "--max-ratio")) max_ratio = std::stod(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--write-baseline")) write_baseline = argv[i + 1];
        else if (!std::strcmp(argv[i], "--repeat")) repeat = std::max(1, std::stoi(argv[i + 1]));
    }
    const auto recs = replay::load(argv[1]);
    if (recs.empty()) {
        std::fprintf(stderr, "no records in %s\n", argv[1]);
        return 2;
    }

    // Price band and tick size from the feed: whole cents when every price is
    // a whole number of cents, otherwise ITCH's 1/10000 dollar.
    std::uint32_t lo = std::numeric_limits<std::uint32_t>::max(), hi = 0;
    bool cents = true;
    std::size_t adds = 0;
    for (const auto& r : recs)
        if (r.op == replay::Op::Add || r.op == replay::Op::Replace) {
            lo = std::min(lo, r.price), hi = std::max(hi, r.price);
            cents &= r.price % 100 == 0;
            ++adds;
        }
    const std::uint32_t unit = cents ? 100 : 1;
    const ob::Price plo = lo / unit, phi = hi / unit;
    std::printf("%zu events, %zu adds/replaces; prices $%.4f to $%.4f in %s ticks (%lld levels)\n", recs.size(), adds,
                lo / 1e4, hi / 1e4, cents ? "1-cent" : "1/100-cent", static_cast<long long>(phi - plo + 1));

    const double tick_ns = bench::ns_per_tick();
    bench::prefer_performance_core(1);
    std::vector<std::uint64_t> lat, blocks;
    lat.reserve(recs.size());
    std::uint64_t unknown = 0, crossed = 0, max_resting = 0, at_close = 0;
    Sink sink;
    std::vector<double> p99_msg, p99_blk;
    for (int pass = 0; pass < 2 * repeat; ++pass) {  // pass 0: per-message timing; pass 1: 64-message blocks
        ob::OrderBook book(plo, phi, static_cast<std::uint32_t>(std::min<std::size_t>(adds + 1, 1u << 24)));
        auto apply = [&](const replay::Rec& r) {
            switch (r.op) {
                case replay::Op::Add: {
#ifdef REPLAY_SLOWDOWN_NS
                    // Test hook: a deliberately slower engine, to check the gate fails.
                    for (std::uint64_t t0 = bench::ticks(); (bench::ticks() - t0) * tick_ns < REPLAY_SLOWDOWN_NS;) {
                    }
#endif
                    const ob::Side s = r.buy ? ob::Side::Buy : ob::Side::Sell;
                    // A feed add has already been through the exchange's
                    // matching, so it must rest in full here.
                    if (book.add_limit(r.id, s, r.price / unit, r.qty, sink) != r.qty) ++crossed;
                    break;
                }
                case replay::Op::Reduce:
                    if (!book.reduce(r.id, r.qty)) ++unknown;
                    break;
                case replay::Op::Delete:
                    if (!book.reduce(r.id, std::numeric_limits<ob::Qty>::max())) ++unknown;
                    break;
                case replay::Op::Replace: {
                    if (!book.reduce(r.id, std::numeric_limits<ob::Qty>::max())) ++unknown;
                    const ob::Side s = r.buy ? ob::Side::Buy : ob::Side::Sell;
                    if (book.add_limit(r.new_id, s, r.price / unit, r.qty, sink) != r.qty) ++crossed;
                    break;
                }
            }
        };
        if (pass % 2 == 0) {
            lat.clear();
            for (const auto& r : recs) {
                const std::uint64_t a = bench::ticks();
                apply(r);
                lat.push_back(bench::ticks() - a);
                max_resting = std::max<std::uint64_t>(max_resting, book.resting_orders());
            }
            at_close = book.resting_orders();
            std::vector<std::uint64_t> tmp = lat;
            std::nth_element(tmp.begin(), tmp.begin() + static_cast<long>(tmp.size() * 99 / 100), tmp.end());
            p99_msg.push_back(static_cast<double>(tmp[tmp.size() * 99 / 100]) * tick_ns);
        } else {
            blocks.clear();
            for (std::size_t i = 0; i + 64 <= recs.size(); i += 64) {
                const std::uint64_t a = bench::ticks();
                for (std::size_t j = i; j < i + 64; ++j) apply(recs[j]);
                blocks.push_back(bench::ticks() - a);
            }
            std::vector<std::uint64_t> tmp = blocks;
            std::nth_element(tmp.begin(), tmp.begin() + static_cast<long>(tmp.size() * 99 / 100), tmp.end());
            p99_blk.push_back(static_cast<double>(tmp[tmp.size() * 99 / 100]) * tick_ns / 64);
        }
    }
    auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    const double med_msg = median(p99_msg), med_blk = median(p99_blk);
    std::printf("consistency: %llu unknown order references, %llu adds that crossed the book, %llu trades; "
                "peak %llu resting orders, %llu at end\n",
                (unsigned long long)unknown, (unsigned long long)crossed, (unsigned long long)sink.trades,
                (unsigned long long)max_resting, (unsigned long long)at_close);
    std::printf("timer resolution %.1f ns; distributions below are from the last of %d replays\n", tick_ns, repeat);
    bench::report("per message", lat, tick_ns);
    bench::report("64-message blocks, ns per message", blocks, tick_ns / 64);
    std::printf("median p99 over %d replays: per message %.0f ns, 64-message blocks %.1f ns per message\n", repeat,
                med_msg, med_blk);
    std::printf("histogram, per message:\n");
    histogram(lat, tick_ns);

    int rc = (unknown || crossed || at_close) ? 1 : 0;
    if (rc) std::printf("FAIL: book diverged from the feed\n");
    if (write_baseline) {
        std::ofstream out(write_baseline);
        out << "p99_ns " << med_msg << "\np99_block_ns " << med_blk << "\n";
        std::printf("baseline written to %s\n", write_baseline);
    }
    if (baseline) {
        auto kv = read_kv(baseline);
        // The gate uses the block p99: per-message times are whole timer ticks
        // (41.7 ns on Apple silicon), too coarse to compare. Per-message p99
        // is printed for information.
        const double base_msg = kv["p99_ns"], base_blk = kv["p99_block_ns"];
        const double r_blk = base_blk > 0 ? med_blk / base_blk : 0;
        std::printf("vs baseline: block p99 %.1f ns vs %.1f (x%.2f, limit x%.2f); per-message p99 %.0f ns vs %.0f\n", med_blk,
                    base_blk, r_blk, max_ratio, med_msg, base_msg);
        if (base_blk <= 0 || r_blk > max_ratio) {
            std::printf("FAIL: p99 latency regression\n");
            rc = 1;
        } else {
            std::printf("PASS\n");
        }
    }
    return rc;
}
