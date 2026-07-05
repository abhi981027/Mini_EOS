#pragma once

#include "logger.hpp"
#include "metrics.hpp"
#include "platform.hpp"

#include "../src/switch/node.hpp"
#include "../src/utils/config.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

class WebUiServer {
public:
    WebUiServer(int port, Node& node, const TopologyConfig& topo)
        : port_(port), node_(node), topo_(topo) {}

    ~WebUiServer() { stop(); }

    WebUiServer(const WebUiServer&) = delete;
    WebUiServer& operator=(const WebUiServer&) = delete;

    bool start() {
        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_sock_ == INVALID_SOCK) {
            LOG_ERROR("WebUI", "socket() failed: " << socket_errno());
            return false;
        }

        int opt = 1;
#ifdef _WIN32
        ::setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
        ::setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port_));

        if (::bind(listen_sock_,
                   reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCK_ERR) {
            LOG_ERROR("WebUI", "bind() on port " << port_
                                  << " failed: " << socket_errno());
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
            return false;
        }

        if (::listen(listen_sock_, 8) == SOCK_ERR) {
            LOG_ERROR("WebUI", "listen() failed: " << socket_errno());
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
            return false;
        }

        running_.store(true);
        thread_ = std::thread(&WebUiServer::accept_loop, this);
        LOG_INFO("WebUI", "Dashboard ready at http://127.0.0.1:" << port_ << "/");
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (listen_sock_ != INVALID_SOCK) {
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
        }
        if (thread_.joinable()) thread_.join();
        LOG_INFO("WebUI", "Stopped");
    }

private:
    struct HttpRequest {
        std::string method;
        std::string path;
    };

    void accept_loop() {
        while (running_.load()) {
            sockaddr_in peer_addr{};
#ifdef _WIN32
            int addr_len = sizeof(peer_addr);
#else
            socklen_t addr_len = sizeof(peer_addr);
#endif
            socket_t conn = ::accept(listen_sock_,
                                     reinterpret_cast<sockaddr*>(&peer_addr),
                                     &addr_len);
            if (conn == INVALID_SOCK) {
                if (!running_.load()) break;
                LOG_WARN("WebUI", "accept() error: " << socket_errno());
                continue;
            }
            serve_one(conn);
        }
    }

    void serve_one(socket_t conn) {
        char buf[8192];
        int n = ::recv(conn, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            close_socket(conn);
            return;
        }
        buf[n] = '\0';

        HttpRequest req = parse_request(std::string(buf, static_cast<size_t>(n)));
        std::string resp = handle_request(req);

        const char* ptr = resp.data();
        int rem = static_cast<int>(resp.size());
        while (rem > 0) {
            int sent = ::send(conn, ptr, rem, 0);
            if (sent <= 0) break;
            ptr += sent;
            rem -= sent;
        }
        close_socket(conn);
    }

    static HttpRequest parse_request(const std::string& raw) {
        std::istringstream ss(raw);
        HttpRequest req;
        ss >> req.method >> req.path;
        return req;
    }

    std::string handle_request(const HttpRequest& req) {
        std::string path = req.path.empty() ? "/" : req.path;
        std::string query;
        auto qpos = path.find('?');
        if (qpos != std::string::npos) {
            query = path.substr(qpos + 1);
            path = path.substr(0, qpos);
        }

        if (req.method == "GET" && (path == "/" || path == "/index.html")) {
            return response("200 OK", "text/html; charset=utf-8", html_page());
        }
        if (req.method == "GET" && path == "/api/state") {
            return response("200 OK", "application/json; charset=utf-8", snapshot_json());
        }
        if (req.method == "POST" && path == "/api/link-down") {
            auto params = parse_query(query);
            auto peer = params["peer"];
            if (peer.empty()) return json_error("peer is required", "400 Bad Request");
            node_.simulate_link_down(peer);
            return json_ok("link down");
        }
        if (req.method == "POST" && path == "/api/link-up") {
            auto params = parse_query(query);
            auto peer = params["peer"];
            if (peer.empty()) return json_error("peer is required", "400 Bad Request");
            node_.simulate_link_up(peer);
            return json_ok("link up");
        }
        if (req.method == "POST" && path == "/api/crash") {
            node_.simulate_crash();
            return json_ok("node crash simulated");
        }
        if (req.method == "POST" && path == "/api/recovery") {
            node_.simulate_recovery();
            return json_ok("node recovery started");
        }
        if (req.method == "POST" && path == "/api/clear-metrics") {
            METRICS.reset_all();
            return json_ok("metrics cleared");
        }
        if (req.method == "POST" && path == "/api/send") {
            auto params = parse_query(query);
            auto target = params["target"];
            int ttl = parse_int(params["ttl"], 64, 1, 64);
            if (target.empty()) return json_error("target is required", "400 Bad Request");

            auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            std::string payload = "UI:" + node_.id() + ":" + std::to_string(now_us);
            uint32_t packet_id = node_.originate_packet(
                target, payload, static_cast<uint8_t>(ttl));
            if (packet_id == 0) return json_error("packet queue full", "503 Service Unavailable");

            std::ostringstream body;
            body << "{\"ok\":true,\"message\":\"packet sent\",\"packetId\":"
                 << packet_id << "}";
            return response("200 OK", "application/json; charset=utf-8", body.str());
        }

        return response("404 Not Found", "text/plain; charset=utf-8", "Not found\n");
    }

    std::string snapshot_json() const {
        auto routes = node_.get_routes();
        auto neighbors = node_.get_neighbors();
        auto lsdb = node_.get_lsdb();
        auto stats = node_.get_engine_stats();
        auto downed = node_.downed_links();
        auto logs = Logger::instance().tail(40);
        auto configured_neighbors = topo_.neighbors_of(node_.id());

        std::sort(routes.begin(), routes.end(),
                  [](const RouteEntry& a, const RouteEntry& b) {
                      return a.dest < b.dest;
                  });
        std::sort(neighbors.begin(), neighbors.end(),
                  [](const NeighborRecord& a, const NeighborRecord& b) {
                      return a.id < b.id;
                  });
        std::sort(lsdb.begin(), lsdb.end(),
                  [](const LSAEntry& a, const LSAEntry& b) {
                      return a.originator_id < b.originator_id;
                  });
        std::sort(downed.begin(), downed.end());
        std::sort(configured_neighbors.begin(), configured_neighbors.end());

        std::ostringstream ss;
        ss << "{";
        ss << "\"node\":{"
           << "\"id\":\"" << json_escape(node_.id()) << "\","
           << "\"port\":" << node_.port() << ","
           << "\"crashed\":" << (node_.is_crashed() ? "true" : "false")
           << "},";

        ss << "\"configuredNeighbors\":[";
        for (size_t i = 0; i < configured_neighbors.size(); ++i) {
            if (i) ss << ",";
            ss << "\"" << json_escape(configured_neighbors[i]) << "\"";
        }
        ss << "],";

        ss << "\"downedLinks\":[";
        for (size_t i = 0; i < downed.size(); ++i) {
            if (i) ss << ",";
            ss << "\"" << json_escape(downed[i]) << "\"";
        }
        ss << "],";

        ss << "\"routes\":[";
        for (size_t i = 0; i < routes.size(); ++i) {
            if (i) ss << ",";
            ss << "{\"dest\":\"" << json_escape(routes[i].dest)
               << "\",\"nextHop\":\"" << json_escape(routes[i].next_hop)
               << "\",\"cost\":" << routes[i].cost << "}";
        }
        ss << "],";

        ss << "\"neighbors\":[";
        for (size_t i = 0; i < neighbors.size(); ++i) {
            if (i) ss << ",";
            int64_t age_ms = -1;
            if (neighbors[i].last_hello_time.time_since_epoch().count() != 0) {
                age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - neighbors[i].last_hello_time).count();
            }
            ss << "{\"id\":\"" << json_escape(neighbors[i].id)
               << "\",\"state\":\"" << adj_state_str(neighbors[i].state)
               << "\",\"lastHelloMs\":" << age_ms
               << ",\"helloMs\":" << neighbors[i].peer_hello_int_ms
               << ",\"deadMs\":" << neighbors[i].peer_dead_int_ms << "}";
        }
        ss << "],";

        ss << "\"lsdb\":[";
        for (size_t i = 0; i < lsdb.size(); ++i) {
            if (i) ss << ",";
            ss << "{\"originator\":\"" << json_escape(lsdb[i].originator_id)
               << "\",\"seq\":" << lsdb[i].seq_num
               << ",\"age\":" << lsdb[i].age_secs
               << ",\"links\":[";
            for (size_t j = 0; j < lsdb[i].links.size(); ++j) {
                if (j) ss << ",";
                ss << "{\"to\":\"" << json_escape(lsdb[i].links[j].neighbor_id)
                   << "\",\"cost\":" << lsdb[i].links[j].cost << "}";
            }
            ss << "]}";
        }
        ss << "],";

        ss << "\"topology\":{";
        ss << "\"nodes\":[";
        for (size_t i = 0; i < topo_.nodes.size(); ++i) {
            if (i) ss << ",";
            ss << "{\"id\":\"" << json_escape(topo_.nodes[i].id)
               << "\",\"host\":\"" << json_escape(topo_.nodes[i].host)
               << "\",\"port\":" << topo_.nodes[i].port << "}";
        }
        ss << "],\"links\":[";
        for (size_t i = 0; i < topo_.links.size(); ++i) {
            if (i) ss << ",";
            ss << "{\"from\":\"" << json_escape(topo_.links[i].from)
               << "\",\"to\":\"" << json_escape(topo_.links[i].to)
               << "\",\"cost\":" << topo_.links[i].cost << "}";
        }
        ss << "]},";

        ss << "\"stats\":{"
           << "\"injected\":" << stats.injected << ","
           << "\"forwarded\":" << stats.forwarded << ","
           << "\"delivered\":" << stats.delivered << ","
           << "\"droppedTtl\":" << stats.dropped_ttl << ","
           << "\"droppedNoRoute\":" << stats.dropped_no_route << ","
           << "\"droppedQueueFull\":" << stats.dropped_queue_full << ","
           << "\"avgLatencyUs\":" << std::fixed << std::setprecision(1)
           << stats.avg_latency_us() << ","
           << "\"latencySamples\":" << stats.latency_samples
           << "},";

        ss << "\"logs\":[";
        for (size_t i = 0; i < logs.size(); ++i) {
            if (i) ss << ",";
            ss << "\"" << json_escape(logs[i]) << "\"";
        }
        ss << "]";
        ss << "}";
        return ss.str();
    }

    static std::string response(const std::string& status,
                                const std::string& content_type,
                                const std::string& body) {
        std::ostringstream hdr;
        hdr << "HTTP/1.1 " << status << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Cache-Control: no-store\r\n"
            << "Connection: close\r\n"
            << "\r\n";
        return hdr.str() + body;
    }

    static std::string json_ok(const std::string& message) {
        return response("200 OK", "application/json; charset=utf-8",
                        "{\"ok\":true,\"message\":\"" + json_escape(message) + "\"}");
    }

    static std::string json_error(const std::string& message,
                                  const std::string& status) {
        return response(status, "application/json; charset=utf-8",
                        "{\"ok\":false,\"error\":\"" + json_escape(message) + "\"}");
    }

    static std::map<std::string, std::string> parse_query(const std::string& query) {
        std::map<std::string, std::string> params;
        size_t pos = 0;
        while (pos <= query.size()) {
            size_t amp = query.find('&', pos);
            std::string item = query.substr(pos, amp == std::string::npos
                                                  ? std::string::npos
                                                  : amp - pos);
            if (!item.empty()) {
                size_t eq = item.find('=');
                std::string key = url_decode(item.substr(0, eq));
                std::string val = eq == std::string::npos
                    ? ""
                    : url_decode(item.substr(eq + 1));
                params[key] = val;
            }
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
        return params;
    }

    static std::string url_decode(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '+') {
                out.push_back(' ');
            } else if (in[i] == '%' && i + 2 < in.size() &&
                       std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
                       std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
                std::string hex = in.substr(i + 1, 2);
                char ch = static_cast<char>(std::strtol(hex.c_str(), nullptr, 16));
                out.push_back(ch);
                i += 2;
            } else {
                out.push_back(in[i]);
            }
        }
        return out;
    }

    static int parse_int(const std::string& text, int fallback, int lo, int hi) {
        if (text.empty()) return fallback;
        try {
            int value = std::stoi(text);
            return std::max(lo, std::min(hi, value));
        } catch (...) {
            return fallback;
        }
    }

    static std::string json_escape(const std::string& in) {
        std::ostringstream ss;
        for (unsigned char ch : in) {
            switch (ch) {
                case '\\': ss << "\\\\"; break;
                case '"':  ss << "\\\""; break;
                case '\n': ss << "\\n"; break;
                case '\r': ss << "\\r"; break;
                case '\t': ss << "\\t"; break;
                default:
                    if (ch < 0x20) {
                        ss << "\\u" << std::hex << std::setw(4)
                           << std::setfill('0') << static_cast<int>(ch)
                           << std::dec << std::setfill(' ');
                    } else {
                        ss << static_cast<char>(ch);
                    }
            }
        }
        return ss.str();
    }

    static std::string html_page() {
        return R"HTML(<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Mini-EOS UI</title>
  <style>
    :root {
      color-scheme: light;
      --black: #000;
      --white: #fff;
      --gray: #f2f2f2;
      --line: #111;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      background: var(--white);
      color: var(--black);
      font: 14px/1.45 Arial, Helvetica, sans-serif;
      letter-spacing: 0;
    }
    header {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 16px;
      padding: 14px 18px;
      background: var(--black);
      color: var(--white);
      border-bottom: 1px solid var(--black);
    }
    h1, h2 {
      margin: 0;
      font-size: 18px;
      font-weight: 700;
    }
    h2 {
      padding-bottom: 8px;
      border-bottom: 1px solid var(--black);
      font-size: 14px;
      text-transform: uppercase;
    }
    main {
      width: min(1400px, 100%);
      margin: 0 auto;
      padding: 14px;
      display: grid;
      grid-template-columns: repeat(12, 1fr);
      gap: 12px;
    }
    section {
      border: 1px solid var(--black);
      background: var(--white);
      padding: 12px;
      min-width: 0;
    }
    .span-3 { grid-column: span 3; }
    .span-4 { grid-column: span 4; }
    .span-5 { grid-column: span 5; }
    .span-6 { grid-column: span 6; }
    .span-7 { grid-column: span 7; }
    .span-8 { grid-column: span 8; }
    .span-12 { grid-column: span 12; }
    .status {
      display: flex;
      align-items: center;
      gap: 8px;
      flex-wrap: wrap;
      font-weight: 700;
    }
    .pill {
      display: inline-flex;
      align-items: center;
      min-height: 24px;
      padding: 2px 8px;
      border: 1px solid currentColor;
      background: var(--white);
      color: var(--black);
      white-space: nowrap;
    }
    header .pill {
      background: var(--black);
      color: var(--white);
      border-color: var(--white);
    }
    .bad { background: var(--black); color: var(--white); }
    table {
      width: 100%;
      border-collapse: collapse;
      table-layout: fixed;
      margin-top: 10px;
    }
    th, td {
      padding: 7px 6px;
      border-bottom: 1px solid var(--line);
      text-align: left;
      vertical-align: top;
      word-break: break-word;
    }
    th {
      background: var(--gray);
      font-size: 12px;
      text-transform: uppercase;
    }
    button, select, input {
      min-height: 34px;
      border: 1px solid var(--black);
      border-radius: 0;
      background: var(--white);
      color: var(--black);
      font: inherit;
    }
    button {
      padding: 6px 10px;
      cursor: pointer;
      font-weight: 700;
    }
    button:hover, button:focus {
      background: var(--black);
      color: var(--white);
      outline: none;
    }
    select, input {
      padding: 6px 8px;
      width: 100%;
    }
    .controls {
      display: grid;
      grid-template-columns: repeat(2, minmax(0, 1fr));
      gap: 8px;
      margin-top: 10px;
    }
    .full { grid-column: 1 / -1; }
    .metric-grid {
      display: grid;
      grid-template-columns: repeat(2, minmax(0, 1fr));
      gap: 8px;
      margin-top: 10px;
    }
    .metric {
      border: 1px solid var(--black);
      padding: 8px;
      min-height: 58px;
    }
    .metric b {
      display: block;
      font-size: 20px;
      line-height: 1.1;
      overflow-wrap: anywhere;
    }
    .metric span {
      font-size: 12px;
      text-transform: uppercase;
    }
    .topology-view {
      width: 100%;
      min-height: 330px;
      margin-top: 10px;
      border: 1px solid var(--black);
      background: var(--white);
    }
    svg { display: block; width: 100%; height: 330px; }
    pre {
      min-height: 220px;
      max-height: 360px;
      overflow: auto;
      margin: 10px 0 0;
      padding: 10px;
      border: 1px solid var(--black);
      background: var(--white);
      white-space: pre-wrap;
      overflow-wrap: anywhere;
    }
    .empty {
      margin-top: 10px;
      padding: 12px;
      border: 1px solid var(--black);
      background: var(--gray);
    }
    @media (max-width: 900px) {
      main { grid-template-columns: 1fr; }
      .span-3, .span-4, .span-5, .span-6, .span-7, .span-8, .span-12 {
        grid-column: span 1;
      }
      header { align-items: flex-start; flex-direction: column; }
      .controls, .metric-grid { grid-template-columns: 1fr; }
    }
  </style>
</head>
<body>
  <header>
    <h1>Mini-EOS <span id="nodeTitle">Node</span></h1>
    <div class="status">
      <span class="pill" id="runState">Loading</span>
      <span class="pill" id="nodePort">Port</span>
      <span class="pill" id="updatedAt">Waiting</span>
    </div>
  </header>

  <main>
    <section class="span-4">
      <h2>Controls</h2>
      <div class="controls">
        <button id="crashBtn">Crash</button>
        <button id="recoverBtn">Recover</button>
        <button id="clearBtn" class="full">Clear Metrics</button>
        <select id="peerSelect" aria-label="Peer"></select>
        <button id="downBtn">Link Down</button>
        <select id="upPeerSelect" aria-label="Down peer"></select>
        <button id="upBtn">Link Up</button>
        <select id="targetSelect" aria-label="Packet target"></select>
        <input id="ttlInput" aria-label="TTL" type="number" min="1" max="64" value="64">
        <button id="sendBtn" class="full">Send Packet</button>
      </div>
    </section>

    <section class="span-8">
      <h2>Topology</h2>
      <div class="topology-view" id="topologyView"></div>
    </section>

    <section class="span-4">
      <h2>Stats</h2>
      <div class="metric-grid" id="statsGrid"></div>
    </section>

    <section class="span-4">
      <h2>Neighbors</h2>
      <div id="neighbors"></div>
    </section>

    <section class="span-4">
      <h2>Routes</h2>
      <div id="routes"></div>
    </section>

    <section class="span-6">
      <h2>LSDB</h2>
      <div id="lsdb"></div>
    </section>

    <section class="span-6">
      <h2>Logs</h2>
      <pre id="logs"></pre>
    </section>
  </main>

  <script>
    let state = null;

    const $ = (id) => document.getElementById(id);
    const esc = (value) => String(value ?? '').replace(/[&<>"']/g, (c) => ({
      '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
    }[c]));

    function table(rows, columns) {
      if (!rows.length) return '<div class="empty">No data</div>';
      return '<table><thead><tr>' + columns.map(c => '<th>' + esc(c.label) + '</th>').join('') +
        '</tr></thead><tbody>' + rows.map(row => '<tr>' + columns.map(c =>
          '<td>' + esc(c.value(row)) + '</td>').join('') + '</tr>').join('') + '</tbody></table>';
    }

    async function api(path) {
      const response = await fetch(path, { method: 'POST' });
      if (!response.ok) {
        const body = await response.json().catch(() => ({ error: response.statusText }));
        throw new Error(body.error || response.statusText);
      }
      await refresh();
    }

    function fillSelect(select, values, fallback) {
      const current = select.value;
      select.innerHTML = '';
      const items = values.length ? values : fallback;
      for (const value of items) {
        const opt = document.createElement('option');
        opt.value = value;
        opt.textContent = value;
        select.appendChild(opt);
      }
      if (items.includes(current)) select.value = current;
    }

    function renderStats(stats) {
      const items = [
        ['Injected', stats.injected],
        ['Forwarded', stats.forwarded],
        ['Delivered', stats.delivered],
        ['TTL Drops', stats.droppedTtl],
        ['No Route Drops', stats.droppedNoRoute],
        ['Queue Drops', stats.droppedQueueFull],
        ['Avg Latency', `${stats.avgLatencyUs} us`],
        ['Samples', stats.latencySamples]
      ];
      $('statsGrid').innerHTML = items.map(([label, value]) =>
        `<div class="metric"><b>${esc(value)}</b><span>${esc(label)}</span></div>`).join('');
    }

    function renderTopology(data) {
      const nodes = data.topology.nodes;
      const links = data.topology.links;
      const down = new Set(data.downedLinks || []);
      if (!nodes.length) {
        $('topologyView').innerHTML = '<div class="empty">No topology</div>';
        return;
      }
      const w = 700;
      const h = 330;
      const cx = w / 2;
      const cy = h / 2;
      const radius = Math.min(w, h) * 0.34;
      const pos = new Map();
      nodes.forEach((node, i) => {
        const angle = -Math.PI / 2 + (Math.PI * 2 * i / nodes.length);
        pos.set(node.id, {
          x: cx + Math.cos(angle) * radius,
          y: cy + Math.sin(angle) * radius
        });
      });
      const linkSvg = links.map(link => {
        const a = pos.get(link.from);
        const b = pos.get(link.to);
        if (!a || !b) return '';
        const broken = down.has(link.from) || down.has(link.to);
        const dash = broken ? ' stroke-dasharray="7 5"' : '';
        return `<line x1="${a.x}" y1="${a.y}" x2="${b.x}" y2="${b.y}" stroke="#000" stroke-width="${broken ? 3 : 2}"${dash}/>` +
          `<text x="${(a.x + b.x) / 2}" y="${(a.y + b.y) / 2 - 6}" text-anchor="middle" font-size="12">${esc(link.cost)}</text>`;
      }).join('');
      const nodeSvg = nodes.map(node => {
        const p = pos.get(node.id);
        const current = node.id === data.node.id;
        const disabled = data.node.crashed && current;
        return `<circle cx="${p.x}" cy="${p.y}" r="24" fill="${current ? '#000' : '#fff'}" stroke="#000" stroke-width="2"/>` +
          `<text x="${p.x}" y="${p.y + 5}" text-anchor="middle" font-size="15" font-weight="700" fill="${current ? '#fff' : '#000'}">${esc(node.id)}</text>` +
          (disabled ? `<line x1="${p.x - 18}" y1="${p.y - 18}" x2="${p.x + 18}" y2="${p.y + 18}" stroke="#fff" stroke-width="3"/>` : '');
      }).join('');
      $('topologyView').innerHTML = `<svg viewBox="0 0 ${w} ${h}" role="img" aria-label="Network topology">${linkSvg}${nodeSvg}</svg>`;
    }

    function render(data) {
      state = data;
      $('nodeTitle').textContent = `Node ${data.node.id}`;
      $('runState').textContent = data.node.crashed ? 'Crashed' : 'Running';
      $('runState').className = data.node.crashed ? 'pill bad' : 'pill';
      $('nodePort').textContent = `Port ${data.node.port}`;
      $('updatedAt').textContent = new Date().toLocaleTimeString();

      fillSelect($('peerSelect'), data.configuredNeighbors, ['']);
      fillSelect($('upPeerSelect'), data.downedLinks, data.configuredNeighbors);
      fillSelect($('targetSelect'), data.topology.nodes.map(n => n.id).filter(id => id !== data.node.id), ['']);

      renderTopology(data);
      renderStats(data.stats);
      $('neighbors').innerHTML = table(data.neighbors, [
        { label: 'Peer', value: r => r.id },
        { label: 'State', value: r => r.state },
        { label: 'Last Hello', value: r => r.lastHelloMs < 0 ? 'n/a' : `${r.lastHelloMs} ms` }
      ]);
      $('routes').innerHTML = table(data.routes, [
        { label: 'Dest', value: r => r.dest },
        { label: 'Next Hop', value: r => r.nextHop },
        { label: 'Cost', value: r => r.cost }
      ]);
      $('lsdb').innerHTML = table(data.lsdb, [
        { label: 'Origin', value: r => r.originator },
        { label: 'Seq', value: r => r.seq },
        { label: 'Links', value: r => r.links.map(l => `${l.to}:${l.cost}`).join(', ') || 'none' }
      ]);
      $('logs').textContent = data.logs.join('\n');
    }

    async function refresh() {
      try {
        const response = await fetch('/api/state', { cache: 'no-store' });
        render(await response.json());
      } catch (err) {
        $('runState').textContent = 'Offline';
        $('runState').className = 'pill bad';
      }
    }

    $('crashBtn').onclick = () => api('/api/crash');
    $('recoverBtn').onclick = () => api('/api/recovery');
    $('clearBtn').onclick = () => api('/api/clear-metrics');
    $('downBtn').onclick = () => api('/api/link-down?peer=' + encodeURIComponent($('peerSelect').value));
    $('upBtn').onclick = () => api('/api/link-up?peer=' + encodeURIComponent($('upPeerSelect').value));
    $('sendBtn').onclick = () => api('/api/send?target=' + encodeURIComponent($('targetSelect').value) +
      '&ttl=' + encodeURIComponent($('ttlInput').value || '64'));

    refresh();
    setInterval(refresh, 1000);
  </script>
</body>
</html>
)HTML";
    }

    int port_;
    Node& node_;
    const TopologyConfig& topo_;
    socket_t listen_sock_{ INVALID_SOCK };
    std::atomic<bool> running_{ false };
    std::thread thread_;
};
