#include "hello_protocol.hpp"

#include <sstream>
#include <algorithm>

Message HelloProtocol::build_hello(const std::string& from_id,
                                   const std::string& to_id,
                                   uint32_t           seq,
                                   const HelloParams& params)
{
    Message m;
    m.type      = MsgType::HELLO;
    m.from_node = from_id;
    m.to_node   = to_id;
    m.seq_num   = seq;

    m.set("HELLO_INT", std::to_string(params.hello_interval_ms));
    m.set("DEAD_INT",  std::to_string(params.dead_interval_ms));

    // Build comma-separated neighbor list
    std::ostringstream nbrs;
    for (size_t i = 0; i < params.known_neighbors.size(); ++i) {
        if (i) nbrs << ',';
        nbrs << params.known_neighbors[i];
    }
    m.set("NEIGHBORS", nbrs.str());

    return m;
}

HelloInfo HelloProtocol::parse_hello(const Message& msg) {
    HelloInfo info;

    const std::string& hi = msg.get("HELLO_INT");
    const std::string& di = msg.get("DEAD_INT");
    if (!hi.empty()) info.hello_interval_ms = std::stoi(hi);
    if (!di.empty()) info.dead_interval_ms  = std::stoi(di);

    // Parse comma-separated NEIGHBORS field
    const std::string& nbrs = msg.get("NEIGHBORS");
    if (!nbrs.empty()) {
        std::istringstream ss(nbrs);
        std::string token;
        while (std::getline(ss, token, ',')) {
            if (!token.empty()) info.neighbors.push_back(token);
        }
    }
    return info;
}

bool HelloProtocol::lists_us(const HelloInfo& info, const std::string& our_id) {
    return std::find(info.neighbors.begin(), info.neighbors.end(), our_id)
           != info.neighbors.end();
}
