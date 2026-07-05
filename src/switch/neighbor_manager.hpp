#pragma once

#include "adjacency_event.hpp"
#include "hello_protocol.hpp"
#include "../network/message.hpp"
#include "../../include/logger.hpp"

#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>

// ─── Per-neighbor record ──────────────────────────────────────────────────────
struct NeighborRecord {
    std::string id;
    AdjState    state = AdjState::DOWN;

    // Hello parameters learned from the peer
    int  peer_hello_int_ms = 3000;
    int  peer_dead_int_ms  = 12000;

    uint32_t last_seq     = 0;
    bool     first_hello  = true;   // used to skip seq check on first message

    std::chrono::steady_clock::time_point last_hello_time{};

    // Derived: when will the dead timer fire?
    std::chrono::steady_clock::time_point dead_deadline() const {
        return last_hello_time + std::chrono::milliseconds(peer_dead_int_ms);
    }
};

// ─── NeighborManager ─────────────────────────────────────────────────────────
// Owns the neighbour table and adjacency FSM.
// Receives Hello messages from Node, fires AdjacencyEvent callbacks.
// Runs a single watchdog thread to detect dead-timer expiry.
class NeighborManager {
public:
    explicit NeighborManager(std::string own_id, int hello_interval_ms = 3000);
    ~NeighborManager();

    // ── Lifecycle ────────────────────────────────────────────────────────────
    void start();
    void stop();

    // ── Event subscription ───────────────────────────────────────────────────
    // Multiple subscribers may register (one per subsystem: LSDB, CLI, etc.)
    void subscribe(AdjacencyCallback cb);

    // ── Hello processing ─────────────────────────────────────────────────────
    // Called by Node whenever a HELLO message arrives.
    void on_hello_received(const Message& msg);

    // ── Explicit failure injection ───────────────────────────────────────────
    // Drives peer to DOWN immediately, bypassing the dead timer.
    // Fires NEIGHBOR_DOWN callback. Used by simulate_link_down / simulate_crash.
    void force_down(const std::string& peer_id);

    // Drive all non-DOWN neighbors to DOWN (node crash simulation).
    void force_all_down();

    // ── State queries ────────────────────────────────────────────────────────
    std::vector<NeighborRecord> snapshot() const;
    AdjState                    state_of(const std::string& id) const;

    // Return IDs of all neighbors currently in TWO_WAY
    std::vector<std::string>    two_way_neighbors() const;

    // Return the HelloParams to embed in outgoing Hellos (includes known neighbors)
    HelloParams build_hello_params() const;

    // ── Configuration ────────────────────────────────────────────────────────
    int hello_interval_ms() const { return hello_interval_ms_; }
    int dead_interval_ms()  const { return hello_interval_ms_ * 4; }

private:
    std::string own_id_;
    int         hello_interval_ms_;

    mutable std::mutex                          table_mutex_;
    std::unordered_map<std::string, NeighborRecord> table_;

    std::vector<AdjacencyCallback> subscribers_;
    mutable std::mutex             sub_mutex_;

    std::atomic<bool> running_{ false };
    std::thread       watchdog_thread_;

    static constexpr int WATCHDOG_TICK_MS = 500;

    void watchdog_loop();

    // Mutates rec.state and appends an event to `pending` — does NOT fire callbacks.
    // Caller must hold table_mutex_ and fire pending events after releasing it.
    void transition(NeighborRecord& rec, AdjState new_state,
                    std::vector<AdjacencyEvent>& pending);

    void fire_events(const std::vector<AdjacencyEvent>& events);
    void emit(const AdjacencyEvent& ev);
};
