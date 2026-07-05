// ─── Unit test: NeighborManager FSM and HelloProtocol ────────────────────���────
// Exercises: DOWN→INIT→TWO_WAY, dead timer expiry, duplicate seq rejection,
// 2WAY→INIT on bidirectionality loss, and hello parsing round-trip.
//
// Build:
//   cl.exe /std:c++17 /EHsc /Iinclude /Isrc ^
//     tests\test_neighbor_fsm.cpp ^
//     src\switch\neighbor_manager.cpp src\switch\hello_protocol.cpp ^
//     src\network\message.cpp ws2_32.lib

#include "platform.hpp"
#include "logger.hpp"
#include "switch/neighbor_manager.hpp"
#include "switch/hello_protocol.hpp"

#include <cassert>
#include <iostream>
#include <thread>
#include <atomic>

static int g_tests = 0, g_fails = 0;

#define CHECK(expr) do { \
    ++g_tests; \
    if (!(expr)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << "  (" #expr ")\n"; \
        ++g_fails; \
    } \
} while(0)

#define CHECK_EQ(a, b) do { \
    ++g_tests; \
    if ((a) != (b)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << "  [" << (a) << "] != [" << (b) << "]\n"; \
        ++g_fails; \
    } \
} while(0)

// ── Helper: build a Hello from `from` listing `neighbors` ────────────────────
static Message make_hello(const std::string& from,
                           const std::string& to,
                           uint32_t seq,
                           std::vector<std::string> nbrs = {})
{
    HelloParams p;
    p.hello_interval_ms = 3000;
    p.dead_interval_ms  = 12000;
    p.known_neighbors   = std::move(nbrs);
    return HelloProtocol::build_hello(from, to, seq, p);
}

// ─── Test: HelloProtocol build/parse round-trip ──────────────────────────────
void test_hello_round_trip() {
    HelloParams p;
    p.hello_interval_ms = 5000;
    p.dead_interval_ms  = 20000;
    p.known_neighbors   = {"B", "C", "D"};

    Message m = HelloProtocol::build_hello("A", "B", 42, p);
    CHECK_EQ(static_cast<int>(m.type), static_cast<int>(MsgType::HELLO));
    CHECK_EQ(m.from_node, std::string("A"));
    CHECK_EQ(m.seq_num, 42u);

    // Serialize → deserialize
    Message m2 = Message::deserialize_body(m.serialize_body());
    HelloInfo info = HelloProtocol::parse_hello(m2);

    CHECK_EQ(info.hello_interval_ms, 5000);
    CHECK_EQ(info.dead_interval_ms,  20000);
    CHECK_EQ(info.neighbors.size(), size_t(3));
    CHECK(HelloProtocol::lists_us(info, "B"));
    CHECK(HelloProtocol::lists_us(info, "C"));
    CHECK(!HelloProtocol::lists_us(info, "E"));
}

// ─── Test: DOWN → INIT → TWO_WAY ─────────────────────────────────────────────
void test_fsm_basic_progression() {
    NeighborManager mgr("A");
    mgr.start();

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });

    // Step 1: B sends hello but doesn't list A yet → DOWN→INIT
    mgr.on_hello_received(make_hello("B", "A", 1));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::INIT));
    CHECK(!events.empty());
    CHECK_EQ(static_cast<int>(events.back().type), static_cast<int>(AdjEventType::NEIGHBOR_INIT));

    // Step 2: B sends hello listing A → INIT→TWO_WAY
    mgr.on_hello_received(make_hello("B", "A", 2, {"A"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));
    CHECK_EQ(static_cast<int>(events.back().type), static_cast<int>(AdjEventType::NEIGHBOR_UP));

    // Step 3: TWO_WAY neighbors list
    auto tw = mgr.two_way_neighbors();
    CHECK(std::find(tw.begin(), tw.end(), "B") != tw.end());

    mgr.stop();
}

// ─── Test: DOWN → TWO_WAY in one step (first hello already lists us) ─────────
void test_fsm_direct_to_two_way() {
    NeighborManager mgr("A");
    mgr.start();

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });

    mgr.on_hello_received(make_hello("C", "A", 1, {"A", "D"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("C")), static_cast<int>(AdjState::TWO_WAY));
    // Should have emitted NEIGHBOR_UP, possibly also NEIGHBOR_INIT depending on impl
    bool saw_up = false;
    for (auto& e : events)
        if (e.type == AdjEventType::NEIGHBOR_UP) saw_up = true;
    CHECK(saw_up);

    mgr.stop();
}

// ─── Test: Bidirectionality loss (TWO_WAY → INIT) ────────────────────────────
void test_fsm_two_way_to_init() {
    NeighborManager mgr("A");
    mgr.start();

    // Establish TWO_WAY
    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });

    // B stops listing A
    mgr.on_hello_received(make_hello("B", "A", 2, {}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::INIT));
    CHECK(!events.empty());
    CHECK_EQ(static_cast<int>(events.back().type), static_cast<int>(AdjEventType::NEIGHBOR_INIT));

    mgr.stop();
}

// ─── Test: Duplicate sequence number rejected ─────────────────────────────────
void test_duplicate_seq_rejected() {
    NeighborManager mgr("A");
    mgr.start();

    mgr.on_hello_received(make_hello("B", "A", 5, {"A"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });

    // Send exact same seq again — should be ignored, no state change
    mgr.on_hello_received(make_hello("B", "A", 5, {"A"}));
    CHECK(events.empty());   // no FSM event fired
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));

    mgr.stop();
}

// ─── Test: build_hello_params includes non-DOWN neighbors ────────────────────
void test_build_hello_params() {
    NeighborManager mgr("A");
    mgr.start();

    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));  // TWO_WAY
    mgr.on_hello_received(make_hello("C", "A", 1, {}));     // INIT

    HelloParams p = mgr.build_hello_params();
    // Both B (TWO_WAY) and C (INIT) should appear in neighbor list
    CHECK(std::find(p.known_neighbors.begin(), p.known_neighbors.end(), "B")
          != p.known_neighbors.end());
    CHECK(std::find(p.known_neighbors.begin(), p.known_neighbors.end(), "C")
          != p.known_neighbors.end());

    mgr.stop();
}

// ─── Test: Dead timer expiry drives state to DOWN ─────────────────────────────
void test_dead_timer_expiry() {
    // Use a very short hello interval so dead = 4×hello = 400ms
    NeighborManager mgr("A", /*hello_interval_ms=*/100);
    mgr.start();

    std::atomic<bool> saw_down{ false };
    mgr.subscribe([&](const AdjacencyEvent& ev){
        if (ev.type == AdjEventType::NEIGHBOR_DOWN) saw_down.store(true);
    });

    // Establish TWO_WAY
    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));

    // Wait longer than dead interval (400ms) + watchdog tick (500ms) + margin
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));

    CHECK(saw_down.load());
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::DOWN));

    mgr.stop();
}

// ─── Main ────────────────────────────────────────────────────────────────────
int main() {
    Logger::instance().set_min_level(LogLevel::kWarn);  // quiet during tests

    init_sockets();

    test_hello_round_trip();
    test_fsm_basic_progression();
    test_fsm_direct_to_two_way();
    test_fsm_two_way_to_init();
    test_duplicate_seq_rejected();
    test_build_hello_params();
    test_dead_timer_expiry();

    std::cout << g_tests - g_fails << "/" << g_tests << " tests passed\n";
    cleanup_sockets();
    return g_fails > 0 ? 1 : 0;
}
