#include "routing_table.hpp"

#include <limits>

void RoutingTable::install(const std::string&          own_name,
                           const AdjacencyList&        g,
                           const std::vector<SptEntry>& spt)
{
    std::unordered_map<std::string, RouteEntry> new_table;
    new_table.reserve(g.num_nodes());

    for (NodeId id = 0; id < static_cast<NodeId>(g.num_nodes()); ++id) {
        if (spt[id].cost == std::numeric_limits<int>::max()) continue; // unreachable
        if (spt[id].next_hop == INVALID_NODE)                 continue;

        const std::string& dest = g.names[id];
        if (dest == own_name) continue;   // no self-route

        const std::string& nh_name = g.names[spt[id].next_hop];

        RouteEntry re;
        re.dest     = dest;
        re.next_hop = nh_name;
        re.cost     = spt[id].cost;
        new_table[dest] = re;
    }

    std::lock_guard<std::mutex> lk(mutex_);
    table_ = std::move(new_table);
}

std::optional<RouteEntry> RoutingTable::lookup(const std::string& dest_id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = table_.find(dest_id);
    if (it == table_.end()) return std::nullopt;
    return it->second;
}

std::vector<RouteEntry> RoutingTable::all_routes() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<RouteEntry> result;
    result.reserve(table_.size());
    for (const auto& kv : table_)
        result.push_back(kv.second);
    return result;
}

void RoutingTable::dump() const {
    std::lock_guard<std::mutex> lk(mutex_);
    LOG_INFO("RIB", "Routing table (" << table_.size() << " entries):");
    for (const auto& kv : table_) {
        const RouteEntry& r = kv.second;
        LOG_INFO("RIB", "  " << r.dest
                              << " via " << r.next_hop
                              << " cost=" << r.cost);
    }
}
