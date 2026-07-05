#pragma once

// ─── CLI — real-switch-style interactive interface ────────────────────────────
//
// Runs in the main thread; Node runs in a background thread.
// All Node access goes through its public thread-safe query API.
//
// Commands:
//   show ip route                   – display RIB
//   show neighbors                  – display adjacency table with timers
//   show topology                   – LSDB-derived graph
//   show lsdb                       – raw link-state database
//   show stats                      – packet engine counters
//   show metrics [prefix]           – Prometheus-format metrics for all subsystems
//   show log [N]                    – last N log lines from in-memory ring (default 50)
//   ping  <node> [count N]          – round-trip time
//   traceroute <node>               – path discovery via TTL probing
//   log level <level>               – set global log level (debug/info/warn/error)
//   log level <comp> <level>        – set per-component log level
//   clear metrics                   – reset all metric counters/gauges/histograms
//   simulate link-down <peer>       – inject link failure
//   simulate link-up   <peer>       – restore link
//   simulate crash                  – go silent (no hellos)
//   simulate recovery               – restart after crash
//   exit / quit                     – clean shutdown

#include "../switch/node.hpp"
#include "../switch/packet.hpp"

#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <optional>
#include <cstdint>

// ─── Pending ping reply ───────────────────────────────────────────────────────
struct PingReply {
    uint32_t    req_id   = 0;
    uint32_t    seq      = 0;
    int64_t     rtt_us   = 0;
    bool        arrived  = false;
};

// ─── Pending traceroute hop ───────────────────────────────────────────────────
struct TraceHop {
    uint32_t    pkt_id   = 0;
    std::string node_id;
    int64_t     rtt_us   = 0;
    bool        arrived  = false;
};

// ─── CLI ─────────────────────────────────────────────────────────────────────
class CLI {
public:
    explicit CLI(Node& node);

    // ── Main loop ────────────────────────────────────────────────────────
    // Reads commands from stdin, dispatches them.
    // Returns when user types "exit" / "quit", or when node stops.
    void run();

    // ── Notification hooks (registered on Node by main.cpp) ──────────────
    // Called from Node/PacketEngine worker threads — must be thread-safe.
    void on_packet_delivered(const Packet& pkt);
    void on_ttl_exceeded(uint32_t pkt_id, const std::string& hop, int64_t sent_us);

private:
    Node& node_;

    // ── Ping session tracking ────────────────────────────────────────────
    // Key: req_id.  Value: PingReply filled by notification.
    std::mutex               ping_mutex_;
    std::condition_variable  ping_cv_;
    std::unordered_map<uint32_t, PingReply> ping_pending_;
    std::atomic<uint32_t>    next_req_id_{ 1 };

    // ── Traceroute session tracking ──────────────────────────────────────
    // Key: pkt_id.  Value: TraceHop filled by notification.
    std::mutex               trace_mutex_;
    std::condition_variable  trace_cv_;
    std::unordered_map<uint32_t, TraceHop> trace_hops_;

    // ── Command dispatch ─────────────────────────────────────────────────
    void dispatch(const std::string& line);
    static std::vector<std::string> tokenize(const std::string& s);

    // ── Command handlers ─────────────────────────────────────────────────
    void cmd_show         (const std::vector<std::string>& args);
    void cmd_show_route   ();
    void cmd_show_neigh   ();
    void cmd_show_topology();
    void cmd_show_lsdb    ();
    void cmd_show_stats   ();
    void cmd_show_metrics (const std::string& prefix = "");
    void cmd_show_log     (size_t n = 50);
    void cmd_log_level    (const std::vector<std::string>& args);
    void cmd_clear_metrics();
    void cmd_ping         (const std::vector<std::string>& args);
    void cmd_traceroute   (const std::vector<std::string>& args);
    void cmd_simulate     (const std::vector<std::string>& args);
    void cmd_help         ();

    // ── Format helpers ───────────────────────────────────────────────────
    static std::string fmt_elapsed(std::chrono::steady_clock::time_point t);
    static std::string center(const std::string& s, int w);
    static std::string ljust (const std::string& s, int w);
    static std::string rjust (const std::string& s, int w);
};
