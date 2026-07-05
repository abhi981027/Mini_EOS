#include "node.hpp"
#include "../../include/metrics.hpp"

#include "../routing/dijkstra.hpp"
#include <limits>

static Counter&   m_spf_runs      = METRICS.counter  ("minieos_spf_runs_total",              "SPF computations run");
static Histogram& m_spf_us        = METRICS.histogram ("minieos_spf_duration_microseconds",
                                                        {100.0,500.0,1000.0,5000.0,10000.0,100000.0},
                                                        "SPF wall-clock time in µs");
static Gauge&     m_routes        = METRICS.gauge     ("minieos_routes_installed",            "Routes in RIB");
static Counter&   m_recomputes    = METRICS.counter   ("minieos_route_recomputes_total",      "Route table recomputations");
static Counter&   m_hellos_sent   = METRICS.counter   ("minieos_hellos_sent_total",           "Hello messages sent");
static Counter&   m_lsa_flooded   = METRICS.counter   ("minieos_lsa_flooded_total",           "LSA copies propagated by flooding");
static Counter&   m_link_failures = METRICS.counter   ("minieos_link_failures_total",         "Simulated link-down events");
static Counter&   m_node_crashes  = METRICS.counter   ("minieos_node_crashes_total",          "Simulated node crash events");

Node::Node(const NodeConfig& own_config, const TopologyConfig& topo)
    : id_(own_config.id), port_(own_config.port), topo_(topo)
{
    Logger::instance().set_node_id(id_);
    last_lsa_gen_ = std::chrono::steady_clock::now();

    // ── Link-cost map ──────────────────────────────────────────────────────
    for (const auto& link : topo.links) {
        if      (link.from == id_) link_costs_[link.to]   = link.cost;
        else if (link.to   == id_) link_costs_[link.from] = link.cost;
    }

    // ── Subsystems ────────────────────────────────────────────────────────
    fail_mgr_ = std::make_unique<FailureManager>();
    nbr_mgr_  = std::make_unique<NeighborManager>(id_);
    lsdb_     = std::make_unique<LSDB>(id_);
    rib_      = std::make_unique<RoutingTable>();

    pkt_engine_ = std::make_unique<PacketEngine>(
        id_,
        &lfrib_,
        // deliver_fn: auto-reply to PING, notify CLI for PING_REPLY
        [this](const Packet& pkt) {
            const std::string& pl = pkt.payload;
            if (pl.rfind("PING:", 0) == 0) {
                // Auto-reply: swap src/dst, change prefix
                std::string reply_payload = "PING_REPLY:" + pl.substr(5);
                pkt_engine_->originate(pkt.src_node, reply_payload, 64);
            }
            if (deliver_fn_) deliver_fn_(pkt);
        },
        // ttl_exceeded_fn: send CTRL back to originator; notify local CLI
        [this](const Packet& pkt) {
            // Notify waiting traceroute session on the originator
            if (pkt.src_node != id_) {
                Message ctrl;
                ctrl.type      = MsgType::CTRL;
                ctrl.from_node = id_;
                ctrl.to_node   = pkt.src_node;
                ctrl.seq_num   = pkt.packet_id;
                ctrl.set("CTRL_TYPE",  "TTL_EXCEEDED");
                ctrl.set("PKT_ID",     std::to_string(pkt.packet_id));
                ctrl.set("HOP",        id_);
                ctrl.set("SENT_US",    std::to_string(pkt.created_us));
                // Route back via RIB
                auto route = rib_->lookup(pkt.src_node);
                if (route) send_to(route->next_hop, ctrl);
            }
            // Also notify if the originator was us (shouldn't happen normally)
            if (ttl_notify_fn_ && pkt.src_node == id_)
                ttl_notify_fn_(pkt.packet_id, id_, pkt.created_us);
        }
    );

    // ── Adjacency → LSA pipeline ─────────────────────────────────────────
    nbr_mgr_->subscribe([this](const AdjacencyEvent& ev) {
        if (ev.type == AdjEventType::NEIGHBOR_UP ||
            ev.type == AdjEventType::NEIGHBOR_DOWN) {
            LOG_INFO("Node", "Adjacency: " << ev.neighbor_id
                             << " " << adj_state_str(ev.old_state)
                             << " -> " << adj_state_str(ev.new_state));
            regenerate_own_lsa();
        }
    });

    // ── LSDB change → route recomputation ────────────────────────────────
    lsdb_->on_change([this](const LSAEntry&) { recompute_routes(); });

    // ── LSA age-out → route recomputation ────────────────────────────────
    lsdb_->on_expire([this](const std::string& id) {
        LOG_WARN("Node", "LSA aged out for " << id << " — recomputing routes");
        recompute_routes();
    });

    // ── TCP server ────────────────────────────────────────────────────────
    server_ = std::make_unique<TCPServer>(port_, id_);
    server_->set_message_handler([this](Message m){ dispatch(std::move(m)); });

    // ── One TCPClient per topology link ──────────────────────────────────
    std::lock_guard<std::mutex> lk(clients_mutex_);
    for (const auto& link : topo.links) {
        std::string peer_id;
        if      (link.from == id_) peer_id = link.to;
        else if (link.to   == id_) peer_id = link.from;
        else continue;

        if (clients_.count(peer_id)) continue;
        const NodeConfig* pc = topo.find_node(peer_id);
        if (!pc) { LOG_WARN("Node", "Unknown peer: " << peer_id); continue; }

        auto client = std::make_unique<TCPClient>(id_, peer_id, pc->host, pc->port);
        client->set_message_handler([this](Message m){ dispatch(std::move(m)); });
        clients_[peer_id] = std::move(client);
    }
}

Node::~Node() { stop(); }

// ─── Lifecycle ────────────────────────────────────────────────────────────────

void Node::run() {
    running_.store(true);

    nbr_mgr_->start();
    pkt_engine_->start();
    lsdb_->start_ager(1);

    if (!server_->start()) {
        LOG_ERROR("Node", "Failed to bind port " << port_);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        for (auto& kv : clients_) kv.second->start();
    }

    hello_thread_       = std::thread(&Node::hello_loop,       this);
    lsa_refresh_thread_ = std::thread(&Node::lsa_refresh_loop, this);

    LOG_INFO("Node", "Running on port " << port_
                     << " (" << pkt_engine_->num_workers() << " fwd workers)");
    while (running_.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void Node::stop() {
    if (!running_.exchange(false)) return;

    lsdb_->stop_ager();
    pkt_engine_->stop();
    nbr_mgr_->stop();
    server_->stop();
    {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        for (auto& kv : clients_) kv.second->stop();
    }
    if (hello_thread_.joinable())       hello_thread_.join();
    if (lsa_refresh_thread_.joinable()) lsa_refresh_thread_.join();
    LOG_INFO("Node", "Stopped");
}

// ─── Message dispatch ─────────────────────────────────────────────────────────

void Node::dispatch(Message msg) {
    // Drop all protocol traffic when crashed
    if (fail_mgr_->is_crashed()) return;

    switch (msg.type) {
        case MsgType::HANDSHAKE: on_handshake(msg); break;
        case MsgType::HELLO:     on_hello(msg);     break;
        case MsgType::HELLO_ACK: on_hello_ack(msg); break;
        case MsgType::LSA:       on_lsa(msg);       break;
        case MsgType::DATA:      on_data(msg);      break;
        case MsgType::CTRL:      on_ctrl(msg);      break;
        default:                 on_unknown(msg);   break;
    }
}

// ─── Message handlers ─────────────────────────────────────────────────────────

void Node::on_handshake(const Message& msg) {
    LOG_INFO("Node", "Handshake from " << msg.from_node);
}

void Node::on_hello(const Message& msg) {
    // Ignore hellos from links we've taken down
    if (fail_mgr_->is_link_down(msg.from_node)) return;

    nbr_mgr_->on_hello_received(msg);

    Message ack;
    ack.type      = MsgType::HELLO_ACK;
    ack.from_node = id_;
    ack.to_node   = msg.from_node;
    ack.seq_num   = msg.seq_num;
    send_to(msg.from_node, ack);
}

void Node::on_hello_ack(const Message& msg) {
    LOG_DEBUG("Node", "HELLO_ACK from " << msg.from_node);
}

void Node::on_lsa(const Message& msg) {
    LSAEntry entry;
    try { entry = LSAEntry::from_message(msg); }
    catch (const std::exception& ex) {
        LOG_WARN("Node", "Malformed LSA from " << msg.from_node << ": " << ex.what());
        return;
    }
    if (entry.originator_id == id_) return;

    if (lsdb_->update(entry) == LSDB::UpdateResult::NEWER)
        flood_lsa(entry, msg.from_node);
}

void Node::on_data(const Message& msg) { pkt_engine_->inject(msg); }
void Node::on_ctrl(const Message& msg) {
    const std::string& ct = msg.get("CTRL_TYPE");
    if (ct == "TTL_EXCEEDED") {
        uint32_t pkt_id  = 0;
        int64_t  sent_us = 0;
        const std::string& id_s = msg.get("PKT_ID");
        const std::string& su_s = msg.get("SENT_US");
        const std::string& hop  = msg.get("HOP");
        if (!id_s.empty()) pkt_id  = static_cast<uint32_t>(std::stoul(id_s));
        if (!su_s.empty()) sent_us = std::stoll(su_s);
        LOG_DEBUG("Node", "TTL_EXCEEDED pkt=" << pkt_id << " hop=" << hop);
        if (ttl_notify_fn_) ttl_notify_fn_(pkt_id, hop, sent_us);
    } else {
        LOG_DEBUG("Node", "CTRL from " << msg.from_node
                          << (ct.empty() ? "" : " type=" + ct));
    }
}
void Node::on_unknown(const Message& msg) {
    LOG_WARN("Node", "Unknown type=" << msg_type_str(msg.type)
                     << " from=" << msg.from_node);
}

// ─── Send helpers ────────────────────────────────────────────────────────────

bool Node::send_to(const std::string& dest_id, const Message& msg) {
    std::lock_guard<std::mutex> lk(clients_mutex_);
    auto it = clients_.find(dest_id);
    if (it == clients_.end() || !it->second->is_connected()) return false;
    return it->second->send(msg);
}

void Node::broadcast(const Message& msg) {
    std::lock_guard<std::mutex> lk(clients_mutex_);
    for (auto& kv : clients_)
        if (kv.second->is_connected()) kv.second->send(msg);
}

void Node::on_adjacency(AdjacencyCallback cb) { nbr_mgr_->subscribe(std::move(cb)); }

// ─── Failure simulation ───────────────────────────────────────────────────────

void Node::simulate_link_down(const std::string& peer_id) {
    m_link_failures.inc();
    LOG_WARN("Node", "simulate_link_down: " << peer_id);

    // 1. Record failure
    fail_mgr_->inject_link_down(peer_id);

    // 2. Admin-down the client: stops reconnecting
    {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        auto it = clients_.find(peer_id);
        if (it != clients_.end()) it->second->set_admin_down(true);
    }

    // 3. Immediately drive FSM to DOWN → fires NEIGHBOR_DOWN → regenerate_own_lsa
    nbr_mgr_->force_down(peer_id);
}

void Node::simulate_link_up(const std::string& peer_id) {
    LOG_INFO("Node", "simulate_link_up: " << peer_id);

    // 1. Clear failure state
    fail_mgr_->inject_link_up(peer_id);

    // 2. Re-enable the client: reconnect loop resumes
    {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        auto it = clients_.find(peer_id);
        if (it != clients_.end()) it->second->set_admin_down(false);
    }
    // Recovery is automatic: TCPClient reconnects → handshake → hellos → TWO_WAY
}

void Node::simulate_crash() {
    m_node_crashes.inc();
    LOG_WARN("Node", "simulate_crash: going silent");

    // 1. Record crash
    fail_mgr_->inject_node_crash();

    // 2. Immediately drive all neighbors DOWN (fires callbacks → LSA with 0 links)
    nbr_mgr_->force_all_down();

    // 3. Admin-down all clients (stop reconnecting)
    std::lock_guard<std::mutex> lk(clients_mutex_);
    for (auto& kv : clients_) kv.second->set_admin_down(true);
    // dispatch() drops all incoming messages while crashed_.
    // Remote nodes detect us as DOWN via dead timer.
}

void Node::simulate_recovery() {
    LOG_INFO("Node", "simulate_recovery: resuming");

    // 1. Clear all failure state
    fail_mgr_->inject_node_recovery();

    // 2. Re-enable all clients
    {
        std::lock_guard<std::mutex> lk(clients_mutex_);
        for (auto& kv : clients_) kv.second->set_admin_down(false);
    }
    // hello_loop will resume sending on next tick; TWO_WAY re-established naturally.
}

// ─── Failure queries ─────────────────────────────────────────────────────────

bool Node::is_link_down(const std::string& peer_id) const {
    return fail_mgr_->is_link_down(peer_id);
}
bool Node::is_crashed() const { return fail_mgr_->is_crashed(); }
std::vector<std::string> Node::downed_links() const { return fail_mgr_->downed_links(); }
std::vector<FailureEvent> Node::failure_log() const { return fail_mgr_->event_log(); }

// ─── Packet origination ──────────────────────────────────────────────────────

uint32_t Node::originate_packet(const std::string& dst, const std::string& payload,
                                 uint8_t ttl) {
    return pkt_engine_->originate(dst, payload, ttl);
}

// ─── LSA helpers ─────────────────────────────────────────────────────────────

bool Node::lsa_rate_limited() const {
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - last_lsa_gen_).count();
    if (elapsed < MIN_LS_INTERVAL_MS) {
        LOG_DEBUG("Node", "LSA suppressed (" << elapsed << "ms < "
                          << MIN_LS_INTERVAL_MS << "ms)");
        return true;
    }
    return false;
}

void Node::regenerate_own_lsa() {
    if (lsa_rate_limited()) return;

    auto two_way = nbr_mgr_->two_way_neighbors();

    LSAEntry own;
    own.originator_id = id_;
    own.seq_num       = ++own_lsa_seq_;
    own.age_secs      = 0;
    own.installed_at  = std::chrono::steady_clock::now();
    last_lsa_gen_     = own.installed_at;

    for (const auto& peer : two_way) {
        LSALink lk;
        lk.neighbor_id = peer;
        auto it = link_costs_.find(peer);
        lk.cost = (it != link_costs_.end()) ? it->second : 1;
        own.links.push_back(lk);
    }

    lsdb_->update(own);
    LOG_INFO("Node", "Generated own LSA seq=" << own.seq_num
                     << " links=" << own.links.size());
    flood_lsa(own);
}

void Node::flood_lsa(const LSAEntry& entry, const std::string& exclude_peer) {
    for (const auto& peer : nbr_mgr_->two_way_neighbors()) {
        if (peer == exclude_peer) continue;
        Message lsa_msg = entry.to_message(id_, peer);
        if (send_to(peer, lsa_msg)) m_lsa_flooded.inc();
    }
}

// ─── Dijkstra + RIB ──────────────────────────────────────────────────────────

void Node::recompute_routes() {
    AdjacencyList g = lsdb_->build_adjacency_list();
    if (g.empty()) return;

    NodeId src = g.lookup(id_);
    if (src == INVALID_NODE) return;

    m_recomputes.inc();
    auto t0  = std::chrono::steady_clock::now();
    auto spt = dijkstra(src, g);
    auto us  = std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - t0).count();
    m_spf_runs.inc();
    m_spf_us.observe(static_cast<double>(us));

    // ── Install into CLI routing table (mutex-based, fine for read-rarely) ─
    rib_->install(id_, g, spt);

    // ── Install into LockFreeRIB (C++20 atomic<shared_ptr>, lock-free) ────
    // Pre-resolve TCPClient* per next-hop so workers never touch clients_mutex_.
    {
        FwdMap fwd;
        fwd.reserve(g.num_nodes());

        std::lock_guard<std::mutex> lk(clients_mutex_);
        for (NodeId nid = 0; nid < static_cast<NodeId>(g.num_nodes()); ++nid) {
            if (spt[nid].cost == std::numeric_limits<int>::max()) continue;
            if (spt[nid].next_hop == INVALID_NODE) continue;

            const std::string& dest    = g.names[nid];
            const std::string& nh_name = g.names[spt[nid].next_hop];
            if (dest == id_) continue;

            FwdEntry fe;
            fe.dest        = dest;
            fe.next_hop_id = nh_name;
            fe.cost        = spt[nid].cost;

            auto it = clients_.find(nh_name);
            fe.client = (it != clients_.end()) ? it->second.get() : nullptr;
            fwd[dest] = std::move(fe);
        }
        lfrib_.install(std::move(fwd));
    }
    // Notify workers that the RIB has changed (they reload their shadow)
    pkt_engine_->rib_gen_.fetch_add(1, std::memory_order_release);

    m_routes.set(static_cast<int64_t>(rib_->all_routes().size()));
    LOG_INFO("Node", "SPF: " << g.num_nodes() << " nodes in " << us
                     << " µs → " << rib_->all_routes().size() << " routes");
    rib_->dump();
    lsdb_->dump();
}

// ─── Background loops ─────────────────────────────────────────────────────────

void Node::hello_loop() {
    while (running_.load()) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(nbr_mgr_->hello_interval_ms()));
        if (!running_.load()) break;

        // Suppress all hellos when crashed
        if (fail_mgr_->is_crashed()) continue;

        HelloParams params = nbr_mgr_->build_hello_params();
        std::lock_guard<std::mutex> lk(clients_mutex_);
        for (auto& kv : clients_) {
            if (!kv.second->is_connected()) continue;
            // Skip links that have been administratively taken down
            if (fail_mgr_->is_link_down(kv.first)) continue;

            Message hello = HelloProtocol::build_hello(
                id_, kv.first, ++hello_seq_, params);
            kv.second->send(hello);
            m_hellos_sent.inc();
        }
    }
}

void Node::lsa_refresh_loop() {
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!running_.load()) break;
        if (fail_mgr_->is_crashed()) continue;   // silent during crash

        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::steady_clock::now() - last_lsa_gen_).count();
        if (elapsed >= LSA_REFRESH_INTERVAL_S) {
            LOG_DEBUG("Node", "Periodic LSA refresh");
            regenerate_own_lsa();
        }
    }
}

// ─── Queries ─────────────────────────────────────────────────────────────────

std::vector<RouteEntry>     Node::get_routes()       const { return rib_->all_routes(); }
std::vector<NeighborRecord> Node::get_neighbors()    const { return nbr_mgr_->snapshot(); }
std::vector<LSAEntry>       Node::get_lsdb()         const { return lsdb_->snapshot(); }
EngineStats                 Node::get_engine_stats() const { return pkt_engine_->stats(); }
