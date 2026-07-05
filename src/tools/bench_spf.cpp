// ─── SPF convergence benchmark ────────────────────────────────────────────────
//
// Generates synthetic topologies of varying sizes and measures:
//   • LSDB::build_adjacency_list()  (graph construction time)
//   • dijkstra()                    (SPF computation time)
//   • RoutingTable::install()       (RIB install time)
//   • Total convergence time        (sum of above)
//
// Topology: sparse random graph, avg degree ~4 (realistic for a datacenter spine)
//
// Build:
//   cl.exe /std:c++17 /EHsc /O2 /Iinclude /Isrc ^
//     src\tools\bench_spf.cpp ^
//     src\routing\dijkstra.cpp src\routing\lsdb.cpp ^
//     src\routing\routing_table.cpp src\network\message.cpp ws2_32.lib /nologo
//
// Run:
//   bench_spf.exe [max_nodes]     (default: 10000)

#include "platform.hpp"
#include "logger.hpp"
#include "routing/lsdb.hpp"
#include "routing/dijkstra.hpp"
#include "routing/routing_table.hpp"
#include "routing/lsa.hpp"

#include <iostream>
#include <iomanip>
#include <chrono>
#include <random>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdlib>

using Clock = std::chrono::steady_clock;
using us_t  = std::chrono::microseconds;

static int64_t us_since(Clock::time_point t0) {
    return std::chrono::duration_cast<us_t>(Clock::now() - t0).count();
}

// ─── Topology generator ───────────────────────────────────────────────────────
// Sparse random graph: ring backbone + random shortcuts to reach avg degree ~4.

struct Edge { int a, b, cost; };

static std::vector<Edge> generate_topology(int N, int seed = 42) {
    std::mt19937 rng(static_cast<uint32_t>(seed));
    std::uniform_int_distribution<int> cost_dist(1, 100);
    std::uniform_int_distribution<int> node_dist(0, N - 1);

    std::vector<Edge> edges;
    edges.reserve(static_cast<size_t>(N) * 2);

    // Ring backbone: guarantees connectivity
    for (int i = 0; i < N; ++i)
        edges.push_back({i, (i + 1) % N, cost_dist(rng)});

    // Random shortcuts: target avg degree ~4 (2 extra edges per node / 2 endpoints)
    int extra = N;
    for (int k = 0; k < extra; ++k) {
        int a = node_dist(rng);
        int b = node_dist(rng);
        if (a != b) edges.push_back({a, b, cost_dist(rng)});
    }
    return edges;
}

// ─── LSDB population ─────────────────────────────────────────────────────────

static void populate_lsdb(LSDB& db, int N, const std::vector<Edge>& edges) {
    // Build per-node adjacency
    std::vector<std::vector<std::pair<int,int>>> adj(static_cast<size_t>(N));
    for (const auto& e : edges) {
        adj[static_cast<size_t>(e.a)].push_back({e.b, e.cost});
        adj[static_cast<size_t>(e.b)].push_back({e.a, e.cost});
    }

    // Insert one LSA per node
    for (int i = 0; i < N; ++i) {
        LSAEntry lsa;
        lsa.originator_id = "N" + std::to_string(i);
        lsa.seq_num       = 1;
        lsa.installed_at  = Clock::now();
        for (auto [nbr, cost] : adj[static_cast<size_t>(i)]) {
            LSALink lk;
            lk.neighbor_id = "N" + std::to_string(nbr);
            lk.cost        = cost;
            lsa.links.push_back(lk);
        }
        db.update(lsa);
    }
}

// ─── Single benchmark run ─────────────────────────────────────────────────────

struct BenchResult {
    int     nodes;
    int64_t build_us;    // build_adjacency_list
    int64_t spf_us;      // dijkstra
    int64_t install_us;  // RoutingTable::install
    int64_t total_us;
    size_t  routes;
};

static BenchResult run_once(int N) {
    LSDB db("bench", static_cast<size_t>(N));
    // Silence all logging during benchmark
    Logger::instance().set_min_level(LogLevel::kError);

    auto edges = generate_topology(N);
    populate_lsdb(db, N, edges);

    BenchResult r{};
    r.nodes = N;

    // ── build_adjacency_list ──────────────────────────────────────────────
    auto t0 = Clock::now();
    AdjacencyList g = db.build_adjacency_list();
    r.build_us = us_since(t0);

    NodeId src = g.lookup("N0");

    // ── dijkstra ─────────────────────────────────────────────────────────
    t0 = Clock::now();
    auto spt = dijkstra(src, g);
    r.spf_us = us_since(t0);

    // ── RoutingTable::install ─────────────────────────────────────────────
    RoutingTable rib;
    t0 = Clock::now();
    rib.install("N0", g, spt);
    r.install_us = us_since(t0);

    r.routes   = rib.all_routes().size();
    r.total_us = r.build_us + r.spf_us + r.install_us;
    return r;
}

// ─── Main ────────────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    init_sockets();
    Logger::instance().set_min_level(LogLevel::kError);

    int max_nodes = (argc >= 2) ? std::atoi(argv[1]) : 10000;

    std::vector<int> sizes;
    for (int n = 100; n <= max_nodes; n = (n < 1000) ? n * 2 : n + 1000)
        sizes.push_back(n);
    if (sizes.empty() || sizes.back() < max_nodes)
        sizes.push_back(max_nodes);

    std::cout << std::setw(8)  << "Nodes"
              << std::setw(12) << "Build(µs)"
              << std::setw(12) << "SPF(µs)"
              << std::setw(14) << "Install(µs)"
              << std::setw(12) << "Total(µs)"
              << std::setw(10) << "Routes"
              << "\n";
    std::cout << std::string(68, '-') << "\n";

    for (int N : sizes) {
        // Warm up (avoid cold-start noise)
        run_once(N);

        // Average over 3 runs
        BenchResult sum{};
        sum.nodes = N;
        int RUNS = 3;
        for (int r = 0; r < RUNS; ++r) {
            auto res    = run_once(N);
            sum.build_us   += res.build_us;
            sum.spf_us     += res.spf_us;
            sum.install_us += res.install_us;
            sum.total_us   += res.total_us;
            sum.routes      = res.routes;
        }

        std::cout << std::setw(8)  << N
                  << std::setw(12) << sum.build_us   / RUNS
                  << std::setw(12) << sum.spf_us     / RUNS
                  << std::setw(14) << sum.install_us / RUNS
                  << std::setw(12) << sum.total_us   / RUNS
                  << std::setw(10) << sum.routes
                  << "\n";
        std::cout.flush();
    }

    cleanup_sockets();
    return 0;
}
