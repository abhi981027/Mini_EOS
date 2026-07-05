#pragma once

// ─── Lock-free MPMC bounded ring buffer ───────────────────────────────────────
//
// Based on Dmitry Vyukov's MPMC queue (2008).
// Correctness properties:
//   – Multiple concurrent producers (try_push) via CAS on enqueue_pos_
//   – Multiple concurrent consumers (try_pop)  via CAS on dequeue_pos_
//   – Each slot carries an atomic sequence number that acts as a version counter
//   – Memory ordering: acquire/release pairs on the sequence field;
//     relaxed on the position atomics (CAS provides the needed ordering)
//   – Cache-line padding between producers and consumers prevents false sharing
//
// Size N must be a power of 2 (checked at compile time).
// When the queue is full, try_push returns false (backpressure, no spin).
// When empty, try_pop returns false immediately.

#include <atomic>
#include <array>
#include <cstddef>
#include <type_traits>

template<typename T, size_t N>
class RingBuffer {
    static_assert((N & (N - 1)) == 0, "RingBuffer size must be a power of 2");
    static_assert(N >= 2, "RingBuffer size must be at least 2");

    static constexpr size_t MASK = N - 1;

    struct alignas(64) Cell {
        std::atomic<size_t> seq;
        T                   data;
    };

    // Cells array padded to avoid false sharing with the position atomics
    alignas(64) Cell               cells_[N];
    alignas(64) std::atomic<size_t> enq_pos_{ 0 };
    alignas(64) std::atomic<size_t> deq_pos_{ 0 };

public:
    RingBuffer() {
        for (size_t i = 0; i < N; ++i)
            cells_[i].seq.store(i, std::memory_order_relaxed);
    }

    // Non-copyable / non-movable — atomics cannot be moved
    RingBuffer(const RingBuffer&)            = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    // ── Producer ─────────────────────────────────────────────────────────
    // Returns true if item was enqueued, false if queue is full.
    bool try_push(T item) {
        size_t pos = enq_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Cell&  cell = cells_[pos & MASK];
            size_t seq  = cell.seq.load(std::memory_order_acquire);
            auto   diff = static_cast<std::ptrdiff_t>(seq)
                        - static_cast<std::ptrdiff_t>(pos);

            if (diff == 0) {
                // Slot is ready for this producer position
                if (enq_pos_.compare_exchange_weak(pos, pos + 1,
                        std::memory_order_relaxed))
                {
                    cell.data = std::move(item);
                    cell.seq.store(pos + 1, std::memory_order_release);
                    return true;
                }
                // Another producer won the CAS — retry with updated pos
            } else if (diff < 0) {
                return false;   // Queue is full
            } else {
                // A previous producer is still writing — reload pos and retry
                pos = enq_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    // ── Consumer ─────────────────────────────────────────────────────────
    // Returns true if an item was dequeued into `item`, false if empty.
    bool try_pop(T& item) {
        size_t pos = deq_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Cell&  cell = cells_[pos & MASK];
            size_t seq  = cell.seq.load(std::memory_order_acquire);
            auto   diff = static_cast<std::ptrdiff_t>(seq)
                        - static_cast<std::ptrdiff_t>(pos + 1);

            if (diff == 0) {
                // Slot has been written and is ready for this consumer position
                if (deq_pos_.compare_exchange_weak(pos, pos + 1,
                        std::memory_order_relaxed))
                {
                    item = std::move(cell.data);
                    // Advance slot sequence by N so producers can reuse it
                    cell.seq.store(pos + MASK + 1, std::memory_order_release);
                    return true;
                }
            } else if (diff < 0) {
                return false;   // Queue is empty
            } else {
                pos = deq_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    // ── Work-stealing ─────────────────────────────────────────────────────
    // Try to take one item from another thread's queue.
    // Semantically identical to try_pop — just named to signal intent.
    bool steal_one(T& item) { return try_pop(item); }

    // ── Introspection (approximate — races with producers/consumers) ──────
    bool   empty()    const { return size_approx() == 0; }
    bool   full()     const { return size_approx() >= N; }
    size_t capacity() const { return N; }

    // Returns approximate number of items.  Safe to call from any thread.
    size_t size_approx() const {
        size_t enq = enq_pos_.load(std::memory_order_relaxed);
        size_t deq = deq_pos_.load(std::memory_order_relaxed);
        return (enq >= deq) ? (enq - deq) : 0;
    }

    // Kept for backward compat — same as size_approx()
    size_t size() const { return size_approx(); }
};
