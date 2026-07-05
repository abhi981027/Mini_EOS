#pragma once

// ─── Link-State Database ──────────────────────────────────────────────────────
//
// Scalability improvements vs. Phase 3:
//
//   shared_mutex:
//     Reads (build_adjacency_list, snapshot, get) take a shared (reader) lock —
//     concurrent reads never block each other. Writes (update) take an exclusive
//     lock. At 10k nodes, CLI/stats queries no longer stall during convergence.
//
//   build_adjacency_list() — O(N·D) instead of O(N·D²):
//     Phase 3 searched each peer's link list linearly to verify mutual adjacency.
//     New: one pass builds a flat unordered_set<uint64_t> of all (u,v) pairs;
//     second pass checks set membership in O(1). Total: O(N·D).
//
//   reserve():
//     entries_ pre-reserved at construction for expected_nodes (default 64,
//     doubled as needed). Avoids rehash storms when flooding 10k LSAs.

#include "lsa.hpp"
#include "adjacency_list.hpp"
#include "../../include/logger.hpp"

#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <shared_mutex>   // C++17
#include <mutex>
#include <functional>
#include <cstdint>

class LSDB {
public:
    enum class UpdateResult { NEWER, SAME, OLDER };

    explicit LSDB(std::string own_id, size_t expected_nodes = 64);

    // ── Core write ───────────────────────────────────────────────────────
    // Takes exclusive lock. Fires on_change callbacks AFTER releasing it.
    UpdateResult update(const LSAEntry& entry);

    // ── Reads (shared lock — concurrent reads OK) ─────────────────────────
    bool          has     (const std::string& id) const;
    LSAEntry      get     (const std::string& id) const;
    std::vector<LSAEntry> snapshot() const;
    size_t        size()  const;
    void          dump()  const;

    // ── Graph export — O(N·D) with hash-set mutual-link check ────────────
    AdjacencyList build_adjacency_list() const;

    // ── Callbacks (fired outside all locks) ──────────────────────────────
    using ChangeCallback = std::function<void(const LSAEntry&)>;
    using ExpireCallback = std::function<void(const std::string& originator_id)>;

    void on_change(ChangeCallback cb);   // called when a NEWER LSA is installed
    void on_expire(ExpireCallback  cb);  // called when an LSA is aged out

    // ── LSA ager ─────────────────────────────────────────────────────────
    // Increments age_secs each tick; removes entries at lsa_max_age_.
    void start_ager(int tick_s = 1);
    void stop_ager();

    // Override max age (useful for tests with short intervals)
    void set_max_age(uint32_t seconds) { lsa_max_age_ = seconds; }

private:
    std::string  own_id_;
    uint32_t     lsa_max_age_ = LSA_MAX_AGE;

    mutable std::shared_mutex                      mutex_;   // readers share; writer exclusive
    std::unordered_map<std::string, LSAEntry>      entries_;

    mutable std::mutex             cb_mutex_;
    std::vector<ChangeCallback>    change_cbs_;
    std::vector<ExpireCallback>    expire_cbs_;

    std::atomic<bool> ager_running_{ false };
    std::thread       ager_thread_;

    void emit_change(const LSAEntry& e);
    void emit_expire(const std::string& originator_id);
    void ager_loop(int tick_s);
};
