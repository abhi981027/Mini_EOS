#include "config.hpp"
#include "json_parser.hpp"

#include <fstream>
#include <sstream>
#include <algorithm>

TopologyConfig TopologyConfig::load(const std::string& filename) {
    std::ifstream f(filename);
    if (!f.is_open())
        throw std::runtime_error("Cannot open topology file: " + filename);

    std::ostringstream buf;
    buf << f.rdbuf();
    std::string src = buf.str();

    JsonValue root = JsonParser::parse(src);
    if (!root.is_object())
        throw std::runtime_error("topology.json: root must be an object");

    TopologyConfig cfg;

    // ── nodes ─────────────────────────────────────────────────────────────
    if (root.has("nodes")) {
        for (const auto& n : root["nodes"].as_array()) {
            NodeConfig nc;
            nc.id   = n["id"].as_string();
            nc.port = n["port"].as_int();
            if (n.has("host")) nc.host = n["host"].as_string();
            cfg.nodes.push_back(std::move(nc));
        }
    }

    // ── links ─────────────────────────────────────────────────────────────
    if (root.has("links")) {
        for (const auto& l : root["links"].as_array()) {
            LinkConfig lc;
            lc.from = l["from"].as_string();
            lc.to   = l["to"].as_string();
            lc.cost = l.has("cost") ? l["cost"].as_int() : 1;
            cfg.links.push_back(std::move(lc));
        }
    }

    return cfg;
}

const NodeConfig* TopologyConfig::find_node(const std::string& id) const {
    for (const auto& n : nodes)
        if (n.id == id) return &n;
    return nullptr;
}

std::vector<std::string> TopologyConfig::neighbors_of(const std::string& id) const {
    std::vector<std::string> result;
    for (const auto& l : links) {
        if (l.from == id) result.push_back(l.to);
        if (l.to   == id) result.push_back(l.from);  // treat links as bidirectional
    }
    return result;
}
