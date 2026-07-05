# Mini-EOS

A small router simulator written in C++17. It runs four local processes that
talk to each other over TCP, learn the topology, and forward traffic.

I built it to understand how routing works by actually wiring one together,
not just reading about it. It is still a lab project, so expect rough edges.

## What it does

- Discovers neighbors with periodic HELLO messages.
- Floods link-state updates so every node can build the same network map.
- Runs Dijkstra to pick routes.
- Keeps the forwarding table lock-free so packet handling stays simple.
- Lets you simulate link failures and watch the network recover.
- Includes a small CLI, per-node web dashboard, and Prometheus-style metrics.

## Project Layout

```
network-os/
├── topology.json          4-node lab wiring and link costs
├── src/
│   ├── main.cpp           entry point and startup
│   ├── network/           TCP transport and wire messages
│   ├── switch/            node control, neighbor handling, packet engine
│   ├── routing/           LSDB, Dijkstra, routing table
│   ├── cli/               show/ping/traceroute/simulate commands
│   └── utils/             config loading and small helpers
├── include/               logger, metrics, web UI server
├── tests/                 standalone test programs
└── scripts/               start_network.sh / .bat
```

The default topology has four nodes: A, B, C, and D. They all run on
`127.0.0.1` with different ports. There is also one intentionally worse link
so you can see the shortest-path logic choose a better route.

## Build

You need CMake 3.16+ and a C++17 compiler.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

On Windows, use:

```bash
cmake -S . -B build
cmake --build build --config Release
```

## Run

The easiest way is to start all four nodes together:

```bash
cd scripts
./start_network.sh          # Linux/macOS
start_network.bat           # Windows
```

Each node gets its own dashboard at `http://127.0.0.1:8081/` through
`8084/`.

You can also run one node by hand:

```bash
./build/mini_eos topology.json A --debug
```

On Windows, the executable is usually `build\\Release\\mini_eos.exe`.

Give it a few seconds after starting. Neighbor discovery and route learning
are not instant.

## Try It

Once the nodes are up, use any node's CLI:

```
A# show neighbors
A# show topology
A# show ip route
A# ping D
A# traceroute D
A# simulate link-down B
A# show ip route          # routes should now avoid B
A# simulate link-up B
```

## Tests

Tests live under `tests/`. They are standalone for now, so compile the one
you want to run:

```bash
g++ -std=c++17 -Iinclude -Isrc tests/test_routing.cpp src/routing/*.cpp -o test_routing
./test_routing
```

## Notes

- No authentication or checksum on the wire protocol.
- SPF reruns on every topology change.
- The dashboard is intentionally minimal.
- It only uses IPv4 loopback.

If you spot a bug or want to improve it, open an issue.
