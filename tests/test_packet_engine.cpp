// ─── Unit tests: RingBuffer + Packet + PacketEngine ──────────────────────────
//
// Build:
//   cl.exe /std:c++17 /EHsc /Iinclude /Isrc ^
//     tests\test_packet_engine.cpp ^
//     src\switch\packet_engine.cpp src\network\message.cpp ^
//     src\routing\routing_table.cpp src\routing\dijkstra.cpp ws2_32.lib /nologo

#include "platform.hpp"
#include "logger.hpp"
#include "switch/ring_buffer.hpp"
#include "switch/packet.hpp"
#include "switch/packet_engine.hpp"
#include "routing/routing_table.hpp"

#include <cassert>
#include <iostream>
#include <thread>
#include <vector>
#include <atomic>
#include <chrono>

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
                  << "  expected=" << (b) << " got=" << (a) << "\n"; \
        ++g_fails; \
    } \
} while(0)

// ─── RingBuffer tests ─────────────────────────────────────────────────────────

void test_ring_basic() {
    RingBuffer<int, 4> rb;

    CHECK(rb.empty());
    CHECK(!rb.full());

    CHECK(rb.try_push(1));
    CHECK(rb.try_push(2));
    CHECK(rb.try_push(3));
    CHECK(!rb.empty());

    int v;
    CHECK(rb.try_pop(v));  CHECK_EQ(v, 1);
    CHECK(rb.try_pop(v));  CHECK_EQ(v, 2);
    CHECK(rb.try_pop(v));  CHECK_EQ(v, 3);
    CHECK(rb.empty());

    // Pop from empty
    CHECK(!rb.try_pop(v));
}

void test_ring_full() {
    RingBuffer<int, 4> rb;
    CHECK(rb.try_push(10));
    CHECK(rb.try_push(20));
    CHECK(rb.try_push(30));
    CHECK(rb.try_push(40));  // size=4, full
    // One more must fail
    CHECK(!rb.try_push(50));

    int v;
    CHECK(rb.try_pop(v)); CHECK_EQ(v, 10);
    // Now there's space
    CHECK(rb.try_push(50));
}

void test_ring_wrap() {
    RingBuffer<int, 4> rb;
    // Fill and drain multiple times to exercise wrap-around
    for (int round = 0; round < 8; ++round) {
        for (int i = 0; i < 4; ++i) CHECK(rb.try_push(i));
        for (int i = 0; i < 4; ++i) {
            int v;
            CHECK(rb.try_pop(v));
            CHECK_EQ(v, i);
        }
    }
}

void test_ring_mpmc_concurrent() {
    // 4 producers, 4 consumers, 10 000 items each
    constexpr size_t N_PROD     = 4;
    constexpr size_t N_CONS     = 4;
    constexpr size_t ITEMS_EACH = 10000;
    constexpr size_t TOTAL      = N_PROD * ITEMS_EACH;

    RingBuffer<int, 1024> rb;
    std::atomic<size_t> produced{ 0 };
    std::atomic<size_t> consumed{ 0 };
    std::atomic<bool>   done_producing{ false };

    std::vector<std::thread> prods, cons;

    for (size_t p = 0; p < N_PROD; ++p) {
        prods.emplace_back([&]{
            for (size_t i = 0; i < ITEMS_EACH; ++i) {
                while (!rb.try_push(1))
                    std::this_thread::yield();
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (size_t c = 0; c < N_CONS; ++c) {
        cons.emplace_back([&]{
            int v;
            while (consumed.load(std::memory_order_relaxed) < TOTAL ||
                   !done_producing.load()) {
                if (rb.try_pop(v))
                    consumed.fetch_add(1, std::memory_order_relaxed);
                else
                    std::this_thread::yield();
            }
        });
    }

    for (auto& t : prods) t.join();
    done_producing.store(true);
    for (auto& t : cons) t.join();

    CHECK_EQ(produced.load(), TOTAL);
    CHECK_EQ(consumed.load(), TOTAL);
}

// ─── Packet wire round-trip ───────────────────────────────────────────────────

void test_packet_wire_roundtrip() {
    Packet p;
    p.src_node  = "NodeA";
    p.dst_node  = "NodeD";
    p.ttl       = 30;
    p.packet_id = 42;
    p.payload   = "hello phase4";
    p.created_us = Packet::now_us();

    Message m  = p.to_message("NodeB", "NodeC");
    Packet  p2 = Packet::from_message(m);

    CHECK_EQ(p2.src_node,  std::string("NodeA"));
    CHECK_EQ(p2.dst_node,  std::string("NodeD"));
    CHECK_EQ(static_cast<int>(p2.ttl), 30);
    CHECK_EQ(p2.packet_id, 42u);
    CHECK_EQ(p2.payload,   std::string("hello phase4"));
    CHECK(p2.created_us > 0);
}

// ─── PacketEngine forwarding ──────────────────────────────────────────────────

// Build a minimal RoutingTable with one route using new AdjacencyList API
static std::shared_ptr<RoutingTable> make_rib(
    const std::string& own,
    const std::string& dst,
    const std::string& via,
    int cost)
{
    AdjacencyList g(3);
    NodeId id_own = g.add_node(own);
    NodeId id_via = g.add_node(via);
    NodeId id_dst = g.add_node(dst);
    g.add_undirected(id_own, id_via, 1);      // own → via (direct link)
    g.add_undirected(id_via, id_dst, cost);   // via → dst

    auto spt = dijkstra(id_own, g);

    auto rib = std::make_shared<RoutingTable>();
    rib->install(own, g, spt);
    return rib;
}

void test_engine_forward() {
    std::atomic<int>    fwd_count{ 0 };
    std::string         last_next_hop;
    std::atomic<int>    deliver_count{ 0 };
    std::atomic<int>    drop_ttl{ 0 };
    std::atomic<int>    drop_no_route{ 0 };

    auto rib = make_rib("B", "D", "C", 3);

    PacketEngine eng(
        "B",
        [&](const std::string& dst) -> std::optional<RouteEntry> {
            return rib->lookup(dst);
        },
        [&](const std::string& nh, const Message&) -> bool {
            last_next_hop = nh;
            fwd_count.fetch_add(1, std::memory_order_relaxed);
            return true;
        },
        [&](const Packet&) {
            deliver_count.fetch_add(1, std::memory_order_relaxed);
        },
        /*num_workers=*/1
    );
    eng.start();

    // Case 1: Forward packet B→D (next hop = C)
    {
        Packet p;
        p.src_node   = "A"; p.dst_node = "D"; p.ttl = 10;
        p.packet_id  = 1;   p.created_us = Packet::now_us();
        Message m = p.to_message("A", "B");
        eng.inject(m);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(fwd_count.load(), 1);
    CHECK_EQ(last_next_hop, std::string("C"));

    // Case 2: Deliver locally (dst == "B")
    {
        Packet p;
        p.src_node   = "A"; p.dst_node = "B"; p.ttl = 5;
        p.packet_id  = 2;   p.created_us = Packet::now_us();
        Message m = p.to_message("A", "B");
        eng.inject(m);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(deliver_count.load(), 1);

    // Case 3: TTL = 0 → drop
    {
        Packet p;
        p.src_node   = "A"; p.dst_node = "D"; p.ttl = 0;
        p.packet_id  = 3;   p.created_us = Packet::now_us();
        Message m = p.to_message("A", "B");
        eng.inject(m);
    }

    // Case 4: No route → drop
    {
        Packet p;
        p.src_node   = "A"; p.dst_node = "NOWHERE"; p.ttl = 10;
        p.packet_id  = 4;   p.created_us = Packet::now_us();
        Message m = p.to_message("A", "B");
        eng.inject(m);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    eng.stop();

    auto s = eng.stats();
    CHECK_EQ(static_cast<int>(s.forwarded),        1);
    CHECK_EQ(static_cast<int>(s.delivered),        1);
    CHECK_EQ(static_cast<int>(s.dropped_ttl),      1);
    CHECK_EQ(static_cast<int>(s.dropped_no_route), 1);
}

void test_engine_ttl_decrement() {
    // Packet should arrive at next-hop with TTL - 1
    std::atomic<uint8_t> observed_ttl{ 0 };

    auto rib = make_rib("R1", "R3", "R2", 2);

    PacketEngine eng(
        "R1",
        [&](const std::string& dst) { return rib->lookup(dst); },
        [&](const std::string&, const Message& msg) -> bool {
            // Decode the forwarded message to inspect the TTL
            try {
                Packet p = Packet::from_message(msg);
                observed_ttl.store(p.ttl, std::memory_order_relaxed);
            } catch (...) {}
            return true;
        },
        nullptr,
        /*num_workers=*/1
    );
    eng.start();

    Packet p;
    p.src_node  = "R1"; p.dst_node = "R3"; p.ttl = 20;
    p.packet_id = 99;   p.created_us = Packet::now_us();
    eng.originate("R3", "ttl-test", 20);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    eng.stop();

    CHECK_EQ(static_cast<int>(observed_ttl.load()), 19);  // decremented by 1
}

void test_engine_queue_full_backpressure() {
    // Fill the queue completely — subsequent pushes should increment drop counter
    size_t cap = PacketEngine::QUEUE_SIZE;

    PacketEngine eng(
        "X",
        [](const std::string&) -> std::optional<RouteEntry> { return std::nullopt; },
        [](const std::string&, const Message&) -> bool { return true; },
        nullptr,
        /*num_workers=*/1
    );
    // Do NOT start — workers won't drain, so we can overflow the queue

    // Inject cap+10 packets; last 10 should be dropped
    for (size_t i = 0; i < cap + 10; ++i) {
        Packet p;
        p.src_node  = "A"; p.dst_node = "NOWHERE"; p.ttl = 5;
        p.packet_id = static_cast<uint32_t>(i); p.created_us = 0;
        Message m = p.to_message("A", "X");
        eng.inject(m);
    }

    auto s = eng.stats();
    CHECK(s.dropped_queue_full >= 1);
    CHECK(s.injected == cap + 10);
}

void test_engine_originate_multi() {
    // Originate 100 packets, verify all forwarded
    std::atomic<int> fwd{ 0 };
    auto rib = make_rib("A", "Z", "B", 1);

    PacketEngine eng(
        "A",
        [&](const std::string& dst) { return rib->lookup(dst); },
        [&](const std::string&, const Message&) -> bool {
            fwd.fetch_add(1, std::memory_order_relaxed);
            return true;
        },
        nullptr,
        /*num_workers=*/2
    );
    eng.start();

    for (int i = 0; i < 100; ++i)
        eng.originate("Z", "payload-" + std::to_string(i));

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    eng.stop();

    CHECK_EQ(fwd.load(), 100);
}

// ─── Main ────────────────────────────────────────────────────────────────────
int main() {
    Logger::instance().set_min_level(LogLevel::kError);
    init_sockets();

    test_ring_basic();
    test_ring_full();
    test_ring_wrap();
    test_ring_mpmc_concurrent();
    test_packet_wire_roundtrip();
    test_engine_forward();
    test_engine_ttl_decrement();
    test_engine_queue_full_backpressure();
    test_engine_originate_multi();

    std::cout << g_tests - g_fails << "/" << g_tests << " tests passed\n";
    cleanup_sockets();
    return g_fails > 0 ? 1 : 0;
}
