#pragma once
// Bounded single-producer single-consumer ring buffer.
//
// Lock-free: the producer only writes `tail_`, the consumer only writes
// `head_`, and each publishes with a release store that the other side reads
// with an acquire load. Each side also keeps a private copy of the other
// side's index and refreshes it only when the ring looks full (or empty), so
// in the common case a push or pop touches no cache line the other core is
// writing.

#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <type_traits>

namespace ob {

// Apple M-series cores use 128-byte cache lines; most x86 parts use 64.
#if defined(__aarch64__) && defined(__APPLE__)
inline constexpr std::size_t kCacheLine = 128;
#else
inline constexpr std::size_t kCacheLine = 64;
#endif

template <typename T, std::size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "slots are copied without constructors");

public:
    // Producer side. Returns false when full.
    bool try_push(const T& v) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ == Capacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == Capacity) return false;
        }
        slots_[tail & kMask] = v;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer side. Returns false when empty.
    bool try_pop(T& out) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return false;
        }
        out = slots_[head & kMask];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    std::size_t size_approx() const noexcept {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

private:
    static constexpr std::size_t kMask = Capacity - 1;

    // Producer-owned line: its index and its cached view of the consumer.
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_{0};
    // Consumer-owned line.
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_{0};
    alignas(kCacheLine) std::array<T, Capacity> slots_{};
};

}  // namespace ob
