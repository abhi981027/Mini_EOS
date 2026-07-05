#pragma once

#include <string>
#include <map>
#include <cstdint>
#include <stdexcept>

// ─── Message types (grows as phases progress) ────────────────────────────────
enum class MsgType : uint8_t {
    HANDSHAKE   = 0,  // first msg on a new connection — identifies sender
    HELLO       = 1,  // periodic keepalive / neighbour discovery
    HELLO_ACK   = 2,  // response to HELLO
    LSA         = 3,  // Link-State Advertisement  (Phase 3)
    DATA        = 4,  // forwarded data packet      (Phase 5)
    CTRL        = 5,  // generic control message
    UNKNOWN     = 255
};

inline const char* msg_type_str(MsgType t) {
    switch (t) {
        case MsgType::HANDSHAKE: return "HANDSHAKE";
        case MsgType::HELLO:     return "HELLO";
        case MsgType::HELLO_ACK: return "HELLO_ACK";
        case MsgType::LSA:       return "LSA";
        case MsgType::DATA:      return "DATA";
        case MsgType::CTRL:      return "CTRL";
        default:                 return "UNKNOWN";
    }
}

// ─── Wire message ─────────────────────────────────────────────────────────────
// Wire format:
//   [4-byte uint32 big-endian body length][body]
//
// Body — plain text, one field per line:
//   TYPE=HELLO
//   FROM=A
//   TO=B
//   SEQ=42
//   <additional key=value pairs>
//
// Keeping it human-readable makes debugging trivial.

struct Message {
    MsgType     type      = MsgType::UNKNOWN;
    std::string from_node;
    std::string to_node;
    uint32_t    seq_num   = 0;

    // Additional payload fields (e.g., LSA data, packet contents)
    std::map<std::string, std::string> fields;

    // Convenience accessor
    const std::string& get(const std::string& key) const {
        auto it = fields.find(key);
        if (it == fields.end()) {
            static std::string empty;
            return empty;
        }
        return it->second;
    }
    bool has(const std::string& key) const { return fields.count(key) > 0; }
    void set(const std::string& key, const std::string& val) { fields[key] = val; }

    // ── Serialization ────────────────────────────────────────────────────────

    // Returns the raw body (without length prefix).
    std::string serialize_body() const;

    // Returns the full framed message (4-byte length + body).
    std::string serialize() const;

    // Parse a body string (without length prefix).
    static Message deserialize_body(const std::string& body);
};

inline MsgType msg_type_from_str(const std::string& s) {
    if (s == "HANDSHAKE") return MsgType::HANDSHAKE;
    if (s == "HELLO")     return MsgType::HELLO;
    if (s == "HELLO_ACK") return MsgType::HELLO_ACK;
    if (s == "LSA")       return MsgType::LSA;
    if (s == "DATA")      return MsgType::DATA;
    if (s == "CTRL")      return MsgType::CTRL;
    return MsgType::UNKNOWN;
}
