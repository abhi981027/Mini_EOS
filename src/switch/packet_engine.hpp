#pragma once

// ─── PacketEngine — fully lock-free forwarding pipeline ───────────────────────
//
// Lock analysis of the forwarding hot path AFTER this refactor:
//
//   inject()       → RingBuffer::try_push()     — 1 CAS, no mutex       ✓
//   worker_loop()  → RingBuffer::try_pop()      — 1 CAS, no mutex       ✓
//   process_one()  → LockFreeRIB snapshot       — 1 atomic load or free ✓
//                  → FwdEntry::client->send_async()  — 1 CAS in RingBuffer ✓
//
//   No std::mutex anywhere in the data path.
//
// Per-worker private state (false-sharing elimination):
//   Each worker has its own queue pointer, shadow-RIB pointer + generation,
//   and private stats struct — all in separate cache lines.  The engine-level
//   atomic stats counters from Phase 4 are gone; stats() reduces lazily.
//
// Work stealing:
//   When a worker's own queue is empty it rounds-robins through peers looking
//   for a queue with ≥ STEAL_THRESHOLD items and steals one.  Keeps all
//   workers productive under skewed load distributions.
//
// Shadow RIB:
//   Workers cache rib_snap + rib_gen.  They only call LockFreeRIB::load()
//   when the engine's global rib_gen_ counter advances.  In steady state
//   (stable topology) each worker pays zero atomic ops per packet for routing.

#include "packet.hpp"
#include "ring_buffer.hpp"
#include "lock_free_rib.hpp"
#include "../../include/logger.hpp"

#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <cstdint>
#include <chrono>

// ─── Aggregated stats (returned by stats()) ───────────────────────────────────
struct EngineStats {
    uint64_t injected           = 0;
    uint64_t forwarded          = 0;
    uint64_t delivered          = 0;
    uint64_t dropped_ttl        = 0;
    uint64_t dropped_no_route   = 0;
    uint64_t dropped_queue_full = 0;
    uint64_t total_latency_us   = 0;
    uint64_t latency_samples    = 0;

    double avg_latency_us() const {
        return latency_samples
            ? static_cast<double>(total_latency_us) /
              static_cast<double>(latency_samples)
            : 0.0;
    }
};

// ─── PacketEngine ─────────────────────────────────────────────────────────────
class PacketEngine {
public:
    static constexpr size_t  QUEUE_SIZE      = 4096;
    static constexpr size_t  BATCH_SIZE      = 32;
    static constexpr size_t  STEAL_THRESHOLD = 8;    // steal when victim has > N items
    static constexpr uint8_t DEFAULT_TTL     = 64;

    using DeliverFn      = std::function<void(const Packet&)>;
    using TtlExceededFn  = std::function<void(const Packet&)>;  // TTL hit 0 here

    PacketEngine(std::string    own_id,
                 LockFreeRIB*  lfrib,
                 DeliverFn     deliver_fn,
                 TtlExceededFn ttl_fn      = nullptr,
                 size_t        num_workers = 0);

    ~PacketEngine();

    void start();
    void stop();

    // ── Inject incoming DATA message (called from TCP reader threads) ─────
    void inject(const Message& msg);

    // ── Originate a new packet from this node ────────────────────────────
    // Returns the assigned packet_id (non-zero on success, 0 on queue-full).
    uint32_t originate(const std::string& dst,
                       const std::string& payload,
                       uint8_t ttl = DEFAULT_TTL);

    // ── Stats — reduces across all per-worker private stats ──────────────
    EngineStats stats() const;
    void        print_stats() const;
    void        reset_stats();

    size_t num_workers()  const { return num_workers_; }

    // Incremented by Node::recompute_routes() to signal workers to reload shadow RIB.
    // Accessed by Node directly (friend relationship via composition) — public atomic.
    std::atomic<uint64_t> rib_gen_{ 0 };

private:
    // ── Per-worker private state — each on its own cache line(s) ─────────
    // Workers index into this via their worker_id.
    // No other thread reads these fields during normal operation.

    struct alignas(64) WorkerStats {
        uint64_t forwarded         = 0;
        uint64_t delivered         = 0;
        uint64_t dropped_ttl       = 0;
        uint64_t dropped_no_route  = 0;
        uint64_t dropped_q_full    = 0;
        uint64_t latency_us        = 0;
        uint64_t latency_n         = 0;
        // Pad to two full cache lines so stats for worker i and i+1 never share
        char _pad[128 - 7 * sizeof(uint64_t) > 0
                      ? 128 - 7 * sizeof(uint64_t) : 1];
    };

    struct alignas(64) WorkerCtx {
        RingBuffer<Packet, QUEUE_SIZE>* queue    = nullptr;
        LockFreeRIB::SnapPtr            rib_snap;   // cached snapshot
        uint64_t                        rib_gen  = 0;
    };

    std::vector<std::unique_ptr<RingBuffer<Packet, QUEUE_SIZE>>> queues_;
    std::vector<WorkerStats>  stats_;        // per-worker, no sharing
    std::vector<WorkerCtx>    worker_ctx_;   // per-worker shadow-RIB cache
    std::vector<std::thread>  workers_;

    std::string     own_id_;
    LockFreeRIB*    lfrib_;
    DeliverFn       deliver_fn_;
    TtlExceededFn   ttl_fn_;
    size_t          num_workers_;

    std::atomic<uint64_t> cnt_injected_{ 0 };
    std::atomic<uint64_t> cnt_drop_q_full_{ 0 };
    std::atomic<uint32_t> next_id_{ 1 };
    std::atomic<bool>     running_{ false };

    void   worker_loop(size_t worker_id);
    void   process_one(Packet pkt, WorkerCtx& ctx, WorkerStats& ws);
    size_t dispatch_index(const Packet& pkt) const;
    bool   enqueue(Packet pkt);
};
