#pragma once

// ─── Integer-indexed adjacency list ──────────────────────────────────────────
//
// Replaces `unordered_map<string, unordered_map<string, int>>` (Graph) as the
// input type for Dijkstra.
//
// Why this matters at 10k nodes
// ──────────────────────────────
// Old Graph:  40k edge relaxations × 2 string-hash lookups × ~10 ns each ≈ 0.8 ms
//             just in hashing, before any pointer chasing.
// New AdjList: same relaxations × integer index + pointer offset ≈ 0.05 ms.
//
// Additional wins:
//   • Priority queue holds `pair<int, NodeId>` (8 bytes) instead of
//     `pair<int, string>` (8 + 32 bytes heap) → fits L1 cache.
//   • SPT result is `vector<SptEntry>` (contiguous) not a hash map.
//   • build_adjacency_list() is O(N·D) not O(N·D²) — see LSDB.

#include <string>
#include <vector>
#include <unordered_map>
#include <cstdint>
#include <limits>

using NodeId = uint32_t;
static constexpr NodeId INVALID_NODE = std::numeric_limits<NodeId>::max();

// ─── AdjacencyList ────────────────────────────────────────────────────────────
struct AdjacencyList {
    // Bidirectional name ↔ NodeId mapping (local to this instance, rebuilt each SPF)
    std::vector<std::string>               names;      // names[id] → node name
    std::unordered_map<std::string, NodeId> index;     // name → id

    // adj[u] = [ (v, cost), ... ]
    std::vector<std::vector<std::pair<NodeId, int>>> adj;

    AdjacencyList() = default;

    // Pre-size for known node count (avoid reallocations at 10k nodes)
    explicit AdjacencyList(size_t expected_nodes) {
        names.reserve(expected_nodes);
        index.reserve(expected_nodes);
        adj.reserve(expected_nodes);
    }

    // Register a node; idempotent — returns existing ID if already present
    NodeId add_node(const std::string& name) {
        auto it = index.find(name);
        if (it != index.end()) return it->second;
        NodeId id = static_cast<NodeId>(names.size());
        names.push_back(name);
        index[name] = id;
        adj.emplace_back();   // empty adjacency list for new node
        return id;
    }

    // Add a directed edge u → v with given cost
    void add_edge(NodeId u, NodeId v, int cost) {
        adj[u].emplace_back(v, cost);
    }

    // Add undirected edge (both directions)
    void add_undirected(NodeId u, NodeId v, int cost) {
        adj[u].emplace_back(v, cost);
        adj[v].emplace_back(u, cost);
    }

    NodeId lookup(const std::string& name) const {
        auto it = index.find(name);
        return (it != index.end()) ? it->second : INVALID_NODE;
    }

    size_t num_nodes() const { return names.size(); }
    bool   empty()     const { return names.empty(); }
};
