#include "dijkstra.hpp"

#include <queue>
#include <utility>

// ─── Integer-indexed Dijkstra ─────────────────────────────────────────────────

std::vector<SptEntry> dijkstra(NodeId source, const AdjacencyList& g) {
    const size_t N = g.num_nodes();
    std::vector<SptEntry> dist(N);   // all cost = INT_MAX, next_hop = INVALID_NODE

    if (source >= N) return dist;

    dist[source].cost     = 0;
    dist[source].next_hop = source;  // sentinel

    // Min-heap: (cost, NodeId) — 8 bytes per entry, fits in cache
    using Entry = std::pair<int, NodeId>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> pq;
    pq.push({0, source});

    while (!pq.empty()) {
        auto [d, u] = pq.top();
        pq.pop();

        if (d > dist[u].cost) continue;   // stale entry

        for (auto [v, w] : g.adj[u]) {
            // Guard against overflow on INT_MAX nodes (unreachable predecessors)
            if (dist[u].cost == std::numeric_limits<int>::max()) continue;

            int new_cost = dist[u].cost + w;
            if (new_cost < dist[v].cost) {
                dist[v].cost = new_cost;
                // First-hop propagation: direct neighbours get themselves;
                // all others inherit their predecessor's first-hop.
                dist[v].next_hop = (u == source) ? v : dist[u].next_hop;
                pq.push({new_cost, v});
            }
        }
    }

    return dist;
}

// ─── String-keyed wrapper ─────────────────────────────────────────────────────

std::unordered_map<std::string, SptEntry>
dijkstra_str(const std::string& source_name, const AdjacencyList& g) {
    NodeId src = g.lookup(source_name);
    std::unordered_map<std::string, SptEntry> result;

    if (src == INVALID_NODE) return result;

    auto raw = dijkstra(src, g);

    result.reserve(g.num_nodes());
    for (NodeId id = 0; id < static_cast<NodeId>(g.num_nodes()); ++id) {
        if (raw[id].cost == std::numeric_limits<int>::max()) continue;  // unreachable
        result[g.names[id]] = raw[id];
    }
    return result;
}
