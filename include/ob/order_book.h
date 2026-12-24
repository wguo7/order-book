#pragma once
// Price-time priority limit order book for one instrument.
//
// Layout:
//  - Prices are integer ticks in a fixed band [min_price, max_price]; each
//    tick has a Level holding a FIFO of resting orders (an intrusive doubly
//    linked list of pool indexes), so queue operations are O(1).
//  - Orders live in a pool allocated once at construction; nodes are 64-byte
//    aligned so one order never straddles two cache lines. No allocation
//    happens on the order path.
//  - A bitmap with one bit per non-empty level finds the next best price with
//    a count-trailing-zeros scan instead of walking empty ticks.
//  - Order ids map to pool slots through an open-addressing hash table, at most
//    half full. The largest 64-bit id is reserved to mark an empty slot.
//
// Events (trades, cancels, rejects) go to a caller-supplied sink, a template
// parameter, so there are no virtual calls on the hot path.

#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>
#include <vector>

namespace ob {

using OrderId = std::uint64_t;
using Price = std::int64_t;
using Qty = std::uint32_t;

enum class Side : std::uint8_t { Buy, Sell };

struct Trade {
    OrderId maker;
    OrderId taker;
    Price price;
    Qty qty;
};

enum class Reject : std::uint8_t { DuplicateId, PriceOutOfBand, ZeroQty, BookFull, UnknownId };

// Flat hash map from order id to pool slot (linear probing, backward-shift
// deletion, so there are no tombstones to clean up).
class IdMap {
public:
    explicit IdMap(std::size_t max_items) {
        std::size_t cap = 16;
        while (cap < max_items * 2) cap <<= 1;
        keys_.assign(cap, kEmpty);
        vals_.assign(cap, 0);
        mask_ = cap - 1;
    }

    bool insert(OrderId k, std::uint32_t v) {
        for (std::size_t i = hash(k);; i = (i + 1) & mask_) {
            if (keys_[i] == kEmpty) {
                keys_[i] = k;
                vals_[i] = v;
                return true;
            }
            if (keys_[i] == k) return false;
        }
    }

    // Returns the slot or kNone.
    std::uint32_t find(OrderId k) const {
        for (std::size_t i = hash(k);; i = (i + 1) & mask_) {
            if (keys_[i] == kEmpty) return kNone;  // first, so looking up kEmpty itself misses
            if (keys_[i] == k) return vals_[i];
        }
    }

    void erase(OrderId k) {
        std::size_t i = hash(k);
        for (;; i = (i + 1) & mask_) {
            if (keys_[i] == kEmpty) return;
            if (keys_[i] == k) break;
        }
        // Shift later entries of the probe run back into the hole.
        for (std::size_t j = (i + 1) & mask_; keys_[j] != kEmpty; j = (j + 1) & mask_) {
            std::size_t home = hash(keys_[j]);
            if (((j - home) & mask_) >= ((j - i) & mask_)) {
                keys_[i] = keys_[j];
                vals_[i] = vals_[j];
                i = j;
            }
        }
        keys_[i] = kEmpty;
    }

    static constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();
    static constexpr OrderId kEmpty = std::numeric_limits<OrderId>::max();  // reserved id

private:
    std::size_t hash(OrderId k) const {
        // Fibonacci hashing spreads sequential ids across the table.
        return static_cast<std::size_t>((k * 0x9E3779B97F4A7C15ull) >> 20) & mask_;
    }
    std::vector<OrderId> keys_;
    std::vector<std::uint32_t> vals_;
    std::size_t mask_ = 0;
};

class OrderBook {
public:
    OrderBook(Price min_price, Price max_price, std::uint32_t max_orders)
        : min_price_(min_price),
          levels_(static_cast<std::size_t>(max_price - min_price + 1)),
          pool_(max_orders),
          ids_(max_orders) {
        assert(max_price >= min_price);
        for (auto& bits : nonempty_) bits.assign((levels_.size() + 63) / 64, 0);
        free_.reserve(max_orders);
        for (std::uint32_t i = max_orders; i-- > 0;) free_.push_back(i);
    }

    // Submits a limit order. Whatever crosses the opposite side trades at the
    // resting orders' prices; the remainder rests. Returns the resting qty.
    template <typename Sink>
    Qty add_limit(OrderId id, Side side, Price price, Qty qty, Sink& sink) {
        if (qty == 0) return sink.on_reject(id, Reject::ZeroQty), 0;
        if (price < min_price_ || price > max_price()) return sink.on_reject(id, Reject::PriceOutOfBand), 0;
        if (id == IdMap::kEmpty || ids_.find(id) != IdMap::kNone) return sink.on_reject(id, Reject::DuplicateId), 0;
        qty = match(id, side, price, qty, sink);
        if (qty == 0) return 0;
        if (free_.empty()) return sink.on_reject(id, Reject::BookFull), 0;
        rest(id, side, price, qty);
        return qty;
    }

    // Immediate-or-cancel market order: trades what it can, rest is dropped.
    // Returns the filled qty.
    template <typename Sink>
    Qty add_market(OrderId id, Side side, Qty qty, Sink& sink) {
        if (qty == 0) return sink.on_reject(id, Reject::ZeroQty), 0;
        Price limit = side == Side::Buy ? max_price() : min_price_;
        return qty - match(id, side, limit, qty, sink);
    }

    template <typename Sink>
    bool cancel(OrderId id, Sink& sink) {
        std::uint32_t slot = ids_.find(id);
        if (slot == IdMap::kNone) return sink.on_reject(id, Reject::UnknownId), false;
        Node& n = pool_[slot];
        sink.on_cancel(id, n.qty);
        unlink(slot);
        release(slot);
        return true;
    }

    // Takes qty off a resting order without changing its place in the queue
    // (a partial cancel, or a fill reported by an outside venue). The order is
    // removed when nothing is left. Returns false if the id is unknown.
    bool reduce(OrderId id, Qty qty) {
        std::uint32_t slot = ids_.find(id);
        if (slot == IdMap::kNone) return false;
        Node& n = pool_[slot];
        if (qty >= n.qty) {
            unlink(slot);
            release(slot);
        } else {
            n.qty -= qty;
            levels_[index(n.price)].total -= qty;
        }
        return true;
    }

    // Quantity still resting for an order, or 0 if it is not in the book.
    Qty resting_qty(OrderId id) const {
        std::uint32_t slot = ids_.find(id);
        return slot == IdMap::kNone ? 0 : pool_[slot].qty;
    }

    // Best prices, or nullopt-like sentinels when a side is empty.
    bool has_bid() const { return best_[0] != kNoLevel; }
    bool has_ask() const { return best_[1] != kNoLevel; }
    Price best_bid() const { return min_price_ + static_cast<Price>(best_[0]); }
    Price best_ask() const { return min_price_ + static_cast<Price>(best_[1]); }

    std::uint64_t depth_at(Side side, Price price) const {
        const Level& l = levels_[index(price)];
        return l.side == side ? l.total : 0;
    }
    std::uint32_t resting_orders() const { return static_cast<std::uint32_t>(pool_.size() - free_.size()); }
    Price max_price() const { return min_price_ + static_cast<Price>(levels_.size()) - 1; }

    // Calls f(id, price, qty) for each resting order on one side, best price
    // first, then time priority. For tests and debugging; not fast.
    template <typename F>
    void for_each(Side side, F f) const {
        if (best_[s(side)] == kNoLevel) return;
        if (side == Side::Buy) {
            for (std::size_t i = best_[0] + 1; i-- > 0;) walk(i, side, f);
        } else {
            for (std::size_t i = best_[1]; i < levels_.size(); ++i) walk(i, side, f);
        }
    }

private:
    static constexpr std::uint32_t kNil = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::size_t kNoLevel = std::numeric_limits<std::size_t>::max();

    struct alignas(64) Node {
        OrderId id;
        Price price;
        Qty qty;
        std::uint32_t prev = kNil, next = kNil;
        Side side;
    };
    static_assert(sizeof(Node) == 64, "one order per 64 bytes");

    struct Level {
        std::uint32_t head = kNil, tail = kNil;
        std::uint64_t total = 0;
        Side side = Side::Buy;  // meaningful only while non-empty
    };

    static int s(Side side) { return side == Side::Buy ? 0 : 1; }
    std::size_t index(Price p) const { return static_cast<std::size_t>(p - min_price_); }

    template <typename Sink>
    Qty match(OrderId taker, Side side, Price limit, Qty qty, Sink& sink) {
        const int opp = side == Side::Buy ? 1 : 0;
        const std::size_t lim = index(limit);
        while (qty > 0 && best_[opp] != kNoLevel) {
            std::size_t lv = best_[opp];
            if (side == Side::Buy ? lv > lim : lv < lim) break;
            Level& level = levels_[lv];
            while (qty > 0 && level.head != kNil) {
                std::uint32_t slot = level.head;
                Node& maker = pool_[slot];
                Qty fill = maker.qty < qty ? maker.qty : qty;
                sink.on_trade(Trade{maker.id, taker, maker.price, fill});
                maker.qty -= fill;
                level.total -= fill;
                qty -= fill;
                if (maker.qty == 0) {
                    unlink(slot);
                    release(slot);
                }
            }
        }
        return qty;
    }

    void rest(OrderId id, Side side, Price price, Qty qty) {
        std::uint32_t slot = free_.back();
        free_.pop_back();
        Node& n = pool_[slot];
        n.id = id;
        n.price = price;
        n.qty = qty;
        n.side = side;
        n.next = kNil;
        std::size_t lv = index(price);
        Level& level = levels_[lv];
        if (level.head == kNil) {
            level.side = side;
            set_nonempty(s(side), lv, true);
            std::size_t& best = best_[s(side)];
            if (best == kNoLevel || (side == Side::Buy ? lv > best : lv < best)) best = lv;
        }
        n.prev = level.tail;
        if (level.tail != kNil) pool_[level.tail].next = slot;
        else level.head = slot;
        level.tail = slot;
        level.total += qty;
        ids_.insert(id, slot);
    }

    // Removes a node from its level; fixes the best price if the level empties.
    void unlink(std::uint32_t slot) {
        Node& n = pool_[slot];
        std::size_t lv = index(n.price);
        Level& level = levels_[lv];
        if (n.prev != kNil) pool_[n.prev].next = n.next;
        else level.head = n.next;
        if (n.next != kNil) pool_[n.next].prev = n.prev;
        else level.tail = n.prev;
        level.total -= n.qty;
        if (level.head == kNil) {
            int sd = s(n.side);
            set_nonempty(sd, lv, false);
            if (best_[sd] == lv) best_[sd] = n.side == Side::Buy ? scan_down(sd, lv) : scan_up(sd, lv);
        }
    }

    void release(std::uint32_t slot) {
        ids_.erase(pool_[slot].id);
        free_.push_back(slot);
    }

    void set_nonempty(int sd, std::size_t lv, bool on) {
        std::uint64_t bit = std::uint64_t{1} << (lv & 63);
        if (on) nonempty_[sd][lv >> 6] |= bit;
        else nonempty_[sd][lv >> 6] &= ~bit;
    }

    // Highest non-empty level below lv, or kNoLevel.
    std::size_t scan_down(int sd, std::size_t lv) const {
        if (lv == 0) return kNoLevel;
        std::size_t w = (lv - 1) >> 6;
        std::uint64_t word = nonempty_[sd][w] & (~std::uint64_t{0} >> (63 - ((lv - 1) & 63)));
        while (true) {
            if (word) return (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(word));
            if (w == 0) return kNoLevel;
            word = nonempty_[sd][--w];
        }
    }

    // Lowest non-empty level above lv, or kNoLevel.
    std::size_t scan_up(int sd, std::size_t lv) const {
        std::size_t start = lv + 1;
        if (start >= levels_.size()) return kNoLevel;
        std::size_t w = start >> 6;
        std::uint64_t word = nonempty_[sd][w] & (~std::uint64_t{0} << (start & 63));
        const std::size_t words = nonempty_[sd].size();
        while (true) {
            if (word) return (w << 6) + static_cast<std::size_t>(std::countr_zero(word));
            if (++w == words) return kNoLevel;
            word = nonempty_[sd][w];
        }
    }

    template <typename F>
    void walk(std::size_t lv, Side side, F& f) const {
        const Level& l = levels_[lv];
        if (l.head == kNil || l.side != side) return;
        for (std::uint32_t i = l.head; i != kNil; i = pool_[i].next) f(pool_[i].id, pool_[i].price, pool_[i].qty);
    }

    Price min_price_;
    std::vector<Level> levels_;
    std::vector<std::uint64_t> nonempty_[2];  // [0] bids, [1] asks
    std::size_t best_[2] = {kNoLevel, kNoLevel};
    std::vector<Node> pool_;
    std::vector<std::uint32_t> free_;
    IdMap ids_;
};

}  // namespace ob
