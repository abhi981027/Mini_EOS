#pragma once

#include "neighbor_manager.hpp"
#include "hello_protocol.hpp"
#include "adjacency_event.hpp"
#include "failure_manager.hpp"
#include "lock_free_rib.hpp"
#include "packet_engine.hpp"
#include "../network/tcp_server.hpp"
#include "../network/tcp_client.hpp"
#include "../network/message.hpp"
#include "../utils/config.hpp"
#include "../routing/lsdb.hpp"
#include "../routing/routing_table.hpp"
#include "../../include/logger.hpp"

#include <string>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include <functional>
#include <chrono>

// ─── Node ─────────────────────────────────────────────────────────────────────
// Phase 4 additions:
//   – PacketEngine: multi-threaded forwarding with per-worker lock-free ring buffers
//   – DATA messages routed through the engine instead of logged and discarded
//   – originate_packet() public API for the CLI "ping" command (Phase 7)
//   – deliver_fn callback for local delivery notification

class Node {
public:
    Node(const NodeConfig& own_config, const TopologyConfig& topo);
    virtual ~Node();

    void run();
    void stop();

    const std::string& id()   const { return id_; }
    int                port() const { return port_; }

    // ── Packet origination (used by CLI ping in Phase 7) ─────────────────
    // Returns assigned packet_id (0 = queue full / failure)
    uint32_t originate_packet(const std::string& dst,
                               const std::string& payload,
                               uint8_t ttl = PacketEngine::DEFAULT_TTL);

    // ── Failure simulation ────────────────────────────────────────────────
    // Disconnect link to peer, suppress hellos, force FSM to DOWN.
    void simulate_link_down(const std::string& peer_id);

    // Re-enable link; TCPClient reconnects, hellos resume.
    void simulate_link_up(const std::string& peer_id);

    // Go silent: suppress all hellos + LSA generation (remote detects via dead timer).
    void simulate_crash();

    // Restart after crash: re-enable all links, re-send hellos.
    void simulate_recovery();

    // ── Failure queries ───────────────────────────────────────────────────
    bool                     is_link_down(const std::string& peer_id) const;
    bool                     is_crashed()   const;
    std::vector<std::string> downed_links() const;
    std::vector<FailureEvent> failure_log() const;

    // ── Queries ──────────────────────────────────────────────────────────
    std::vector<RouteEntry>      get_routes()    const;
    std::vector<NeighborRecord>  get_neighbors() const;
    std::vector<LSAEntry>        get_lsdb()      const;
    EngineStats                  get_engine_stats() const;

    // ── Send helpers ─────────────────────────────────────────────────────
    bool send_to(const std::string& dest_id, const Message& msg);
    void broadcast(const Message& msg);

    // ── Event hooks ──────────────────────────────────────────────────────
    void on_adjacency(AdjacencyCallback cb);

    // ── CLI notification hooks (set by CLI before node.run()) ────────────
    // Called when a DATA packet is delivered to this node.
    using DeliverFn = std::function<void(const Packet&)>;
    void set_deliver_fn(DeliverFn fn) { deliver_fn_ = std::move(fn); }

    // Called when an intermediate hop drops a packet due to TTL=0.
    // pkt_id: original packet ID; hop: the node that dropped it; sent_us: creation timestamp.
    using TtlNotifyFn = std::function<void(uint32_t pkt_id,
                                           const std::string& hop,
                                           int64_t sent_us)>;
    void set_ttl_notify_fn(TtlNotifyFn fn) { ttl_notify_fn_ = std::move(fn); }

protected:
    virtual void on_handshake(const Message& msg);
    virtual void on_hello    (const Message& msg);
    virtual void on_hello_ack(const Message& msg);
    virtual void on_lsa      (const Message& msg);
    virtual void on_data     (const Message& msg);
    virtual void on_ctrl     (const Message& msg);
    virtual void on_unknown  (const Message& msg);

    std::string    id_;
    int            port_;
    TopologyConfig topo_;

    std::unordered_map<std::string, int> link_costs_;

    // ── Subsystems ────────────────────────────────────────────────────────
    std::unique_ptr<FailureManager>                              fail_mgr_;
    std::unique_ptr<NeighborManager>                             nbr_mgr_;
    std::unique_ptr<LSDB>                                        lsdb_;
    std::unique_ptr<RoutingTable>                                rib_;     // for CLI
    LockFreeRIB                                                  lfrib_;   // for forwarding
    std::unique_ptr<PacketEngine>                                pkt_engine_;
    std::unique_ptr<TCPServer>                                   server_;
    std::unordered_map<std::string, std::unique_ptr<TCPClient>>  clients_;
    mutable std::mutex                                           clients_mutex_;

    DeliverFn    deliver_fn_;
    TtlNotifyFn  ttl_notify_fn_;

    void regenerate_own_lsa();
    void flood_lsa(const LSAEntry& entry, const std::string& exclude_peer = "");
    void recompute_routes();

private:
    std::atomic<bool> running_{ false };
    std::thread       hello_thread_;
    std::thread       lsa_refresh_thread_;
    uint32_t          hello_seq_   = 0;
    uint32_t          own_lsa_seq_ = 0;

    std::chrono::steady_clock::time_point last_lsa_gen_{};
    static constexpr int LSA_REFRESH_INTERVAL_S = 30;

    // MinLSInterval: don't re-originate own LSA more often than this.
    // Suppresses LSA storms during rapid adjacency flapping (e.g. link bounce).
    // OSPF RFC 2328 §12.4 uses 5 s; we use 500 ms for faster convergence in tests.
    static constexpr int MIN_LS_INTERVAL_MS = 500;
    bool lsa_rate_limited() const;   // true = suppress regeneration

    void dispatch(Message msg);
    void hello_loop();
    void lsa_refresh_loop();
};
