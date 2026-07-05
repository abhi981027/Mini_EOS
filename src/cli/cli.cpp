#include "cli.hpp"
#include "../../include/metrics.hpp"
#include "../../include/logger.hpp"

#include <iostream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <chrono>
#include <thread>
#include <set>

// ─── Construction ─────────────────────────────────────────────────────────────

CLI::CLI(Node& node) : node_(node) {}

// ─── Main loop ────────────────────────────────────────────────────────────────

void CLI::run() {
    // Brief wait so the node's startup messages finish printing before prompt
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    std::string line;
    while (true) {
        // Prompt — written to stdout so it's separate from node's stderr logs
        std::cout << "\n" << node_.id() << "# " << std::flush;

        if (!std::getline(std::cin, line)) break;  // EOF (piped input / shutdown)

        // Trim leading/trailing whitespace
        size_t lo = line.find_first_not_of(" \t");
        size_t hi = line.find_last_not_of(" \t\r");
        if (lo == std::string::npos) continue;
        line = line.substr(lo, hi - lo + 1);
        if (line.empty()) continue;

        if (line == "exit" || line == "quit") break;

        dispatch(line);
    }
    std::cout << "\nBye.\n";
}

// ─── Dispatch ─────────────────────────────────────────────────────────────────

void CLI::dispatch(const std::string& line) {
    auto tokens = tokenize(line);
    if (tokens.empty()) return;

    const std::string& cmd = tokens[0];
    if      (cmd == "show")         cmd_show(tokens);
    else if (cmd == "ping")         cmd_ping(tokens);
    else if (cmd == "traceroute" ||
             cmd == "tracert")      cmd_traceroute(tokens);
    else if (cmd == "simulate")     cmd_simulate(tokens);
    else if (cmd == "log")          cmd_log_level(tokens);
    else if (cmd == "clear")        {
        if (tokens.size() >= 2 && tokens[1] == "metrics") cmd_clear_metrics();
        else std::cout << "% Usage: clear metrics\n";
    }
    else if (cmd == "help" || cmd == "?") cmd_help();
    else
        std::cout << "% Unknown command: " << cmd
                  << "  (type 'help' for commands)\n";
}

std::vector<std::string> CLI::tokenize(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream ss(s);
    std::string tok;
    while (ss >> tok) out.push_back(tok);
    return out;
}

// ─── show ─────────────────────────────────────────────────────────────────────

void CLI::cmd_show(const std::vector<std::string>& args) {
    if (args.size() < 2) { std::cout << "Usage: show {ip route|neighbors|topology|lsdb|stats}\n"; return; }

    // Collapse "show ip route" and "show route" to same handler
    std::string sub = args[1];
    if (sub == "ip" && args.size() >= 3) sub = args[2];

    if      (sub == "route")       cmd_show_route();
    else if (sub == "neighbors" ||
             sub == "neigh")       cmd_show_neigh();
    else if (sub == "topology" ||
             sub == "topo")        cmd_show_topology();
    else if (sub == "lsdb")        cmd_show_lsdb();
    else if (sub == "stats")       cmd_show_stats();
    else if (sub == "metrics")     cmd_show_metrics(args.size() >= 3 ? args[2] : "");
    else if (sub == "log")         cmd_show_log(args.size() >= 3
                                       ? static_cast<size_t>(std::stoul(args[2]))
                                       : 50);
    else    std::cout << "% Unknown show subcommand: " << sub << "\n";
}

void CLI::cmd_show_route() {
    auto routes = node_.get_routes();
    if (routes.empty()) {
        std::cout << "  (routing table empty — waiting for convergence)\n";
        return;
    }

    // Sort by destination
    std::sort(routes.begin(), routes.end(),
              [](const RouteEntry& a, const RouteEntry& b){ return a.dest < b.dest; });

    std::cout << "\n"
              << ljust("Destination", 16)
              << ljust("Next Hop",    14)
              << rjust("Cost", 6) << "\n"
              << std::string(36, '-') << "\n";
    for (const auto& r : routes) {
        std::cout << ljust(r.dest,     16)
                  << ljust(r.next_hop, 14)
                  << rjust(std::to_string(r.cost), 6) << "\n";
    }
    std::cout << "\n  Total: " << routes.size() << " route(s)\n";
}

void CLI::cmd_show_neigh() {
    auto neighbors = node_.get_neighbors();
    if (neighbors.empty()) {
        std::cout << "  (no neighbor entries)\n";
        return;
    }

    std::cout << "\n"
              << ljust("Neighbor", 12)
              << ljust("State",    10)
              << ljust("Last Hello", 14)
              << ljust("Hello Int", 11)
              << "Dead Int\n"
              << std::string(58, '-') << "\n";

    for (const auto& n : neighbors) {
        std::string last = (n.state == AdjState::DOWN)
            ? "N/A"
            : fmt_elapsed(n.last_hello_time);

        std::cout << ljust(n.id,                        12)
                  << ljust(adj_state_str(n.state),      10)
                  << ljust(last,                        14)
                  << ljust(std::to_string(n.peer_hello_int_ms / 1000) + "s", 11)
                  << n.peer_dead_int_ms / 1000 << "s\n";
    }
}

void CLI::cmd_show_topology() {
    auto lsdb = node_.get_lsdb();
    if (lsdb.empty()) {
        std::cout << "  (LSDB empty — no topology yet)\n";
        return;
    }

    // Collect unique nodes and bidirectional edges
    std::vector<std::string> nodes;
    for (const auto& e : lsdb) nodes.push_back(e.originator_id);
    std::sort(nodes.begin(), nodes.end());

    std::cout << "\n  Nodes (" << nodes.size() << "): ";
    for (const auto& n : nodes) std::cout << n << " ";
    std::cout << "\n\n  Links:\n";

    // Print each link once (canonical min(a,b)→max(a,b))
    std::set<std::string> printed;
    for (const auto& e : lsdb) {
        for (const auto& lk : e.links) {
            std::string a = e.originator_id, b = lk.neighbor_id;
            if (a > b) std::swap(a, b);
            std::string key = a + ":" + b;
            if (printed.count(key)) continue;
            printed.insert(key);

            // Check if link is still in NeighborManager (DOWN = failed)
            bool down = node_.is_link_down(b) || node_.is_link_down(a);
            std::cout << "    " << a << " <-> " << b
                      << "  cost=" << lk.cost
                      << (down ? "  [DOWN]" : "") << "\n";
        }
    }
}

void CLI::cmd_show_lsdb() {
    auto lsdb = node_.get_lsdb();
    std::cout << "\n  LSDB (" << lsdb.size() << " entries):\n\n";
    for (const auto& e : lsdb) {
        std::ostringstream links;
        for (size_t i = 0; i < e.links.size(); ++i) {
            if (i) links << ", ";
            links << e.links[i].neighbor_id << ":" << e.links[i].cost;
        }
        std::cout << "  " << ljust(e.originator_id, 8)
                  << " seq=" << std::setw(5) << e.seq_num
                  << " age=" << std::setw(4) << e.age_secs << "s"
                  << "  [" << links.str() << "]\n";
    }
}

void CLI::cmd_show_stats() {
    auto s = node_.get_engine_stats();
    std::cout << "\n  Packet Engine Statistics\n"
              << "  " << std::string(34, '-') << "\n"
              << "  " << ljust("injected",          22) << s.injected           << "\n"
              << "  " << ljust("forwarded",         22) << s.forwarded          << "\n"
              << "  " << ljust("delivered",         22) << s.delivered          << "\n"
              << "  " << ljust("dropped (TTL=0)",   22) << s.dropped_ttl        << "\n"
              << "  " << ljust("dropped (no route)",22) << s.dropped_no_route   << "\n"
              << "  " << ljust("dropped (qfull)",   22) << s.dropped_queue_full << "\n";
    if (s.latency_samples)
        std::cout << "  " << ljust("avg latency",  22)
                  << std::fixed << std::setprecision(1)
                  << s.avg_latency_us() << " µs"
                  << "  (n=" << s.latency_samples << ")\n";
}

// ─── show metrics ─────────────────────────────────────────────────────────────

void CLI::cmd_show_metrics(const std::string& prefix) {
    std::string text = prefix.empty()
        ? METRICS.prometheus_text()
        : METRICS.prometheus_text(prefix);
    if (text.empty()) {
        std::cout << "  (no metrics"
                  << (prefix.empty() ? "" : " matching '" + prefix + "'")
                  << ")\n";
        return;
    }
    std::cout << "\n" << text;
}

// ─── show log ─────────────────────────────────────────────────────────────────

void CLI::cmd_show_log(size_t n) {
    auto lines = Logger::instance().tail(n);
    if (lines.empty()) { std::cout << "  (log ring empty)\n"; return; }
    std::cout << "\n  -- last " << lines.size() << " log entries --\n\n";
    for (const auto& l : lines) std::cout << "  " << l << "\n";
    std::cout << "\n";
}

// ─── log level ────────────────────────────────────────────────────────────────

void CLI::cmd_log_level(const std::vector<std::string>& args) {
    // log level <level>
    // log level <component> <level>
    if (args.size() < 3) {
        std::cout << "Usage: log level {debug|info|warn|error}\n"
                  << "       log level <component> {debug|info|warn|error}\n";
        return;
    }

    auto parse_level = [](const std::string& s) -> std::optional<LogLevel> {
        if (s == "debug") return LogLevel::kDebug;
        if (s == "info")  return LogLevel::kInfo;
        if (s == "warn")  return LogLevel::kWarn;
        if (s == "error") return LogLevel::kError;
        return std::nullopt;
    };

    if (args.size() == 3) {
        // log level <level>
        auto lv = parse_level(args[2]);
        if (!lv) { std::cout << "% Unknown level: " << args[2] << "\n"; return; }
        Logger::instance().set_level(*lv);
        std::cout << "  Global log level set to " << args[2] << "\n";
    } else {
        // log level <component> <level>
        const std::string& comp = args[2];
        auto lv = parse_level(args[3]);
        if (!lv) { std::cout << "% Unknown level: " << args[3] << "\n"; return; }
        Logger::instance().set_component_level(comp, *lv);
        std::cout << "  Component '" << comp << "' log level set to " << args[3] << "\n";
    }
}

// ─── clear metrics ────────────────────────────────────────────────────────────

void CLI::cmd_clear_metrics() {
    METRICS.reset_all();
    std::cout << "  Metrics reset.\n";
}

// ─── ping ─────────────────────────────────────────────────────────────────────

void CLI::cmd_ping(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        std::cout << "Usage: ping <node> [count <n>] [ttl <n>]\n";
        return;
    }
    std::string target = args[1];
    int count = 4, ttl = 64;
    for (size_t i = 2; i + 1 < args.size(); i += 2) {
        if (args[i] == "count") count = std::stoi(args[i+1]);
        if (args[i] == "ttl")   ttl   = std::stoi(args[i+1]);
    }
    count = std::max(1, std::min(count, 100));
    ttl   = std::max(1, std::min(ttl, 64));

    std::cout << "\n  PING " << target << ": " << count
              << " packets, TTL=" << ttl << "\n\n";

    int received = 0;
    int64_t total_us = 0;

    for (int seq = 1; seq <= count; ++seq) {
        uint32_t req_id = next_req_id_.fetch_add(1);

        // Register under CLI's own req_id — the destination echoes it back in
        // the PING_REPLY payload, so we match replies by req_id, not engine pkt_id.
        {
            std::lock_guard<std::mutex> lk(ping_mutex_);
            ping_pending_[req_id] = PingReply{ req_id, static_cast<uint32_t>(seq) };
        }

        // Payload: PING:<req_id>:<seq>:<sent_us>
        int64_t sent_us = Packet::now_us();
        std::string payload = "PING:" + std::to_string(req_id)
                            + ":" + std::to_string(seq)
                            + ":" + std::to_string(sent_us);

        uint32_t eid = node_.originate_packet(
            target, payload, static_cast<uint8_t>(ttl));
        if (eid == 0) {
            std::cout << "  Request " << seq << ": failed to enqueue\n";
            std::lock_guard<std::mutex> lk(ping_mutex_);
            ping_pending_.erase(req_id);
            continue;
        }

        // Wait up to 2 s for reply
        PingReply reply{};
        {
            std::unique_lock<std::mutex> lk(ping_mutex_);
            bool got = ping_cv_.wait_for(lk, std::chrono::seconds(2), [&]{
                auto it = ping_pending_.find(req_id);
                return it != ping_pending_.end() && it->second.arrived;
            });
            if (got) { reply = ping_pending_[req_id]; ping_pending_.erase(req_id); }
            else      ping_pending_.erase(req_id);

            if (!got) {
                std::cout << "  Reply from " << target
                          << ": seq=" << seq << " timeout\n";
                continue;
            }
        }

        double rtt_ms = reply.rtt_us / 1000.0;
        std::cout << "  Reply from " << target
                  << ": seq=" << seq
                  << " time=" << std::fixed << std::setprecision(2) << rtt_ms << " ms\n";
        ++received;
        total_us += reply.rtt_us;

        if (seq < count)
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    int loss = ((count - received) * 100) / count;
    std::cout << "\n  --- " << target << " ping statistics ---\n"
              << "  " << count << " packets sent, " << received << " received, "
              << loss << "% loss";
    if (received > 0)
        std::cout << ", avg rtt="
                  << std::fixed << std::setprecision(2)
                  << (total_us / received / 1000.0) << " ms";
    std::cout << "\n";
}

// Called from deliver_fn — handles PING_REPLY and TRACE delivery
void CLI::on_packet_delivered(const Packet& pkt) {
    const std::string& pl = pkt.payload;

    // TRACE packet reached its destination — record as final hop
    if (pl.rfind("TRACE:", 0) == 0) {
        on_ttl_exceeded(pkt.packet_id, pkt.dst_node, pkt.created_us);
        return;
    }

    if (pl.rfind("PING_REPLY:", 0) == 0) {
        // Parse: PING_REPLY:<req_id>:<seq>:<sent_us>
        std::istringstream ss(pl.substr(11));
        std::string token;
        std::vector<std::string> parts;
        while (std::getline(ss, token, ':')) parts.push_back(token);
        if (parts.size() < 3) return;

        uint32_t req_id  = static_cast<uint32_t>(std::stoul(parts[0]));
        int64_t  sent_us = std::stoll(parts[2]);
        int64_t  rtt_us  = Packet::now_us() - sent_us;

        std::lock_guard<std::mutex> lk(ping_mutex_);
        auto it = ping_pending_.find(req_id);
        if (it != ping_pending_.end()) {
            it->second.rtt_us  = rtt_us;
            it->second.arrived = true;
            ping_cv_.notify_all();
        }
    }
}

// ─── traceroute ──────────────────────────────────────────────────────────────

void CLI::cmd_traceroute(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        std::cout << "Usage: traceroute <node>\n";
        return;
    }
    std::string target = args[1];
    constexpr int MAX_HOPS = 30;

    std::cout << "\n  traceroute to " << target
              << ", " << MAX_HOPS << " hops max\n\n";

    for (int hop = 1; hop <= MAX_HOPS; ++hop) {
        // Originate with TTL=hop — engine assigns real packet_id (used as key).
        // Embed a placeholder in payload; actual matching is by engine pkt_id.
        int64_t sent_us = Packet::now_us();
        std::string payload = "TRACE:0:" + std::to_string(hop);

        uint32_t real_pkt_id = node_.originate_packet(
            target, payload, static_cast<uint8_t>(hop));

        if (real_pkt_id == 0) {
            std::cout << "  " << hop << "  * (enqueue failed)\n";
            break;
        }

        {
            std::lock_guard<std::mutex> lk(trace_mutex_);
            trace_hops_[real_pkt_id] = TraceHop{ real_pkt_id, "", 0, false };
        }
        // Wait up to 2 s for TTL_EXCEEDED or deliver (keyed by engine pkt_id)
        std::string hop_id;
        int64_t rtt_us = 0;
        bool reached_target = false;

        {
            std::unique_lock<std::mutex> lk(trace_mutex_);
            bool got = trace_cv_.wait_for(lk, std::chrono::seconds(2), [&]{
                auto it = trace_hops_.find(real_pkt_id);
                return it != trace_hops_.end() && it->second.arrived;
            });

            if (got) {
                hop_id         = trace_hops_[real_pkt_id].node_id;
                rtt_us         = trace_hops_[real_pkt_id].rtt_us;
                reached_target = (hop_id == target);
            }
            trace_hops_.erase(real_pkt_id);
        }

        std::cout << "  " << std::setw(2) << hop << "  ";
        if (hop_id.empty()) {
            std::cout << "*  (no response)\n";
        } else {
            std::cout << ljust(hop_id, 10)
                      << std::fixed << std::setprecision(2)
                      << (rtt_us / 1000.0) << " ms\n";
        }

        if (reached_target) break;

        // Also detect: if the packet was delivered to us (TTL large enough)
        // We intercept delivery of TRACE packets in on_packet_delivered
        if (hop == MAX_HOPS) std::cout << "  (max hops reached)\n";
    }
    std::cout << "\n";
}

// Called from on_ttl_exceeded / deliver_fn for TRACE packets
void CLI::on_ttl_exceeded(uint32_t pkt_id,
                           const std::string& hop,
                           int64_t  sent_us)
{
    int64_t rtt_us = Packet::now_us() - sent_us;
    std::lock_guard<std::mutex> lk(trace_mutex_);
    auto it = trace_hops_.find(pkt_id);
    if (it != trace_hops_.end() && !it->second.arrived) {
        it->second.node_id = hop;
        it->second.rtt_us  = rtt_us;
        it->second.arrived = true;
        trace_cv_.notify_all();
    }
}

// ─── simulate ────────────────────────────────────────────────────────────────

void CLI::cmd_simulate(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        std::cout << "Usage: simulate {link-down <peer>|link-up <peer>|crash|recovery}\n";
        return;
    }
    const std::string& sub = args[1];

    if (sub == "link-down") {
        if (args.size() < 3) { std::cout << "  Usage: simulate link-down <peer>\n"; return; }
        node_.simulate_link_down(args[2]);
        std::cout << "  [OK] Link to " << args[2] << " is now DOWN\n";

    } else if (sub == "link-up") {
        if (args.size() < 3) { std::cout << "  Usage: simulate link-up <peer>\n"; return; }
        node_.simulate_link_up(args[2]);
        std::cout << "  [OK] Link to " << args[2] << " recovery initiated\n";

    } else if (sub == "crash" || sub == "node-failure") {
        node_.simulate_crash();
        std::cout << "  [OK] Node crash simulated — all hellos suppressed\n"
                  << "       Remote nodes will detect failure after dead interval\n";

    } else if (sub == "recovery" || sub == "node-recovery") {
        node_.simulate_recovery();
        std::cout << "  [OK] Node recovery initiated — resuming hellos\n";

    } else {
        std::cout << "  % Unknown simulate subcommand: " << sub << "\n";
    }
}

// ─── help ────────────────────────────────────────────────────────────────────

void CLI::cmd_help() {
    std::cout << R"(
  Mini-EOS CLI commands
  ────────────────────────────────��────────────────────────────
  show ip route                 Display routing table (RIB)
  show neighbors                Display adjacency table
  show topology                 Display LSDB-derived topology
  show lsdb                     Display raw link-state database
  show stats                    Display packet engine counters
  show metrics [prefix]         Prometheus-format subsystem metrics
  show log [N]                  Last N log entries (default 50)

  ping <node> [count N]         Send N ICMP-like probes
  traceroute <node>             Trace path with TTL probing

  log level {debug|info|warn|error}          Set global log level
  log level <component> {debug|info|warn|error}  Per-component level
  clear metrics                 Reset all metric counters/histograms

  simulate link-down <peer>     Inject link failure
  simulate link-up   <peer>     Restore downed link
  simulate crash                Go silent (all hellos stop)
  simulate recovery             Restart after crash

  exit | quit                   Shutdown node and exit
  help | ?                      Show this message
  ─────────────────────────────────────────────────���───────────
)";
}

// ─── Format helpers ──────────────────────────────────────────────────────────

std::string CLI::fmt_elapsed(std::chrono::steady_clock::time_point t) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t).count();
    if (ms < 1000) return std::to_string(ms) + "ms";
    return std::to_string(ms / 1000) + "." + std::to_string((ms % 1000) / 100) + "s";
}

std::string CLI::ljust(const std::string& s, int w) {
    if (static_cast<int>(s.size()) >= w) return s;
    return s + std::string(w - s.size(), ' ');
}

std::string CLI::rjust(const std::string& s, int w) {
    if (static_cast<int>(s.size()) >= w) return s;
    return std::string(w - s.size(), ' ') + s;
}

std::string CLI::center(const std::string& s, int w) {
    int pad = w - static_cast<int>(s.size());
    if (pad <= 0) return s;
    return std::string(pad / 2, ' ') + s + std::string((pad + 1) / 2, ' ');
}
