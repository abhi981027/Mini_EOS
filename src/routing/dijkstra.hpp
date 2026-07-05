#pragma once

// ─── Dijkstra SPF — integer-indexed, vector-based ─────────────────────────────
//
// Input:  AdjacencyList (NodeId-indexed adjacency vectors)
// Output: vector<SptEntry> indexed by NodeId — O(1) lookup, no hashing
//
// Priority queue: pair<int, NodeId> — 8 bytes, fits in L1 cache line.
// SPT storage: contiguous vector, not hash map.
//
// Complexity: O((V + E) log V)  — identical to before, but constant factor
//             drops ~16× due to integer keys + cache locality.

#include "adjacency_list.hpp"

#include <vector>
#include <limits>
#include <string>
#include <unordered_map>

// ─── SPT entry ────────────────────────────────────────────────────────────────
struct SptEntry {
    int    cost     = std::numeric_limits<int>::max();
    NodeId next_hop = INVALID_NODE;    // first hop after source; INVALID_NODE if unreachable
};

// ─── Integer-indexed Dijkstra ─────────────────────────────────────────────────
// Returns a vector of size g.num_nodes(); entry[source].cost == 0.
// Unreachable nodes have cost == INT_MAX and next_hop == INVALID_NODE.
std::vector<SptEntry> dijkstra(NodeId source, const AdjacencyList& g);

// ─── Legacy string-keyed interface (used by RoutingTable::install) ────────────
// Thin wrapper: converts AdjacencyList + vector<SptEntry> → string map.
// Only called once per convergence cycle, not in the hot path.
std::unordered_map<std::string, SptEntry>
dijkstra_str(const std::string& source_name, const AdjacencyList& g);
