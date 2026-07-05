#include "neighbor_manager.hpp"
#include "../../include/metrics.hpp"

#include <algorithm>
#include <sstream>

static Counter& m_adj_up      = METRICS.counter("minieos_adjacency_established_total", "TWO_WAY adjacencies formed");
static Counter& m_adj_down    = METRICS.counter("minieos_adjacency_lost_total",         "Adjacencies lost");
static Counter& m_hellos_recv = METRICS.counter("minieos_hellos_received_total",        "Hello messages received");
static Gauge&   m_neighbors   = METRICS.gauge  ("minieos_neighbors_active",             "Current TWO_WAY neighbors");

NeighborManager::NeighborManager(std::string own_id, int hello_interval_ms)
    : own_id_(std::move(own_id))
    , hello_interval_ms_(hello_interval_ms)
{}

NeighborManager::~NeighborManager() { stop(); }

void NeighborManager::start() {
    running_.store(true);
    watchdog_thread_ = std::thread(&NeighborManager::watchdog_loop, this);
    LOG_INFO("NbrMgr", "Started (hello=" << hello_interval_ms_
                        << "ms dead=" << dead_interval_ms() << "ms)");
}

void NeighborManager::stop() {
    if (!running_.exchange(false)) return;
    if (watchdog_thread_.joinable()) watchdog_thread_.join();
    LOG_INFO("NbrMgr", "Stopped");
}

void NeighborManager::subscribe(AdjacencyCallback cb) {
    std::lock_guard<std::mutex> lk(sub_mutex_);
    subscribers_.push_back(std::move(cb));
}

// ─── Hello processing ─────────────────────────────────────────────────────────
// Pattern: hold table_mutex_ only for FSM mutation, collect events, release lock,
// THEN fire callbacks — prevents re-entrant deadlock when callbacks call back
// into NeighborManager (e.g. two_way_neighbors()).

void NeighborManager::on_hello_received(const Message& msg) {
    const std::string& peer_id = msg.from_node;
    m_hellos_recv.inc();
    HelloInfo info = HelloProtocol::parse_hello(msg);

    std::vector<AdjacencyEvent> pending;

    {
        std::lock_guard<std::mutex> lk(table_mutex_);

        auto& rec = table_[peer_id];
        if (rec.id.empty()) {
            rec.id = peer_id;
            LOG_DEBUG("NbrMgr", "New neighbor entry: " << peer_id);
        }

        // ── Sequence number check ─────────────────────────────────────────
        if (!rec.first_hello) {
            if (msg.seq_num == rec.last_seq) {
                LOG_DEBUG("NbrMgr", "Duplicate hello from " << peer_id
                                    << " seq=" << msg.seq_num);
                return;
            }
            uint32_t delta = msg.seq_num - rec.last_seq;
            if (delta >= 0x80000000u) {
                LOG_WARN("NbrMgr", "Out-of-order hello from " << peer_id
                                   << " seq=" << msg.seq_num);
            }
        }
        rec.first_hello     = false;
        rec.last_seq        = msg.seq_num;
        rec.last_hello_time = std::chrono::steady_clock::now();

        if (info.hello_interval_ms > 0) rec.peer_hello_int_ms = info.hello_interval_ms;
        if (info.dead_interval_ms  > 0) rec.peer_dead_int_ms  = info.dead_interval_ms;

        // ── FSM transition ────────────────────────────────────────────────
        bool two_way = HelloProtocol::lists_us(info, own_id_);

        switch (rec.state) {
            case AdjState::DOWN:
                if (two_way) transition(rec, AdjState::TWO_WAY, pending);
                else         transition(rec, AdjState::INIT,    pending);
                break;
            case AdjState::INIT:
                if (two_way) transition(rec, AdjState::TWO_WAY, pending);
                break;
            case AdjState::TWO_WAY:
                if (!two_way) {
                    LOG_WARN("NbrMgr", peer_id << " dropped us from its neighbor list");
                    transition(rec, AdjState::INIT, pending);
                }
                break;
        }
    } // ← table_mutex_ released here

    fire_events(pending);   // callbacks invoked outside the lock
}

// ─── Dead timer watchdog ──────────────────────────────────────────────────────

void NeighborManager::watchdog_loop() {
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(WATCHDOG_TICK_MS));
        if (!running_.load()) break;

        auto now = std::chrono::steady_clock::now();
        std::vector<AdjacencyEvent> pending;

        {
            std::lock_guard<std::mutex> lk(table_mutex_);
            for (auto& kv : table_) {
                auto& rec = kv.second;
                if (rec.state == AdjState::DOWN) continue;

                auto local_deadline = rec.last_hello_time +
                    std::chrono::milliseconds(dead_interval_ms());
                if (now > local_deadline) {
                    LOG_WARN("NbrMgr", "Dead timer expired for " << rec.id
                                       << " (was " << adj_state_str(rec.state) << ")");
                    transition(rec, AdjState::DOWN, pending);
                    rec.first_hello = true;
                }
            }
        } // ← released before firing

        fire_events(pending);
    }
}

// ─── Explicit failure injection ──────────────────────────────────────────────

void NeighborManager::force_down(const std::string& peer_id) {
    std::vector<AdjacencyEvent> pending;
    {
        std::lock_guard<std::mutex> lk(table_mutex_);
        auto it = table_.find(peer_id);
        if (it != table_.end() && it->second.state != AdjState::DOWN) {
            transition(it->second, AdjState::DOWN, pending);
            it->second.first_hello = true;   // reset seq check for recovery
        }
    }
    fire_events(pending);
}

void NeighborManager::force_all_down() {
    std::vector<AdjacencyEvent> pending;
    {
        std::lock_guard<std::mutex> lk(table_mutex_);
        for (auto& kv : table_) {
            if (kv.second.state != AdjState::DOWN) {
                transition(kv.second, AdjState::DOWN, pending);
                kv.second.first_hello = true;
            }
        }
    }
    fire_events(pending);
}

// ─── State queries ────────────────────────────────────────────────────────────

std::vector<NeighborRecord> NeighborManager::snapshot() const {
    std::lock_guard<std::mutex> lk(table_mutex_);
    std::vector<NeighborRecord> result;
    result.reserve(table_.size());
    for (const auto& kv : table_)
        result.push_back(kv.second);
    return result;
}

AdjState NeighborManager::state_of(const std::string& id) const {
    std::lock_guard<std::mutex> lk(table_mutex_);
    auto it = table_.find(id);
    return (it != table_.end()) ? it->second.state : AdjState::DOWN;
}

std::vector<std::string> NeighborManager::two_way_neighbors() const {
    std::lock_guard<std::mutex> lk(table_mutex_);
    std::vector<std::string> result;
    for (const auto& kv : table_)
        if (kv.second.state == AdjState::TWO_WAY)
            result.push_back(kv.first);
    return result;
}

HelloParams NeighborManager::build_hello_params() const {
    HelloParams p;
    p.hello_interval_ms = hello_interval_ms_;
    p.dead_interval_ms  = dead_interval_ms();
    std::lock_guard<std::mutex> lk(table_mutex_);
    for (const auto& kv : table_)
        if (kv.second.state != AdjState::DOWN)
            p.known_neighbors.push_back(kv.first);
    return p;
}

// ─── Private helpers ──────────────────────────────────────────────────────────

void NeighborManager::transition(NeighborRecord& rec, AdjState new_state,
                                  std::vector<AdjacencyEvent>& pending)
{
    if (rec.state == new_state) return;

    AdjState old_state = rec.state;
    rec.state = new_state;

    LOG_INFO("NbrMgr", rec.id << ": " << adj_state_str(old_state)
                               << " -> " << adj_state_str(new_state));

    AdjEventType etype;
    if (new_state == AdjState::TWO_WAY) {
        etype = AdjEventType::NEIGHBOR_UP;
        m_adj_up.inc();
        m_neighbors.inc();
    } else if (new_state == AdjState::INIT) {
        etype = AdjEventType::NEIGHBOR_INIT;
        if (old_state == AdjState::TWO_WAY) m_neighbors.dec();
    } else {
        etype = AdjEventType::NEIGHBOR_DOWN;
        if (old_state == AdjState::TWO_WAY) m_neighbors.dec();
        m_adj_down.inc();
    }

    pending.push_back({etype, rec.id, old_state, new_state});
}

void NeighborManager::fire_events(const std::vector<AdjacencyEvent>& events) {
    if (events.empty()) return;
    std::vector<AdjacencyCallback> cbs;
    {
        std::lock_guard<std::mutex> lk(sub_mutex_);
        cbs = subscribers_;
    }
    for (const auto& ev : events)
        for (const auto& cb : cbs)
            cb(ev);
}

void NeighborManager::emit(const AdjacencyEvent& ev) {
    std::vector<AdjacencyCallback> cbs;
    {
        std::lock_guard<std::mutex> lk(sub_mutex_);
        cbs = subscribers_;
    }
    for (const auto& cb : cbs) cb(ev);
}
