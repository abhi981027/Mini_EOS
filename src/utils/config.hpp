#pragma once

#include <string>
#include <vector>
#include <stdexcept>

// ─── Topology configuration ──────────────────────────────────────────────────

struct NodeConfig {
    std::string id;
    std::string host = "127.0.0.1";  // default localhost
    int         port = 0;
};

struct LinkConfig {
    std::string from;
    std::string to;
    int         cost = 1;
};

struct TopologyConfig {
    std::vector<NodeConfig> nodes;
    std::vector<LinkConfig> links;

    // Load from a topology.json file. Throws std::runtime_error on failure.
    static TopologyConfig load(const std::string& filename);

    // Lookup a node by ID. Returns nullptr if not found.
    const NodeConfig* find_node(const std::string& id) const;

    // Return all neighbour IDs of a given node
    std::vector<std::string> neighbors_of(const std::string& id) const;
};
