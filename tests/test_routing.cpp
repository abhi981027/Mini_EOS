// ─── Unit tests: Dijkstra + LSDB + RoutingTable ──────────────────────────────
//
// Build:
//   cl.exe /std:c++17 /EHsc /Iinclude /Isrc ^
//     tests\test_routing.cpp ^
//     src\routing\dijkstra.cpp src\routing\lsdb.cpp ^
//     src\routing\routing_table.cpp src\network\message.cpp ws2_32.lib /nologo

#include "platform.hpp"
#include "logger.hpp"
#include "routing/adjacency_list.hpp"
#include "routing/dijkstra.hpp"
#include "routing/lsdb.hpp"
#include "routing/routing_table.hpp"
#include "routing/lsa.hpp"

#include <cassert>
#include <iostream>
#include <algorithm>
#include <limits>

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

// ─── AdjacencyList helpers ────────────────────────────────────────────────────

// Topology: A-B:1, B-C:2, A-C:5, C-D:1
static AdjacencyList make_test_graph() {
    AdjacencyList g(4);
    NodeId A = g.add_node("A"), B = g.add_node("B");
    NodeId C = g.add_node("C"), D = g.add_node("D");
    g.add_undirected(A, B, 1);
    g.add_undirected(B, C, 2);
    g.add_undirected(A, C, 5);
    g.add_undirected(C, D, 1);
    return g;
}

// ─── Dijkstra tests ───────────────────────────────────────────────────────────

void test_dijkstra_shortest_paths() {
    auto g   = make_test_graph();
    NodeId A = g.lookup("A");
    auto spt = dijkstra(A, g);

    // A→A: cost 0
    CHECK_EQ(spt[g.lookup("A")].cost, 0);

    // A→B: direct, cost 1, next_hop B
    CHECK_EQ(spt[g.lookup("B")].cost, 1);
    CHECK_EQ(g.names[spt[g.lookup("B")].next_hop], std::string("B"));

    // A→C: via B (1+2=3), not direct (5)
    CHECK_EQ(spt[g.lookup("C")].cost, 3);
    CHECK_EQ(g.names[spt[g.lookup("C")].next_hop], std::string("B"));

    // A→D: A→B→C→D = 4
    CHECK_EQ(spt[g.lookup("D")].cost, 4);
    CHECK_EQ(g.names[spt[g.lookup("D")].next_hop], std::string("B"));
}

void test_dijkstra_direct_neighbor_preference() {
    AdjacencyList g(3);
    NodeId S = g.add_node("S");
    NodeId X = g.add_node("X");
    NodeId Y = g.add_node("Y");
    g.add_undirected(S, X, 10);
    g.add_undirected(S, Y, 2);
    g.add_undirected(Y, X, 3);

    auto spt = dijkstra(S, g);
    // S→X: S→Y→X = 5, cheaper than S→X:10
    CHECK_EQ(spt[X].cost, 5);
    CHECK_EQ(g.names[spt[X].next_hop], std::string("Y"));
}

void test_dijkstra_unreachable() {
    AdjacencyList g(3);
    NodeId A = g.add_node("A");
    NodeId B = g.add_node("B");
    NodeId C = g.add_node("C");  // isolated
    g.add_undirected(A, B, 1);
    (void)C;

    auto spt = dijkstra(A, g);
    CHECK_EQ(spt[B].cost, 1);
    CHECK(spt[C].cost == std::numeric_limits<int>::max());
    CHECK(spt[C].next_hop == INVALID_NODE);
}

void test_dijkstra_single_node() {
    AdjacencyList g(1);
    NodeId A = g.add_node("A");
    auto spt = dijkstra(A, g);
    CHECK_EQ(spt[A].cost, 0);
}

void test_dijkstra_large_ring() {
    // Ring of 1000 nodes: cost to opposite = 500
    const int N = 1000;
    AdjacencyList g(static_cast<size_t>(N));
    for (int i = 0; i < N; ++i)
        g.add_node("N" + std::to_string(i));
    for (int i = 0; i < N; ++i)
        g.add_undirected(static_cast<NodeId>(i),
                         static_cast<NodeId>((i + 1) % N), 1);

    auto spt = dijkstra(0, g);
    // Opposite node (N/2) should be reachable at cost N/2
    CHECK_EQ(spt[N / 2].cost, N / 2);
    // Node N-1 is reachable at cost 1 (direct neighbour on the ring)
    CHECK_EQ(spt[N - 1].cost, 1);
}

// ─── LSDB tests ──────────────────────────────────────────────────────────────

static LSAEntry make_lsa(const std::string& orig, uint32_t seq,
                          std::vector<std::pair<std::string,int>> links)
{
    LSAEntry e;
    e.originator_id = orig;
    e.seq_num       = seq;
    e.installed_at  = std::chrono::steady_clock::now();
    for (auto& p : links) {
        LSALink lk; lk.neighbor_id = p.first; lk.cost = p.second;
        e.links.push_back(lk);
    }
    return e;
}

void test_lsdb_update_newer() {
    LSDB db("A");
    auto r = db.update(make_lsa("B", 1, {{"A",1},{"C",2}}));
    CHECK_EQ(static_cast<int>(r), static_cast<int>(LSDB::UpdateResult::NEWER));
    CHECK_EQ(db.size(), size_t(1));
}

void test_lsdb_update_duplicate() {
    LSDB db("A");
    db.update(make_lsa("B", 5, {{"A",1}}));
    auto r = db.update(make_lsa("B", 5, {{"A",1}}));
    CHECK_EQ(static_cast<int>(r), static_cast<int>(LSDB::UpdateResult::SAME));
}

void test_lsdb_update_older() {
    LSDB db("A");
    db.update(make_lsa("B", 10, {{"A",1}}));
    auto r = db.update(make_lsa("B", 8, {{"A",1}}));
    CHECK_EQ(static_cast<int>(r), static_cast<int>(LSDB::UpdateResult::OLDER));
}

void test_lsdb_build_graph_mutual_only() {
    LSDB db("A");
    db.update(make_lsa("A", 1, {{"B",1},{"C",5}}));
    db.update(make_lsa("B", 1, {{"A",1},{"C",2}}));
    // C does NOT list A — so A-C link excluded
    db.update(make_lsa("C", 1, {{"B",2},{"D",1}}));
    db.update(make_lsa("D", 1, {{"C",1}}));

    AdjacencyList g = db.build_adjacency_list();

    NodeId A = g.lookup("A"), B = g.lookup("B");
    NodeId C = g.lookup("C");

    // A-B mutual → present
    CHECK(A != INVALID_NODE && B != INVALID_NODE);
    bool ab_found = false;
    for (auto [v, _] : g.adj[A]) if (v == B) ab_found = true;
    CHECK(ab_found);

    // A-C not mutual (C doesn't list A) → absent
    bool ac_found = false;
    for (auto [v, _] : g.adj[A]) if (v == C) ac_found = true;
    CHECK(!ac_found);

    // B-C mutual → present
    bool bc_found = false;
    for (auto [v, _] : g.adj[B]) if (v == C) bc_found = true;
    CHECK(bc_found);
}

void test_lsdb_on_change_callback() {
    LSDB db("A");
    int fired = 0;
    db.on_change([&](const LSAEntry&){ ++fired; });

    db.update(make_lsa("B", 1, {{"A",1}}));   // NEWER
    db.update(make_lsa("B", 1, {{"A",1}}));   // SAME — no fire
    db.update(make_lsa("B", 2, {{"A",1}}));   // NEWER
    CHECK_EQ(fired, 2);
}

// ─── Full pipeline: LSDB → Dijkstra → RoutingTable ───────────────────────────

void test_full_routing_pipeline() {
    LSDB db("A");
    db.update(make_lsa("A", 1, {{"B",1},{"C",5}}));
    db.update(make_lsa("B", 1, {{"A",1},{"C",2}}));
    db.update(make_lsa("C", 1, {{"A",5},{"B",2},{"D",1}}));
    db.update(make_lsa("D", 1, {{"C",1}}));

    AdjacencyList g   = db.build_adjacency_list();
    NodeId        src = g.lookup("A");
    auto          spt = dijkstra(src, g);

    RoutingTable rib;
    rib.install("A", g, spt);

    auto r_b = rib.lookup("B");
    auto r_c = rib.lookup("C");
    auto r_d = rib.lookup("D");

    CHECK(r_b.has_value());
    CHECK_EQ(r_b->next_hop, std::string("B"));
    CHECK_EQ(r_b->cost,     1);

    CHECK(r_c.has_value());
    CHECK_EQ(r_c->next_hop, std::string("B"));
    CHECK_EQ(r_c->cost,     3);   // via B, not A-C:5

    CHECK(r_d.has_value());
    CHECK_EQ(r_d->next_hop, std::string("B"));
    CHECK_EQ(r_d->cost,     4);

    CHECK(!rib.lookup("A").has_value());   // no self-route
}

void test_lsa_wire_round_trip() {
    LSAEntry e;
    e.originator_id = "R1";
    e.seq_num       = 77;
    e.age_secs      = 3;
    e.links = {{"R2", 10}, {"R3", 5}, {"R4", 1}};

    Message  m  = e.to_message("R1", "R2");
    LSAEntry e2 = LSAEntry::from_message(m);

    CHECK_EQ(e2.originator_id, std::string("R1"));
    CHECK_EQ(e2.seq_num,  77u);
    CHECK_EQ(e2.age_secs, 3u);
    CHECK_EQ(e2.links.size(), size_t(3));

    bool found_r3 = false;
    for (auto& lk : e2.links)
        if (lk.neighbor_id == "R3" && lk.cost == 5) found_r3 = true;
    CHECK(found_r3);
}

void test_shared_mutex_concurrent_reads() {
    // Multiple threads reading LSDB simultaneously — should not deadlock
    LSDB db("X");
    for (int i = 0; i < 50; ++i)
        db.update(make_lsa("N" + std::to_string(i), 1, {{"N0", i+1}}));

    std::atomic<int> read_count{ 0 };
    std::vector<std::thread> readers;
    for (int t = 0; t < 8; ++t) {
        readers.emplace_back([&]{
            for (int r = 0; r < 100; ++r) {
                auto snap = db.snapshot();
                (void)snap;
                read_count.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : readers) t.join();
    CHECK_EQ(read_count.load(), 800);
}

// ─── Main ────────────────────────────────────────────────────────────────────
int main() {
    Logger::instance().set_min_level(LogLevel::kError);
    init_sockets();

    test_dijkstra_shortest_paths();
    test_dijkstra_direct_neighbor_preference();
    test_dijkstra_unreachable();
    test_dijkstra_single_node();
    test_dijkstra_large_ring();
    test_lsdb_update_newer();
    test_lsdb_update_duplicate();
    test_lsdb_update_older();
    test_lsdb_build_graph_mutual_only();
    test_lsdb_on_change_callback();
    test_full_routing_pipeline();
    test_lsa_wire_round_trip();
    test_shared_mutex_concurrent_reads();

    std::cout << g_tests - g_fails << "/" << g_tests << " tests passed\n";
    cleanup_sockets();
    return g_fails > 0 ? 1 : 0;
}
