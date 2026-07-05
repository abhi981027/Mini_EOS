#pragma once

// ─── FailureManager ───────────────────────────────────────────────────────────
//
// Tracks injected failures so Node and its subsystems can consult it.
// Pure state — no threads, no sockets.  Owners (Node) react to state changes.
//
// Failure modes:
//
//   Link down (admin-down):
//     – TCPClient stops reconnecting to the peer
//     – hello_loop skips the peer
//     – NeighborManager::force_down() drives FSM to DOWN immediately
//     – regenerate_own_lsa() removes the peer from the link list
//     – Remote node: dead timer fires → marks us DOWN → regenerates its LSA
//
//   Node crash:
//     – All hellos suppressed (node goes silent)
//     – All LSA generation suppressed
//     – All links stay TCP-connected but no protocol traffic
//     – Remote nodes: dead timers fire → all adjacencies DOWN
//
//   Recovery (link or node):
//     – Clear admin-down flags
//     – TCPClient resumes reconnect loop
//     – hello_loop resumes → TWO_WAY re-established → LSA regenerated

#include <string>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <atomic>
#include <chrono>

struct FailureEvent {
    enum class Type { LINK_DOWN, LINK_UP, NODE_CRASH, NODE_RECOVERY };
    Type        type;
    std::string peer_id;    // empty for node-level events
    std::chrono::steady_clock::time_point when;
};

class FailureManager {
public:
    // ── Link-level failures ──────────────────────────────────────────────
    void inject_link_down(const std::string& peer_id);
    void inject_link_up  (const std::string& peer_id);

    // ── Node-level failures ──────────────────────────────────────────────
    void inject_node_crash();
    void inject_node_recovery();

    // ── Queries (called on every hello tick — must be lock-free fast) ────
    bool is_link_down(const std::string& peer_id) const;
    bool is_crashed()  const { return crashed_.load(std::memory_order_relaxed); }
    bool any_failure() const {
        if (crashed_.load(std::memory_order_relaxed)) return true;
        std::lock_guard<std::mutex> lk(mutex_);
        return !down_links_.empty();
    }

    std::vector<std::string>  downed_links() const;
    std::vector<FailureEvent> event_log()    const;

private:
    std::atomic<bool>              crashed_{ false };
    mutable std::mutex             mutex_;
    std::unordered_set<std::string> down_links_;
    std::vector<FailureEvent>       events_;

    void record(FailureEvent::Type t, const std::string& peer = "");
};
