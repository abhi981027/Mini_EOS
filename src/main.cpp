#include "../include/platform.hpp"
#include "../include/logger.hpp"
#include "../include/metrics.hpp"
#include "../include/metrics_server.hpp"
#include "../include/web_ui_server.hpp"
#include "utils/config.hpp"
#include "switch/node.hpp"
#include "cli/cli.hpp"

#include <fstream>
#include <iostream>
#include <csignal>
#include <string>
#include <atomic>
#include <thread>
#include <chrono>
#include <memory>

static std::atomic<bool> g_shutdown{ false };
static Node*             g_node_ptr = nullptr;

static void signal_handler(int /*sig*/) {
    g_shutdown.store(true);
    if (g_node_ptr) g_node_ptr->stop();
}

static void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog
              << " <topology.json> <node_id> [options]\n"
              << "  --debug                enable DEBUG log level\n"
              << "  --no-cli               headless mode (no interactive prompt)\n"
              << "  --json                 structured JSON log output\n"
              << "  --log-file <path>      write logs to file (rotated at 10 MB)\n"
              << "  --metrics-port <port>  expose Prometheus scrape endpoint\n"
              << "  --ui-port <port>       expose simple browser UI\n"
              << "  --metrics-file <path>  dump Prometheus text to file on exit\n";
}

int main(int argc, char* argv[]) {
    if (argc < 3) { print_usage(argv[0]); return 1; }

    std::string config_file = argv[1];
    std::string node_id     = argv[2];
    bool        debug        = false;
    bool        no_cli       = false;
    bool        json_log     = false;
    std::string log_file;
    int         metrics_port = 0;
    int         ui_port      = 0;
    std::string metrics_file;

    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        if      (a == "--debug")                        debug        = true;
        else if (a == "--no-cli")                       no_cli       = true;
        else if (a == "--json")                         json_log     = true;
        else if (a == "--log-file"      && i+1 < argc) log_file     = argv[++i];
        else if (a == "--metrics-port"  && i+1 < argc) metrics_port = std::stoi(argv[++i]);
        else if (a == "--ui-port"       && i+1 < argc) ui_port      = std::stoi(argv[++i]);
        else if (a == "--metrics-file"  && i+1 < argc) metrics_file = argv[++i];
    }

    if (!init_sockets()) { std::cerr << "Socket init failed\n"; return 1; }

    if (debug)    Logger::instance().set_level(LogLevel::kDebug);
    if (json_log) Logger::instance().set_json(true);
    if (!log_file.empty()) Logger::instance().open_file(log_file);
    Logger::instance().set_node_id(node_id);

    // Record process start time so operators can calculate uptime from metrics.
    METRICS.gauge("minieos_process_start_time_seconds",
                  "Unix epoch seconds when this process started")
           .set(static_cast<int64_t>(
               std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count()));

    std::unique_ptr<MetricsServer> metrics_srv;
    if (metrics_port > 0) {
        metrics_srv = std::make_unique<MetricsServer>(metrics_port);
        if (!metrics_srv->start()) {
            LOG_WARN("main", "Could not bind metrics port " << metrics_port
                             << " — continuing without scrape endpoint");
            metrics_srv.reset();
        }
    }

    TopologyConfig topo;
    try { topo = TopologyConfig::load(config_file); }
    catch (const std::exception& ex) {
        LOG_ERROR("main", "Topology load failed: " << ex.what());
        cleanup_sockets(); return 1;
    }

    const NodeConfig* own_cfg = topo.find_node(node_id);
    if (!own_cfg) {
        LOG_ERROR("main", "Node '" << node_id << "' not in topology");
        cleanup_sockets(); return 1;
    }

    LOG_INFO("main", "Topology: " << topo.nodes.size()
                     << " nodes, " << topo.links.size() << " links");

    std::signal(SIGINT,  signal_handler);
    std::signal(SIGTERM, signal_handler);

    Node node(*own_cfg, topo);
    g_node_ptr = &node;

    std::unique_ptr<WebUiServer> web_ui;
    if (ui_port > 0) {
        web_ui = std::make_unique<WebUiServer>(ui_port, node, topo);
        if (!web_ui->start()) {
            LOG_WARN("main", "Could not bind UI port " << ui_port
                             << " - continuing without browser UI");
            web_ui.reset();
        }
    }

    if (no_cli) {
        // ── Headless mode (original behaviour for integration tests) ─────
        node.run();
    } else {
        // ── Interactive mode ──────────────────────────────────────────────
        // Node runs in a background thread; CLI owns main/stdin.
        std::thread node_thread([&node]{ node.run(); });

        // Brief wait for TCP server to bind before CLI prompt appears
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        CLI cli(node);

        // Wire CLI callbacks before any packets can arrive
        node.set_deliver_fn([&cli](const Packet& p){
            cli.on_packet_delivered(p);
        });
        node.set_ttl_notify_fn([&cli](uint32_t id,
                                      const std::string& hop,
                                      int64_t sent_us){
            cli.on_ttl_exceeded(id, hop, sent_us);
        });

        cli.run();   // blocks until "exit"/EOF/shutdown

        node.stop();
        if (node_thread.joinable()) node_thread.join();
    }

    if (web_ui) web_ui->stop();
    if (metrics_srv) metrics_srv->stop();

    if (!metrics_file.empty()) {
        std::ofstream mf(metrics_file, std::ios::trunc);
        if (mf) {
            mf << METRICS.prometheus_text();
            LOG_INFO("main", "Metrics written to " << metrics_file);
        } else {
            LOG_WARN("main", "Could not write metrics file: " << metrics_file);
        }
    }

    cleanup_sockets();
    LOG_INFO("main", "Shutdown complete");
    Logger::instance().flush_and_stop();
    return 0;
}
