// ─── Unit test: message serialize / deserialize round-trip ───────────────────
// Build and run:
//   g++ -std=c++17 -I../include -I../src test_message.cpp ../src/network/message.cpp -o test_message
//   ./test_message

#include "../src/network/message.hpp"
#include "../include/platform.hpp"

#include <cassert>
#include <iostream>
#include <cstring>

static int g_tests = 0, g_fails = 0;

#define ASSERT_EQ(a, b) do { \
    ++g_tests; \
    if ((a) != (b)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << "  expected [" << (b) << "] got [" << (a) << "]\n"; \
        ++g_fails; \
    } \
} while(0)

#define ASSERT_TRUE(x) do { \
    ++g_tests; \
    if (!(x)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #x " is false\n"; \
        ++g_fails; \
    } \
} while(0)

// ─── Tests ───────────────────────────────────────────────────────────────────

void test_body_round_trip() {
    Message m;
    m.type      = MsgType::HELLO;
    m.from_node = "NodeA";
    m.to_node   = "NodeB";
    m.seq_num   = 42;
    m.set("COST", "5");
    m.set("EXTRA", "hello world");

    std::string body = m.serialize_body();
    Message m2 = Message::deserialize_body(body);

    ASSERT_EQ(static_cast<int>(m2.type),  static_cast<int>(MsgType::HELLO));
    ASSERT_EQ(m2.from_node, std::string("NodeA"));
    ASSERT_EQ(m2.to_node,   std::string("NodeB"));
    ASSERT_EQ(m2.seq_num,   42u);
    ASSERT_EQ(m2.get("COST"),  std::string("5"));
    ASSERT_EQ(m2.get("EXTRA"), std::string("hello world"));
}

void test_framed_message() {
    Message m;
    m.type      = MsgType::HANDSHAKE;
    m.from_node = "X";
    m.to_node   = "Y";
    m.seq_num   = 0;

    std::string frame = m.serialize();

    // First 4 bytes should be the big-endian body length
    uint32_t net_len;
    std::memcpy(&net_len, frame.data(), 4);
    uint32_t body_len = ntoh32(net_len);
    ASSERT_EQ(frame.size(), static_cast<size_t>(4 + body_len));

    // Body should round-trip
    std::string body = frame.substr(4);
    Message m2 = Message::deserialize_body(body);
    ASSERT_EQ(static_cast<int>(m2.type), static_cast<int>(MsgType::HANDSHAKE));
    ASSERT_EQ(m2.from_node, std::string("X"));
}

void test_unknown_type() {
    std::string body = "TYPE=BOGUS\nFROM=A\nTO=B\nSEQ=1\n";
    Message m = Message::deserialize_body(body);
    ASSERT_EQ(static_cast<int>(m.type), static_cast<int>(MsgType::UNKNOWN));
}

void test_extra_fields() {
    Message m;
    m.type      = MsgType::LSA;
    m.from_node = "R1";
    m.to_node   = "";
    m.seq_num   = 99;
    m.set("LSID",    "R1");
    m.set("LINK_R2", "3");
    m.set("LINK_R3", "7");

    std::string body = m.serialize_body();
    Message m2 = Message::deserialize_body(body);
    ASSERT_EQ(m2.get("LSID"),    std::string("R1"));
    ASSERT_EQ(m2.get("LINK_R2"), std::string("3"));
    ASSERT_EQ(m2.get("LINK_R3"), std::string("7"));
    ASSERT_TRUE(!m2.has("NONEXISTENT"));
}

// ─── Main ────────────────────────────────────────────────────────────────────
int main() {
    init_sockets();   // needed for ntohl on Windows

    test_body_round_trip();
    test_framed_message();
    test_unknown_type();
    test_extra_fields();

    std::cout << g_tests - g_fails << "/" << g_tests << " tests passed\n";
    cleanup_sockets();
    return g_fails > 0 ? 1 : 0;
}
