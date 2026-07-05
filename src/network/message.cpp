#include "message.hpp"
#include "../../include/platform.hpp"

#include <sstream>
#include <stdexcept>
#include <cstring>

// ─── Serialization ───────────────────────────────────────────────────────────

std::string Message::serialize_body() const {
    std::ostringstream out;
    out << "TYPE="  << msg_type_str(type) << '\n'
        << "FROM="  << from_node          << '\n'
        << "TO="    << to_node            << '\n'
        << "SEQ="   << seq_num            << '\n';
    for (const auto& kv : fields)
        out << kv.first << '=' << kv.second << '\n';
    return out.str();
}

std::string Message::serialize() const {
    std::string body   = serialize_body();
    uint32_t    net_len = hton32(static_cast<uint32_t>(body.size()));

    std::string frame;
    frame.resize(4 + body.size());
    std::memcpy(&frame[0], &net_len, 4);
    std::memcpy(&frame[4], body.data(), body.size());
    return frame;
}

// ─── Deserialization ─────────────────────────────────────────────────────────

Message Message::deserialize_body(const std::string& body) {
    Message msg;
    std::istringstream in(body);
    std::string line;

    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        if      (key == "TYPE") msg.type      = msg_type_from_str(val);
        else if (key == "FROM") msg.from_node = val;
        else if (key == "TO")   msg.to_node   = val;
        else if (key == "SEQ")  msg.seq_num   = static_cast<uint32_t>(std::stoul(val));
        else                    msg.fields[key] = val;
    }
    return msg;
}
