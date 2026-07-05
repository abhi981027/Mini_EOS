#pragma once

// ─── Link-State Advertisement data structure ──────────────────────────────────
//
// An LSA describes one router's directly-connected links.
// Wire fields carried inside a MsgType::LSA message:
//
//   LSA_ORIG  = <originator node ID>
//   LSA_SEQ   = <uint32, monotonically increasing per originator>
//   LSA_AGE   = <seconds since generation, incremented on each hop>
//   LSA_LINKS = <id:cost,id:cost,...>   comma-separated adjacency list
//
// The standard message FROM/TO/SEQ fields carry the hop-level sender/receiver
// and a per-message seq (for transport dedup); they are separate from LSA_SEQ.

#include "../network/message.hpp"

#include <string>
#include <vector>
#include <chrono>
#include <sstream>
#include <stdexcept>

// ─── LSA link ────────────────────────────────────────────────────────────────
struct LSALink {
    std::string neighbor_id;
    int         cost = 1;
};

// ─── LSA entry ────────────────────────────────────────────────────────────────
struct LSAEntry {
    std::string           originator_id;
    uint32_t              seq_num   = 0;
    uint32_t              age_secs  = 0;        // hop-incremented TTL-like field
    std::vector<LSALink>  links;

    // Wall-clock time this entry was installed / refreshed in the LSDB
    std::chrono::steady_clock::time_point installed_at{};

    // ── Build a message from this LSA ───────────────────────────────────
    Message to_message(const std::string& from_id,
                       const std::string& to_id = "") const
    {
        Message m;
        m.type      = MsgType::LSA;
        m.from_node = from_id;
        m.to_node   = to_id;
        m.seq_num   = seq_num;   // convenience duplicate for transport layer

        m.set("LSA_ORIG",  originator_id);
        m.set("LSA_SEQ",   std::to_string(seq_num));
        m.set("LSA_AGE",   std::to_string(age_secs));

        std::ostringstream ls;
        for (size_t i = 0; i < links.size(); ++i) {
            if (i) ls << ',';
            ls << links[i].neighbor_id << ':' << links[i].cost;
        }
        m.set("LSA_LINKS", ls.str());
        return m;
    }

    // ── Parse an LSA from a received message ────────────────────────────
    static LSAEntry from_message(const Message& msg)
    {
        LSAEntry e;
        e.originator_id = msg.get("LSA_ORIG");
        if (e.originator_id.empty())
            throw std::runtime_error("LSA missing LSA_ORIG");

        const std::string& seq_s = msg.get("LSA_SEQ");
        const std::string& age_s = msg.get("LSA_AGE");
        if (!seq_s.empty()) e.seq_num  = static_cast<uint32_t>(std::stoul(seq_s));
        if (!age_s.empty()) e.age_secs = static_cast<uint32_t>(std::stoul(age_s));

        // Parse LSA_LINKS = "B:1,C:5,D:3"
        const std::string& links_s = msg.get("LSA_LINKS");
        if (!links_s.empty()) {
            std::istringstream ss(links_s);
            std::string token;
            while (std::getline(ss, token, ',')) {
                auto colon = token.find(':');
                if (colon == std::string::npos) continue;
                LSALink lk;
                lk.neighbor_id = token.substr(0, colon);
                lk.cost        = std::stoi(token.substr(colon + 1));
                e.links.push_back(std::move(lk));
            }
        }

        e.installed_at = std::chrono::steady_clock::now();
        return e;
    }
};

// ─── Max LSA age (seconds) before entry is considered stale ──────────────────
static constexpr uint32_t LSA_MAX_AGE = 3600;
