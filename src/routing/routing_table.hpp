#pragma once

#include "dijkstra.hpp"
#include "adjacency_list.hpp"
#include "../../include/logger.hpp"

#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <optional>

// ─── Route entry (public API — still string-keyed for CLI/wire compat) ────────
struct RouteEntry {
    std::string dest;
    std::string next_hop;
    int         cost = 0;
};

// ─── Routing table ────────────────────────────────────────────────────────────
// install() takes the AdjacencyList (for name→NodeId mapping) and the
// integer-indexed SPT from dijkstra(); converts to string-keyed map once.
// Lookups stay O(1) with string keys.

class RoutingTable {
public:
    // Rebuild from SPF result. `own_name` is excluded (no self-route).
    void install(const std::string&          own_name,
                 const AdjacencyList&        g,
                 const std::vector<SptEntry>& spt);

    std::optional<RouteEntry> lookup(const std::string& dest_id) const;
    std::vector<RouteEntry>   all_routes() const;
    void                      dump() const;

private:
    mutable std::mutex                          mutex_;
    std::unordered_map<std::string, RouteEntry> table_;
};
