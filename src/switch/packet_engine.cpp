#include "packet_engine.hpp"
#include "../network/tcp_client.hpp"   // full definition needed for send_async()
#include "../../include/metrics.hpp"

#include <thread>
#include <sstream>

// ─── Global metrics (Prometheus-visible, mirror per-worker private stats) ─────
static Counter&   m_injected    = METRICS.counter("minieos_packets_injected_total",        "Packets injected");
static Counter&   m_forwarded   = METRICS.counter("minieos_packets_forwarded_total",       "Packets forwarded");
static Counter&   m_delivered   = METRICS.counter("minieos_packets_delivered_total",       "Packets delivered locally");
static Counter&   m_drop_ttl    = METRICS.counter("minieos_packets_dropped_ttl_total",     "Packets dropped (TTL=0)");
static Counter&   m_drop_route  = METRICS.counter("minieos_packets_dropped_no_route_total","Packets dropped (no route)");
static Counter&   m_drop_qfull  = METRICS.counter("minieos_packets_dropped_queue_full_total","Packets dropped (queue full)");
static Histogram& m_latency_us  = METRICS.histogram(
    "minieos_packet_latency_microseconds",
    {100.0, 500.0, 1000.0, 5000.0, 10000.0, 50000.0},
    "End-to-end packet latency in µs");

// ─── Construction ─────────────────────────────────────────────────────────────

PacketEngine::PacketEngine(std::string    own_id,
                           LockFreeRIB*  lfrib,
                           DeliverFn     deliver_fn,
                           TtlExceededFn ttl_fn,
                           size_t        num_workers)
    : own_id_     (std::move(own_id))
    , lfrib_      (lfrib)
    , deliver_fn_ (std::move(deliver_fn))
    , ttl_fn_     (std::move(ttl_fn))
{
    num_workers_ = (num_workers == 0)
        ? std::max<size_t>(1, std::thread::hardware_concurrency())
        : num_workers;

    queues_    .resize(num_workers_);
    stats_     .resize(num_workers_);   // value-initialised to zero
    worker_ctx_.resize(num_workers_);

    for (size_t i = 0; i < num_workers_; ++i) {
        queues_[i]           = std::make_unique<RingBuffer<Packet, QUEUE_SIZE>>();
        worker_ctx_[i].queue = queues_[i].get();
    }
}

PacketEngine::~PacketEngine() { stop(); }

// ─── Lifecycle ────────────────────────────────────────────────────────────────

void PacketEngine::start() {
    running_.store(true);
    workers_.reserve(num_workers_);
    for (size_t i = 0; i < num_workers_; ++i)
        workers_.emplace_back(&PacketEngine::worker_loop, this, i);

    LOG_INFO("PktEng", "Started " << num_workers_
                       << " lock-free workers (queue=" << QUEUE_SIZE
                       << " batch=" << BATCH_SIZE
                       << " steal_thresh=" << STEAL_THRESHOLD << ")");
    LOG_INFO("PktEng", "LockFreeRIB is_lock_free=" << lfrib_->is_lock_free());
}

void PacketEngine::stop() {
    if (!running_.exchange(false)) return;
    for (auto& t : workers_)
        if (t.joinable()) t.join();
    workers_.clear();
    LOG_INFO("PktEng", "Stopped");
    print_stats();
}

// ─── Public API ───────────────────────────────────────────────────────────────

void PacketEngine::inject(const Message& msg) {
    cnt_injected_.fetch_add(1, std::memory_order_relaxed);
    m_injected.inc();

    Packet pkt;
    try {
        pkt = Packet::from_message(msg);
    } catch (const std::exception& ex) {
        LOG_WARN("PktEng", "Malformed DATA from " << msg.from_node
                            << ": " << ex.what());
        cnt_drop_q_full_.fetch_add(1, std::memory_order_relaxed);
        m_drop_qfull.inc();
        return;
    }

    if (!enqueue(std::move(pkt))) {
        // drop already counted inside enqueue()
        LOG_DEBUG("PktEng", "Queue full — dropped pkt " << pkt.packet_id);
    }
}

uint32_t PacketEngine::originate(const std::string& dst,
                                  const std::string& payload,
                                  uint8_t ttl)
{
    Packet pkt;
    pkt.src_node   = own_id_;
    pkt.dst_node   = dst;
    pkt.ttl        = ttl;
    pkt.packet_id  = next_id_.fetch_add(1, std::memory_order_relaxed);
    pkt.payload    = payload;
    pkt.created_us = Packet::now_us();

    uint32_t assigned_id = pkt.packet_id;
    cnt_injected_.fetch_add(1, std::memory_order_relaxed);
    m_injected.inc();
    LOG_INFO("PktEng", "Originating pkt " << assigned_id
                        << " -> " << dst
                        << " payload=\"" << payload << "\"");
    if (!enqueue(std::move(pkt))) return 0;   // queue full
    return assigned_id;
}

// ─── Dispatch (FNV-1a hash — same flow always → same worker) ─────────────────

size_t PacketEngine::dispatch_index(const Packet& pkt) const {
    constexpr uint64_t PRIME = 1099511628211ULL;
    constexpr uint64_t BASIS = 14695981039346656037ULL;
    uint64_t h = BASIS;
    for (char c : pkt.src_node) { h ^= static_cast<uint8_t>(c); h *= PRIME; }
    for (char c : pkt.dst_node) { h ^= static_cast<uint8_t>(c); h *= PRIME; }
    return static_cast<size_t>(h % num_workers_);
}

bool PacketEngine::enqueue(Packet pkt) {
    size_t idx = dispatch_index(pkt);
    if (queues_[idx]->try_push(std::move(pkt))) return true;
    cnt_drop_q_full_.fetch_add(1, std::memory_order_relaxed);
    m_drop_qfull.inc();
    return false;
}

// ─── Worker loop ─────────────────────────────────────────────────────────────

void PacketEngine::worker_loop(size_t id) {
    WorkerCtx&   ctx = worker_ctx_[id];
    WorkerStats& ws  = stats_[id];

    // Prime the shadow RIB on first entry
    ctx.rib_snap = lfrib_->load();
    ctx.rib_gen  = rib_gen_.load(std::memory_order_acquire);

    LOG_DEBUG("PktEng", "Worker " << id << " started");

    while (running_.load(std::memory_order_relaxed)) {
        Packet  pkt;
        size_t  processed = 0;

        // ── Drain own queue ───────────────────────────────────────────────
        while (processed < BATCH_SIZE && ctx.queue->try_pop(pkt)) {
            process_one(std::move(pkt), ctx, ws);
            ++processed;
        }

        // ── Work stealing: check adjacent workers ─────────────────────────
        if (processed == 0) {
            for (size_t k = 1; k < num_workers_; ++k) {
                size_t victim = (id + k) % num_workers_;
                if (queues_[victim]->size_approx() > STEAL_THRESHOLD) {
                    if (queues_[victim]->steal_one(pkt)) {
                        process_one(std::move(pkt), ctx, ws);
                        ++processed;
                        break;
                    }
                }
            }
        }

        if (processed == 0)
            std::this_thread::yield();
    }

    // Drain remaining items after stop()
    Packet pkt;
    while (ctx.queue->try_pop(pkt))
        process_one(std::move(pkt), ctx, ws);

    LOG_DEBUG("PktEng", "Worker " << id << " exited");
}

// ─── Forwarding pipeline (hot path — no mutex) ───────────────────────────────

void PacketEngine::process_one(Packet pkt, WorkerCtx& ctx, WorkerStats& ws) {

    // ── Shadow RIB refresh (O(1) atomic load when topology is stable) ────
    uint64_t current_gen = rib_gen_.load(std::memory_order_acquire);
    if (ctx.rib_gen != current_gen) {
        ctx.rib_snap = lfrib_->load();   // single CMPXCHG16B
        ctx.rib_gen  = current_gen;
    }

    // ── TTL check (before forwarding) ────────────────────────────────────
    // Standard behaviour: TTL is decremented at the FORWARDING node.
    // If decrementing would bring TTL to 0, discard here and notify.
    // We check TTL==0 first to guard against malformed arriving packets.
    if (pkt.ttl == 0) {
        LOG_WARN("PktEng", "Arrived TTL=0: pkt " << pkt.packet_id);
        ++ws.dropped_ttl;
        m_drop_ttl.inc();
        if (ttl_fn_) ttl_fn_(pkt);
        return;
    }

    // ── Local delivery ────────────────────────────────────────────────────
    if (pkt.dst_node == own_id_) {
        int64_t lat = pkt.age_us();
        LOG_INFO("PktEng", "DELIVERED pkt " << pkt.packet_id
                            << " from=" << pkt.src_node
                            << " payload=\"" << pkt.payload << "\""
                            << " lat=" << lat << "µs");
        ++ws.delivered;
        ws.latency_us += static_cast<uint64_t>(lat > 0 ? lat : 0);
        ++ws.latency_n;
        m_delivered.inc();
        if (lat > 0) m_latency_us.observe(static_cast<double>(lat));
        if (deliver_fn_) deliver_fn_(pkt);
        return;
    }

    // ── Route lookup — lock-free snapshot ────────────────────────────────
    const FwdMap& fwd = *ctx.rib_snap;
    auto it = fwd.find(pkt.dst_node);
    if (it == fwd.end()) {
        LOG_WARN("PktEng", "No route to " << pkt.dst_node
                            << " — dropped pkt " << pkt.packet_id);
        ++ws.dropped_no_route;
        m_drop_route.inc();
        return;
    }
    const FwdEntry& entry = it->second;

    // ── TTL decrement + forward ───────────────────────────────────────────
    --pkt.ttl;
    if (pkt.ttl == 0) {
        LOG_WARN("PktEng", "TTL expired: pkt " << pkt.packet_id
                            << " src=" << pkt.src_node
                            << " dst=" << pkt.dst_node);
        ++ws.dropped_ttl;
        m_drop_ttl.inc();
        if (ttl_fn_) ttl_fn_(pkt);
        return;
    }

    Message out = pkt.to_message(own_id_, entry.next_hop_id);

    // Pre-resolved TCPClient* — no clients_mutex_ needed
    bool sent = false;
    if (entry.client)
        sent = entry.client->send_async(out);

    if (sent) {
        LOG_DEBUG("PktEng", "FWD pkt=" << pkt.packet_id
                             << " dst=" << pkt.dst_node
                             << " via=" << entry.next_hop_id
                             << " ttl=" << static_cast<int>(pkt.ttl));
        ++ws.forwarded;
        m_forwarded.inc();
    } else {
        LOG_WARN("PktEng", "send_async failed for " << entry.next_hop_id
                            << " pkt=" << pkt.packet_id);
        ++ws.dropped_no_route;
        m_drop_route.inc();
    }
}

// ─── Stats ───────────────────────────────────────────────────────────────────

EngineStats PacketEngine::stats() const {
    EngineStats s;
    s.injected           = cnt_injected_  .load(std::memory_order_relaxed);
    s.dropped_queue_full = cnt_drop_q_full_.load(std::memory_order_relaxed);

    // Reduce private per-worker stats
    for (const auto& ws : stats_) {
        s.forwarded         += ws.forwarded;
        s.delivered         += ws.delivered;
        s.dropped_ttl       += ws.dropped_ttl;
        s.dropped_no_route  += ws.dropped_no_route;
        s.dropped_queue_full+= ws.dropped_q_full;
        s.total_latency_us  += ws.latency_us;
        s.latency_samples   += ws.latency_n;
    }
    return s;
}

void PacketEngine::print_stats() const {
    auto s = stats();
    LOG_INFO("PktEng", "=== Lock-free Packet Engine Stats ===");
    LOG_INFO("PktEng", "  injected         : " << s.injected);
    LOG_INFO("PktEng", "  forwarded        : " << s.forwarded);
    LOG_INFO("PktEng", "  delivered        : " << s.delivered);
    LOG_INFO("PktEng", "  drop (TTL=0)     : " << s.dropped_ttl);
    LOG_INFO("PktEng", "  drop (no route)  : " << s.dropped_no_route);
    LOG_INFO("PktEng", "  drop (queue full): " << s.dropped_queue_full);
    if (s.latency_samples > 0)
        LOG_INFO("PktEng", "  avg latency      : " << s.avg_latency_us()
                            << " µs (n=" << s.latency_samples << ")");
}

void PacketEngine::reset_stats() {
    for (auto& ws : stats_) {
        ws.forwarded = ws.delivered = ws.dropped_ttl =
        ws.dropped_no_route = ws.dropped_q_full =
        ws.latency_us = ws.latency_n = 0;
    }
    cnt_injected_.store(0, std::memory_order_relaxed);
    cnt_drop_q_full_.store(0, std::memory_order_relaxed);
}
