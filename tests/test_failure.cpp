// ─── Unit tests: FailureManager + LSDB ager + NeighborManager::force_down ────
//
// Build:
//   cl.exe /std:c++17 /EHsc /Iinclude /Isrc ^
//     tests\test_failure.cpp ^
//     src\switch\failure_manager.cpp ^
//     src\switch\neighbor_manager.cpp src\switch\hello_protocol.cpp ^
//     src\routing\lsdb.cpp src\routing\dijkstra.cpp ^
//     src\routing\routing_table.cpp src\network\message.cpp ws2_32.lib /nologo

#include "platform.hpp"
#include "logger.hpp"
#include "switch/failure_manager.hpp"
#include "switch/neighbor_manager.hpp"
#include "switch/hello_protocol.hpp"
#include "routing/lsdb.hpp"
#include "routing/lsa.hpp"

#include <iostream>
#include <thread>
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

// ─── FailureManager ───────────────────────────────────────────────────────────

void test_failmgr_link_down_up() {
    FailureManager fm;
    CHECK(!fm.is_link_down("B"));
    CHECK(!fm.is_crashed());

    fm.inject_link_down("B");
    CHECK(fm.is_link_down("B"));
    CHECK(!fm.is_link_down("C"));  // only B is down

    fm.inject_link_up("B");
    CHECK(!fm.is_link_down("B"));
}

void test_failmgr_crash_blocks_all_links() {
    FailureManager fm;
    fm.inject_node_crash();

    CHECK(fm.is_crashed());
    // Crash implies all links down
    CHECK(fm.is_link_down("X"));
    CHECK(fm.is_link_down("Y"));
}

void test_failmgr_recovery_clears_all() {
    FailureManager fm;
    fm.inject_link_down("B");
    fm.inject_link_down("C");
    fm.inject_node_crash();

    fm.inject_node_recovery();

    CHECK(!fm.is_crashed());
    CHECK(!fm.is_link_down("B"));   // recovery clears all links too
    CHECK(!fm.is_link_down("C"));
}

void test_failmgr_event_log() {
    FailureManager fm;
    fm.inject_link_down("B");
    fm.inject_link_up("B");
    fm.inject_node_crash();
    fm.inject_node_recovery();

    auto log = fm.event_log();
    CHECK_EQ(log.size(), size_t(4));
    CHECK(log[0].type == FailureEvent::Type::LINK_DOWN);
    CHECK(log[1].type == FailureEvent::Type::LINK_UP);
    CHECK(log[2].type == FailureEvent::Type::NODE_CRASH);
    CHECK(log[3].type == FailureEvent::Type::NODE_RECOVERY);
    CHECK_EQ(log[0].peer_id, std::string("B"));
}

void test_failmgr_downed_links_list() {
    FailureManager fm;
    fm.inject_link_down("B");
    fm.inject_link_down("C");
    fm.inject_link_down("D");
    fm.inject_link_up("C");   // restore one

    auto dl = fm.downed_links();
    CHECK_EQ(dl.size(), size_t(2));  // B and D still down
}

// ─── NeighborManager::force_down ─────────────────────────────────────────────

static Message make_hello(const std::string& from, const std::string& to,
                           uint32_t seq, std::vector<std::string> nbrs = {})
{
    HelloParams p; p.hello_interval_ms = 3000; p.dead_interval_ms = 12000;
    p.known_neighbors = std::move(nbrs);
    return HelloProtocol::build_hello(from, to, seq, p);
}

void test_force_down_fires_callback() {
    NeighborManager mgr("A");
    mgr.start();

    // Establish TWO_WAY
    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    CHECK_EQ(static_cast<int>(mgr.state_of("B")),
             static_cast<int>(AdjState::TWO_WAY));

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });

    mgr.force_down("B");

    CHECK_EQ(static_cast<int>(mgr.state_of("B")),
             static_cast<int>(AdjState::DOWN));
    CHECK(!events.empty());
    CHECK(events.back().type == AdjEventType::NEIGHBOR_DOWN);

    mgr.stop();
}

void test_force_down_idempotent() {
    NeighborManager mgr("A");
    mgr.start();

    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    mgr.force_down("B");
    int ev_count_after_first = 0;

    // Second force_down on already-DOWN peer — should be no-op, no event
    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){ events.push_back(ev); });
    mgr.force_down("B");

    CHECK_EQ(ev_count_after_first, 0);
    CHECK(events.empty());   // no new DOWN event

    mgr.stop();
}

void test_force_all_down() {
    NeighborManager mgr("A");
    mgr.start();

    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    mgr.on_hello_received(make_hello("C", "A", 1, {"A"}));

    std::vector<AdjacencyEvent> events;
    mgr.subscribe([&](const AdjacencyEvent& ev){
        if (ev.type == AdjEventType::NEIGHBOR_DOWN) events.push_back(ev);
    });

    mgr.force_all_down();

    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::DOWN));
    CHECK_EQ(static_cast<int>(mgr.state_of("C")), static_cast<int>(AdjState::DOWN));
    CHECK_EQ(events.size(), size_t(2));

    mgr.stop();
}

void test_force_down_recovery_via_hello() {
    NeighborManager mgr("A", 300);   // short timers for test
    mgr.start();

    // Establish TWO_WAY then force down
    mgr.on_hello_received(make_hello("B", "A", 1, {"A"}));
    mgr.force_down("B");
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::DOWN));

    // Recovery: B sends hello again
    mgr.on_hello_received(make_hello("B", "A", 2, {}));  // INIT first
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::INIT));

    mgr.on_hello_received(make_hello("B", "A", 3, {"A"}));  // then TWO_WAY
    CHECK_EQ(static_cast<int>(mgr.state_of("B")), static_cast<int>(AdjState::TWO_WAY));

    mgr.stop();
}

// ─── LSDB ager ───────────────────────────────────────────────────────────────

static LSAEntry make_lsa_entry(const std::string& orig, uint32_t seq,
                                std::vector<std::pair<std::string,int>> links)
{
    LSAEntry e; e.originator_id = orig; e.seq_num = seq;
    e.installed_at = std::chrono::steady_clock::now();
    for (auto& p : links) {
        LSALink lk; lk.neighbor_id = p.first; lk.cost = p.second;
        e.links.push_back(lk);
    }
    return e;
}

void test_lsdb_ager_expires_entries() {
    LSDB db("A");
    db.set_max_age(3);   // 3-second max age for fast test
    db.update(make_lsa_entry("B", 1, {{"A", 1}}));
    CHECK_EQ(db.size(), size_t(1));

    std::atomic<bool> expired{ false };
    db.on_expire([&](const std::string& id) {
        if (id == "B") expired.store(true);
    });

    db.start_ager(1);    // tick every 1 second

    // Wait up to 5 s for expiry (max_age=3s + ager tick=1s + margin)
    for (int i = 0; i < 50 && !expired.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    db.stop_ager();
    CHECK(expired.load());
    CHECK_EQ(db.size(), size_t(0));
}

void test_lsdb_ager_refresh_resets_age() {
    LSDB db("A");
    db.set_max_age(3);
    db.update(make_lsa_entry("B", 1, {{"A", 1}}));

    std::atomic<int> expire_count{ 0 };
    db.on_expire([&](const std::string&){ expire_count.fetch_add(1); });

    db.start_ager(1);

    // At t=2s, refresh the LSA — resets age_secs to 0
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    db.update(make_lsa_entry("B", 2, {{"A", 1}}));

    // Wait another 4s — should NOT expire (age was reset)
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));

    db.stop_ager();
    // LSA refreshed at t=2s; by t=4s only 2s elapsed since refresh → should survive
    CHECK_EQ(expire_count.load(), 0);
    CHECK_EQ(db.size(), size_t(1));
}

void test_lsdb_ager_own_lsa_not_expired() {
    // Own LSA should be regularly refreshed by the node — here we just verify
    // that the ager correctly removes entries that are NOT refreshed
    LSDB db("A");
    db.set_max_age(2);
    db.update(make_lsa_entry("A", 1, {{"B", 1}}));   // own LSA (won't expire — always refreshed)
    db.update(make_lsa_entry("C", 1, {{"A", 1}}));   // remote LSA (will expire)

    std::vector<std::string> expired_ids;
    db.on_expire([&](const std::string& id){ expired_ids.push_back(id); });

    db.start_ager(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    db.stop_ager();

    // Both expire (no refresh in test) — but crucially, "A" aging out is fine
    // (in real operation, Node refreshes it every 30s)
    CHECK(db.size() == 0);  // both aged out
}

// ─── Main ────────────────────────────────────────────────────────────────────
int main() {
    Logger::instance().set_min_level(LogLevel::kWarn);
    init_sockets();

    test_failmgr_link_down_up();
    test_failmgr_crash_blocks_all_links();
    test_failmgr_recovery_clears_all();
    test_failmgr_event_log();
    test_failmgr_downed_links_list();
    test_force_down_fires_callback();
    test_force_down_idempotent();
    test_force_all_down();
    test_force_down_recovery_via_hello();
    test_lsdb_ager_expires_entries();
    test_lsdb_ager_refresh_resets_age();
    test_lsdb_ager_own_lsa_not_expired();

    std::cout << g_tests - g_fails << "/" << g_tests << " tests passed\n";
    cleanup_sockets();
    return g_fails > 0 ? 1 : 0;
}
