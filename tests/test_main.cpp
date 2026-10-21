// Tests: hand-written cases, a differential test against a simple reference
// book on millions of random operations, and a two-thread ring buffer test.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <new>
#include <map>
#include <random>
#include <thread>
#include <tuple>
#include <vector>

#include "ob/order_book.h"
#include "ob/spsc_ring.h"

using namespace ob;

// Counts heap allocations so a test can check the order path makes none.
static std::atomic<long> allocations{0};
void* operator new(std::size_t n) {
    ++allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

struct Recorder {
    std::vector<Trade> trades;
    std::vector<std::pair<OrderId, Qty>> cancels;
    std::vector<std::pair<OrderId, Reject>> rejects;
    void on_trade(const Trade& t) { trades.push_back(t); }
    void on_cancel(OrderId id, Qty q) { cancels.emplace_back(id, q); }
    void on_reject(OrderId id, Reject r) { rejects.emplace_back(id, r); }
    void clear() { trades.clear(), cancels.clear(), rejects.clear(); }
};

static void test_basic_matching() {
    OrderBook b(90, 110, 64);
    Recorder r;
    b.add_limit(1, Side::Sell, 101, 10, r);
    b.add_limit(2, Side::Sell, 101, 5, r);
    b.add_limit(3, Side::Sell, 102, 7, r);
    b.add_limit(4, Side::Buy, 99, 3, r);
    CHECK(b.best_ask() == 101 && b.best_bid() == 99);

    // Crosses two levels; price-time priority: 1, then 2, then 3.
    Qty rested = b.add_limit(5, Side::Buy, 102, 20, r);
    CHECK(rested == 0);
    CHECK(r.trades.size() == 3);
    CHECK(r.trades[0].maker == 1 && r.trades[0].qty == 10 && r.trades[0].price == 101);
    CHECK(r.trades[1].maker == 2 && r.trades[1].qty == 5);
    CHECK(r.trades[2].maker == 3 && r.trades[2].qty == 5 && r.trades[2].price == 102);
    CHECK(b.best_ask() == 102 && b.depth_at(Side::Sell, 102) == 2);

    // Remainder rests at the limit price.
    r.clear();
    rested = b.add_limit(6, Side::Buy, 103, 4, r);
    CHECK(rested == 2 && b.best_bid() == 103 && !b.has_ask());

    // Cancel restores the previous best bid.
    CHECK(b.cancel(6, r));
    CHECK(b.best_bid() == 99);
    CHECK(!b.cancel(6, r) && r.rejects.back().second == Reject::UnknownId);

    // Market order sweeps and drops the rest.
    r.clear();
    CHECK(b.add_market(7, Side::Sell, 10, r) == 3);
    CHECK(!b.has_bid() && b.resting_orders() == 0);
}

static void test_rejects() {
    OrderBook b(0, 10, 2);
    Recorder r;
    b.add_limit(1, Side::Buy, 11, 1, r);
    b.add_limit(1, Side::Buy, 5, 0, r);
    b.add_limit(1, Side::Buy, 5, 1, r);
    b.add_limit(1, Side::Buy, 5, 1, r);
    b.add_limit(2, Side::Buy, 5, 1, r);
    b.add_limit(3, Side::Buy, 5, 1, r);
    CHECK(r.rejects.size() == 4);
    CHECK(r.rejects[0].second == Reject::PriceOutOfBand);
    CHECK(r.rejects[1].second == Reject::ZeroQty);
    CHECK(r.rejects[2].second == Reject::DuplicateId);
    CHECK(r.rejects[3].second == Reject::BookFull);
}

// Reference: a std::map of FIFO queues. Slow and obviously correct.
struct RefBook {
    struct O { OrderId id; Qty qty; };
    std::map<Price, std::deque<O>, std::greater<>> bids;
    std::map<Price, std::deque<O>> asks;
    std::map<OrderId, std::pair<Side, Price>> where;

    template <typename Book>
    Qty sweep(Book& book, OrderId taker, Qty qty, auto crosses, std::vector<Trade>& out) {
        while (qty > 0 && !book.empty() && crosses(book.begin()->first)) {
            auto& q = book.begin()->second;
            while (qty > 0 && !q.empty()) {
                Qty f = std::min(q.front().qty, qty);
                out.push_back({q.front().id, taker, book.begin()->first, f});
                q.front().qty -= f;
                qty -= f;
                if (q.front().qty == 0) {
                    where.erase(q.front().id);
                    q.pop_front();
                }
            }
            if (q.empty()) book.erase(book.begin());
        }
        return qty;
    }

    void limit(OrderId id, Side s, Price p, Qty q, std::vector<Trade>& out) {
        if (s == Side::Buy) {
            q = sweep(asks, id, q, [p](Price a) { return a <= p; }, out);
            if (q) bids[p].push_back({id, q});
        } else {
            q = sweep(bids, id, q, [p](Price b) { return b >= p; }, out);
            if (q) asks[p].push_back({id, q});
        }
        if (q) where[id] = {s, p};
    }

    void market(OrderId id, Side s, Qty q, std::vector<Trade>& out) {
        if (s == Side::Buy) sweep(asks, id, q, [](Price) { return true; }, out);
        else sweep(bids, id, q, [](Price) { return true; }, out);
    }

    bool cancel(OrderId id) {
        auto it = where.find(id);
        if (it == where.end()) return false;
        auto [s, p] = it->second;
        auto erase_from = [&](auto& book) {
            auto& q = book[p];
            for (auto i = q.begin(); i != q.end(); ++i)
                if (i->id == id) { q.erase(i); break; }
            if (q.empty()) book.erase(p);
        };
        if (s == Side::Buy) erase_from(bids);
        else erase_from(asks);
        where.erase(it);
        return true;
    }
};

static void test_differential(std::uint64_t seed, int ops) {
    const Price lo = 1000, hi = 1255;
    OrderBook b(lo, hi, 1 << 16);
    RefBook ref;
    Recorder r;
    std::vector<Trade> ref_trades;
    std::mt19937_64 rng(seed);
    std::vector<OrderId> live;
    OrderId next = 1;
    for (int i = 0; i < ops; ++i) {
        r.clear();
        ref_trades.clear();
        int kind = static_cast<int>(rng() % 100);
        if (kind < 55 || live.empty()) {
            Side s = rng() & 1 ? Side::Buy : Side::Sell;
            // Prices cluster near the middle so orders cross often.
            Price p = 1127 + static_cast<Price>(rng() % 21) - 10;
            Qty q = 1 + static_cast<Qty>(rng() % 50);
            OrderId id = next++;
            b.add_limit(id, s, p, q, r);
            ref.limit(id, s, p, q, ref_trades);
            if (ref.where.count(id)) live.push_back(id);
        } else if (kind < 90) {
            std::size_t k = rng() % live.size();
            OrderId id = live[k];
            live[k] = live.back();
            live.pop_back();
            bool a = b.cancel(id, r), e = ref.cancel(id);
            CHECK(a == e);
        } else {
            Side s = rng() & 1 ? Side::Buy : Side::Sell;
            Qty q = 1 + static_cast<Qty>(rng() % 120);
            OrderId id = next++;
            b.add_market(id, s, q, r);
            ref.market(id, s, q, ref_trades);
        }
        if (r.trades.size() != ref_trades.size()) {
            std::fprintf(stderr, "seed %llu op %d: %zu trades, reference %zu\n",
                         (unsigned long long)seed, i, r.trades.size(), ref_trades.size());
            ++failures;
            return;
        }
        for (std::size_t t = 0; t < ref_trades.size(); ++t) {
            const Trade &x = r.trades[t], &y = ref_trades[t];
            if (x.maker != y.maker || x.taker != y.taker || x.price != y.price || x.qty != y.qty) {
                std::fprintf(stderr, "seed %llu op %d: trade %zu differs\n", (unsigned long long)seed, i, t);
                ++failures;
                return;
            }
        }
        CHECK(b.has_bid() == !ref.bids.empty() && b.has_ask() == !ref.asks.empty());
        if (b.has_bid()) CHECK(b.best_bid() == ref.bids.begin()->first);
        if (b.has_ask()) CHECK(b.best_ask() == ref.asks.begin()->first);
        if (i % 1000 == 0 || i == ops - 1) {
            // Full book comparison, both sides, in priority order.
            std::vector<std::tuple<OrderId, Price, Qty>> got, want;
            b.for_each(Side::Buy, [&](OrderId id, Price p, Qty q) { got.emplace_back(id, p, q); });
            for (auto& [p, q] : ref.bids) for (auto& o : q) want.emplace_back(o.id, p, o.qty);
            b.for_each(Side::Sell, [&](OrderId id, Price p, Qty q) { got.emplace_back(id, p, q); });
            for (auto& [p, q] : ref.asks) for (auto& o : q) want.emplace_back(o.id, p, o.qty);
            if (got != want) {
                std::fprintf(stderr, "seed %llu op %d: book differs from reference\n", (unsigned long long)seed, i);
                ++failures;
                return;
            }
        }
    }
}

// After construction, adds, matches and cancels must not touch the heap.
static void test_no_allocation() {
    struct Null {
        void on_trade(const Trade&) {}
        void on_cancel(OrderId, Qty) {}
        void on_reject(OrderId, Reject) {}
    } sink;
    OrderBook b(0, 1023, 1 << 16);
    std::mt19937_64 rng(3);
    std::vector<OrderId> ids;
    ids.reserve(1'000'000);
    long before = allocations.load();
    for (OrderId id = 1; id <= 1'000'000; ++id) {
        unsigned r = static_cast<unsigned>(rng() % 10);
        Side s = rng() & 1 ? Side::Buy : Side::Sell;
        if (r < 5) {
            if (b.add_limit(id, s, 500 + static_cast<Price>(rng() % 41) - 20, 1 + rng() % 20, sink)) ids.push_back(id);
        } else if (r < 9 && !ids.empty()) {
            b.cancel(ids[rng() % ids.size()], sink);  // may already be filled; then it rejects
        } else {
            b.add_market(id, s, 1 + rng() % 30, sink);
        }
    }
    CHECK(allocations.load() == before);
}

static void test_ring_two_threads() {
    static SpscRing<std::uint64_t, 1024> ring;
    constexpr std::uint64_t n = 5'000'000;
    std::thread producer([] {
        for (std::uint64_t i = 1; i <= n; ++i)
            while (!ring.try_push(i)) {
            }
    });
    std::uint64_t expect = 1, v = 0;
    bool in_order = true;
    while (expect <= n) {
        if (ring.try_pop(v)) {
            in_order &= v == expect;
            ++expect;
        }
    }
    producer.join();
    CHECK(in_order);
    CHECK(!ring.try_pop(v));
}

int main() {
    test_basic_matching();
    test_rejects();
    const int seeds = 20, ops = 200'000;
    for (int s = 1; s <= seeds; ++s) test_differential(static_cast<std::uint64_t>(s), ops);
    test_no_allocation();
    test_ring_two_threads();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("ok: unit cases, %d x %d random ops vs reference book, 1M ops with no allocation, 5M items through the ring\n", seeds, ops);
    return 0;
}
