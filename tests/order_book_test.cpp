// GoogleTest suite: hand-written cases, a differential test against a simple
// reference book on millions of random operations, a no-allocation check, and
// a two-thread ring buffer test.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <deque>
#include <map>
#include <new>
#include <random>
#include <thread>
#include <tuple>
#include <vector>

#include "ob/order_book.h"
#include "ob/spsc_ring.h"

using namespace ob;

// Counts heap allocations so a test can check the order path makes none.
// GCC flags malloc/free inside replaced global operators as mismatched once
// they are inlined into library code; the pairing here is correct.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
// Sanitizers bring their own allocator, so the count is off under them.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OB_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define OB_SANITIZED 1
#endif
#endif
static std::atomic<long> allocations{0};
#ifndef OB_SANITIZED
void* operator new(std::size_t n) {
    ++allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

struct Recorder {
    std::vector<Trade> trades;
    std::vector<std::pair<OrderId, Qty>> cancels;
    std::vector<std::pair<OrderId, Reject>> rejects;
    void on_trade(const Trade& t) { trades.push_back(t); }
    void on_cancel(OrderId id, Qty q) { cancels.emplace_back(id, q); }
    void on_reject(OrderId id, Reject r) { rejects.emplace_back(id, r); }
    void clear() { trades.clear(), cancels.clear(), rejects.clear(); }
};

TEST(OrderBook, MatchesInPriceTimePriority) {
    OrderBook b(90, 110, 64);
    Recorder r;
    b.add_limit(1, Side::Sell, 101, 10, r);
    b.add_limit(2, Side::Sell, 101, 5, r);
    b.add_limit(3, Side::Sell, 102, 7, r);
    b.add_limit(4, Side::Buy, 99, 3, r);
    EXPECT_EQ(b.best_ask(), 101);
    EXPECT_EQ(b.best_bid(), 99);

    // Crosses two levels: 1, then 2, then 3.
    EXPECT_EQ(b.add_limit(5, Side::Buy, 102, 20, r), 0u);
    ASSERT_EQ(r.trades.size(), 3u);
    EXPECT_EQ(r.trades[0].maker, 1u);
    EXPECT_EQ(r.trades[0].qty, 10u);
    EXPECT_EQ(r.trades[0].price, 101);
    EXPECT_EQ(r.trades[1].maker, 2u);
    EXPECT_EQ(r.trades[1].qty, 5u);
    EXPECT_EQ(r.trades[2].maker, 3u);
    EXPECT_EQ(r.trades[2].qty, 5u);
    EXPECT_EQ(r.trades[2].price, 102);
    EXPECT_EQ(b.best_ask(), 102);
    EXPECT_EQ(b.depth_at(Side::Sell, 102), 2u);
}

TEST(OrderBook, RemainderRestsAndCancelRestoresBest) {
    OrderBook b(90, 110, 64);
    Recorder r;
    b.add_limit(1, Side::Buy, 99, 3, r);
    b.add_limit(2, Side::Sell, 102, 2, r);
    EXPECT_EQ(b.add_limit(3, Side::Buy, 103, 4, r), 2u);
    EXPECT_EQ(b.best_bid(), 103);
    EXPECT_FALSE(b.has_ask());
    EXPECT_TRUE(b.cancel(3, r));
    EXPECT_EQ(b.best_bid(), 99);
    EXPECT_FALSE(b.cancel(3, r));
    EXPECT_EQ(r.rejects.back().second, Reject::UnknownId);
}

TEST(OrderBook, MarketOrderSweepsAndDropsRest) {
    OrderBook b(90, 110, 64);
    Recorder r;
    b.add_limit(1, Side::Buy, 99, 3, r);
    EXPECT_EQ(b.add_market(2, Side::Sell, 10, r), 3u);
    EXPECT_FALSE(b.has_bid());
    EXPECT_EQ(b.resting_orders(), 0u);
}

TEST(OrderBook, Rejects) {
    OrderBook b(0, 10, 2);
    Recorder r;
    b.add_limit(1, Side::Buy, 11, 1, r);
    b.add_limit(1, Side::Buy, 5, 0, r);
    b.add_limit(1, Side::Buy, 5, 1, r);
    b.add_limit(1, Side::Buy, 5, 1, r);
    b.add_limit(2, Side::Buy, 5, 1, r);
    b.add_limit(3, Side::Buy, 5, 1, r);
    ASSERT_EQ(r.rejects.size(), 4u);
    EXPECT_EQ(r.rejects[0].second, Reject::PriceOutOfBand);
    EXPECT_EQ(r.rejects[1].second, Reject::ZeroQty);
    EXPECT_EQ(r.rejects[2].second, Reject::DuplicateId);
    EXPECT_EQ(r.rejects[3].second, Reject::BookFull);
}

// The largest id marks an empty hash slot, so no order can have it. Looking it
// up must miss, not match an empty slot and act on whatever order that slot
// last pointed to.
TEST(OrderBook, ReservedIdNeverMatchesAnOrder) {
    constexpr OrderId reserved = IdMap::kEmpty;
    OrderBook b(0, 10, 4);
    Recorder r;
    b.add_limit(7, Side::Buy, 5, 3, r);
    b.add_limit(8, Side::Sell, 6, 2, r);
    EXPECT_EQ(b.resting_qty(reserved), 0u);
    EXPECT_FALSE(b.reduce(reserved, 1));
    EXPECT_FALSE(b.cancel(reserved, r));
    EXPECT_EQ(b.add_limit(reserved, Side::Buy, 5, 1, r), 0u);
    EXPECT_TRUE(r.cancels.empty());
    ASSERT_EQ(r.rejects.size(), 2u);
    EXPECT_EQ(r.rejects[0].second, Reject::UnknownId);
    EXPECT_EQ(b.resting_orders(), 2u);
    EXPECT_EQ(b.resting_qty(7), 3u);
    EXPECT_EQ(b.resting_qty(8), 2u);

    IdMap m(4);
    m.insert(1, 0);
    m.erase(reserved);
    EXPECT_EQ(m.find(1), 0u);
    EXPECT_EQ(m.find(reserved), IdMap::kNone);
}

TEST(OrderBook, ReduceKeepsQueuePosition) {
    OrderBook b(90, 110, 64);
    Recorder r;
    b.add_limit(1, Side::Sell, 100, 10, r);
    b.add_limit(2, Side::Sell, 100, 10, r);
    EXPECT_TRUE(b.reduce(1, 4));
    EXPECT_EQ(b.resting_qty(1), 6u);
    EXPECT_EQ(b.depth_at(Side::Sell, 100), 16u);
    b.add_market(3, Side::Buy, 6, r);  // order 1 still first in line
    ASSERT_EQ(r.trades.size(), 1u);
    EXPECT_EQ(r.trades[0].maker, 1u);
    EXPECT_TRUE(b.reduce(2, 10));  // reducing to zero removes it
    EXPECT_FALSE(b.has_ask());
    EXPECT_FALSE(b.reduce(2, 1));
}

TEST(OrderBook, BestPriceScanAcrossBitmapWords) {
    // Levels far apart in a wide band: the next best price is several 64-bit
    // words away in the bitmap.
    OrderBook b(0, 65535, 64);
    Recorder r;
    b.add_limit(1, Side::Buy, 3, 1, r);
    b.add_limit(2, Side::Buy, 40000, 1, r);
    b.add_limit(3, Side::Sell, 65535, 1, r);
    b.add_limit(4, Side::Sell, 40001, 1, r);
    b.cancel(2, r);
    EXPECT_EQ(b.best_bid(), 3);
    b.cancel(4, r);
    EXPECT_EQ(b.best_ask(), 65535);
    b.cancel(1, r);
    EXPECT_FALSE(b.has_bid());
}

// Reference: a std::map of FIFO queues. Slow and obviously correct.
struct RefBook {
    struct O {
        OrderId id;
        Qty qty;
    };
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

    // Removes up to qty from an order (all of it for a cancel).
    bool reduce(OrderId id, Qty qty) {
        auto it = where.find(id);
        if (it == where.end()) return false;
        auto [s, p] = it->second;
        auto take = [&](auto& book) {
            auto& q = book[p];
            for (auto i = q.begin(); i != q.end(); ++i)
                if (i->id == id) {
                    if (qty < i->qty) {
                        i->qty -= qty;
                        return;
                    }
                    q.erase(i);
                    break;
                }
            if (q.empty()) book.erase(p);
            where.erase(id);
        };
        if (s == Side::Buy) take(bids);
        else take(asks);
        return true;
    }
};

class Differential : public ::testing::TestWithParam<int> {};

TEST_P(Differential, MatchesReferenceBook) {
    const std::uint64_t seed = static_cast<std::uint64_t>(GetParam());
    const int ops = 200'000;
    OrderBook b(1000, 1255, 1 << 16);
    RefBook ref;
    Recorder r;
    std::vector<Trade> want;
    std::mt19937_64 rng(seed);
    std::vector<OrderId> live;
    // Odd seeds number orders 1, 2, 3, ...; even seeds scatter the ids over all
    // 64 bits (multiplying by an odd constant maps distinct ids to distinct ids).
    OrderId count = 0;
    auto new_id = [&] { return seed % 2 ? ++count : ++count * 0xD1B54A32D192ED03ull; };
    for (int i = 0; i < ops; ++i) {
        r.clear();
        want.clear();
        if (i % 100 == 0) {
            // Ids the book does not hold: the reserved one and one never used.
            const std::uint32_t before = b.resting_orders();
            ASSERT_FALSE(b.cancel(IdMap::kEmpty, r));
            ASSERT_FALSE(b.reduce((count + 1'000'000) * 0xD1B54A32D192ED03ull, 1));
            ASSERT_EQ(b.resting_orders(), before);
        }
        int kind = static_cast<int>(rng() % 100);
        if (kind < 50 || live.empty()) {
            Side s = rng() & 1 ? Side::Buy : Side::Sell;
            // Prices cluster near the middle so orders cross often.
            Price p = 1127 + static_cast<Price>(rng() % 21) - 10;
            Qty q = 1 + static_cast<Qty>(rng() % 50);
            OrderId id = new_id();
            b.add_limit(id, s, p, q, r);
            ref.limit(id, s, p, q, want);
            if (ref.where.count(id)) live.push_back(id);
        } else if (kind < 80) {
            std::size_t k = rng() % live.size();
            OrderId id = live[k];
            live[k] = live.back();
            live.pop_back();
            ASSERT_EQ(b.cancel(id, r), ref.reduce(id, ~Qty{0})) << "seed " << seed << " op " << i;
        } else if (kind < 90) {
            OrderId id = live[rng() % live.size()];
            Qty q = 1 + static_cast<Qty>(rng() % 30);
            ASSERT_EQ(b.reduce(id, q), ref.reduce(id, q)) << "seed " << seed << " op " << i;
        } else {
            Side s = rng() & 1 ? Side::Buy : Side::Sell;
            Qty q = 1 + static_cast<Qty>(rng() % 120);
            OrderId id = new_id();
            b.add_market(id, s, q, r);
            ref.market(id, s, q, want);
        }
        ASSERT_EQ(r.trades.size(), want.size()) << "seed " << seed << " op " << i;
        for (std::size_t t = 0; t < want.size(); ++t) {
            const Trade &x = r.trades[t], &y = want[t];
            ASSERT_TRUE(x.maker == y.maker && x.taker == y.taker && x.price == y.price && x.qty == y.qty)
                << "seed " << seed << " op " << i << " trade " << t;
        }
        ASSERT_EQ(b.has_bid(), !ref.bids.empty());
        ASSERT_EQ(b.has_ask(), !ref.asks.empty());
        if (b.has_bid()) {
            ASSERT_EQ(b.best_bid(), ref.bids.begin()->first);
        }
        if (b.has_ask()) {
            ASSERT_EQ(b.best_ask(), ref.asks.begin()->first);
        }
        if (i % 1000 == 0 || i == ops - 1) {
            // Full book comparison, both sides, in priority order.
            std::vector<std::tuple<OrderId, Price, Qty>> got, exp;
            b.for_each(Side::Buy, [&](OrderId id, Price p, Qty q) { got.emplace_back(id, p, q); });
            for (auto& [p, q] : ref.bids)
                for (auto& o : q) exp.emplace_back(o.id, p, o.qty);
            b.for_each(Side::Sell, [&](OrderId id, Price p, Qty q) { got.emplace_back(id, p, q); });
            for (auto& [p, q] : ref.asks)
                for (auto& o : q) exp.emplace_back(o.id, p, o.qty);
            ASSERT_EQ(got, exp) << "seed " << seed << " op " << i;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Seeds, Differential, ::testing::Range(1, 21));

// After construction, adds, matches, reduces and cancels must not touch the heap.
TEST(OrderBook, NoAllocationOnOrderPath) {
#ifdef OB_SANITIZED
    GTEST_SKIP() << "allocation counting is off under sanitizers";
#endif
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
        } else if (r < 8 && !ids.empty()) {
            b.cancel(ids[rng() % ids.size()], sink);  // may already be gone; then it rejects
        } else if (r < 9 && !ids.empty()) {
            b.reduce(ids[rng() % ids.size()], 1 + rng() % 5);
        } else {
            b.add_market(id, s, 1 + rng() % 30, sink);
        }
    }
    EXPECT_EQ(allocations.load(), before);
}

TEST(SpscRing, TwoThreadsInOrder) {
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
    EXPECT_TRUE(in_order);
    EXPECT_FALSE(ring.try_pop(v));
}

TEST(SpscRing, FullAndEmpty) {
    SpscRing<int, 4> ring;
    int v = 0;
    EXPECT_FALSE(ring.try_pop(v));
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(ring.try_push(i));
    EXPECT_FALSE(ring.try_push(99));
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(ring.try_pop(v));
        EXPECT_EQ(v, i);
    }
    EXPECT_FALSE(ring.try_pop(v));
}
