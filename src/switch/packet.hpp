#pragma once

// ─── Packet structure ─────────────────────────────────────────────────────────
//
// Wire fields carried inside a MsgType::DATA message:
//
//   PKT_SRC     = <originating node ID>        (constant across all hops)
//   PKT_DST     = <final destination node ID>  (constant across all hops)
//   PKT_TTL     = <uint8, decremented each hop>
//   PKT_ID      = <uint32, monotone per source — for tracing>
//   PKT_PAYLOAD = <arbitrary string>
//   PKT_CREATED = <microseconds since steady_clock epoch — for latency>
//
// The standard FROM/TO fields carry the current-hop sender/receiver and change
// at each router exactly like an IP router's MAC rewrite.

#include "../network/message.hpp"

#include <string>
#include <chrono>
#include <sstream>
#include <stdexcept>

// ─── Packet ───────────────────────────────────────────────────────────────────
struct Packet {
    std::string src_node;           // original source (constant)
    std::string dst_node;           // final destination (constant)
    uint8_t     ttl        = 64;
    uint32_t    packet_id  = 0;
    std::string payload;

    // Wall-clock creation time embedded in every packet for latency measurement.
    // Uses steady_clock microseconds since process start (avoids system-clock skew).
    int64_t     created_us = 0;     // microseconds

    // ── Wire encode ──────────────────────────────────────────────────────
    Message to_message(const std::string& from_node,
                       const std::string& to_node) const
    {
        Message m;
        m.type      = MsgType::DATA;
        m.from_node = from_node;
        m.to_node   = to_node;
        m.seq_num   = packet_id;

        m.set("PKT_SRC",     src_node);
        m.set("PKT_DST",     dst_node);
        m.set("PKT_TTL",     std::to_string(static_cast<int>(ttl)));
        m.set("PKT_ID",      std::to_string(packet_id));
        m.set("PKT_PAYLOAD", payload);
        m.set("PKT_CREATED", std::to_string(created_us));
        return m;
    }

    // ── Wire decode ──────────────────────────────────────────────────────
    static Packet from_message(const Message& m)
    {
        Packet p;
        p.src_node  = m.get("PKT_SRC");
        p.dst_node  = m.get("PKT_DST");
        p.payload   = m.get("PKT_PAYLOAD");

        const std::string& ttl_s = m.get("PKT_TTL");
        const std::string& id_s  = m.get("PKT_ID");
        const std::string& cr_s  = m.get("PKT_CREATED");

        if (!ttl_s.empty()) p.ttl       = static_cast<uint8_t>(std::stoi(ttl_s));
        if (!id_s.empty())  p.packet_id = static_cast<uint32_t>(std::stoul(id_s));
        if (!cr_s.empty())  p.created_us = std::stoll(cr_s);

        if (p.src_node.empty() || p.dst_node.empty())
            throw std::runtime_error("Packet missing PKT_SRC or PKT_DST");

        return p;
    }

    // ── Helpers ──────────────────────────────────────────────────────────
    static int64_t now_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    int64_t age_us() const {
        return now_us() - created_us;
    }
};
