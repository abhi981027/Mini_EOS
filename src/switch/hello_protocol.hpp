#pragma once

// ─── HelloProtocol ────────────────────────────────────────────────────────────
// Stateless helper: builds and parses Hello messages.
// Owns no threads — called by Node / NeighborManager.
//
// Hello wire fields (on top of standard TYPE/FROM/TO/SEQ):
//   HELLO_INT  = <ms>          sender's hello interval
//   DEAD_INT   = <ms>          sender's dead interval
//   NEIGHBORS  = A,B,C         comma-separated list of nodes sender currently
//                              has in INIT or TWO_WAY state — used for 2WAY check

#include "../network/message.hpp"
#include <string>
#include <vector>

struct HelloParams {
    int                      hello_interval_ms = 3000;
    int                      dead_interval_ms  = 12000;
    std::vector<std::string> known_neighbors;  // nodes we have heard from
};

struct HelloInfo {
    int                      hello_interval_ms = 0;
    int                      dead_interval_ms  = 0;
    std::vector<std::string> neighbors;        // nodes the sender lists
};

class HelloProtocol {
public:
    // Build a HELLO message from this node to a specific dest (or broadcast "").
    static Message build_hello(const std::string& from_id,
                               const std::string& to_id,
                               uint32_t           seq,
                               const HelloParams& params);

    // Parse HELLO-specific fields from an already-deserialized message.
    static HelloInfo parse_hello(const Message& msg);

    // Returns true if `our_id` appears in the hello's NEIGHBORS list.
    // This is the 2WAY detection check.
    static bool lists_us(const HelloInfo& info, const std::string& our_id);
};
