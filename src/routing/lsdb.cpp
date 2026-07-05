#include "lsdb.hpp"
#include "../../include/metrics.hpp"

#include <sstream>
#include <stdexcept>

static Counter& m_lsa_updates = METRICS.counter("minieos_lsa_updates_total",   "LSA updates accepted (new or fresher seq)");
static Counter& m_lsa_expired = METRICS.counter("minieos_lsa_expired_total",   "LSA entries aged out");
static Counter& m_lsa_stale   = METRICS.counter("minieos_lsa_stale_total",     "LSA updates ignored (older sequence)");
static Counter& m_lsa_dup     = METRICS.counter("minieos_lsa_duplicate_total", "LSA updates ignored (same sequence)");
static Gauge&   m_lsdb_size   = METRICS.gauge  ("minieos_lsdb_entries",        "Current LSDB entry count");

LSDB::LSDB(std::string own_id, size_t expected_nodes)
    : own_id_(std::move(own_id))
{
    entries_.reserve(expected_nodes);
}

// ─── Core update (exclusive lock, deferred callbacks) ─────────────────────────

LSDB::UpdateResult LSDB::update(const LSAEntry& entry) {
    UpdateResult result  = UpdateResult::OLDER;
    LSAEntry     installed;
    bool         should_fire = false;

    {
        std::unique_lock<std::shared_mutex> lk(mutex_);

        auto it = entries_.find(entry.originator_id);
        if (it == entries_.end()) {
            entries_[entry.originator_id] = entry;
            entries_[entry.originator_id].installed_at =
                std::chrono::steady_clock::now();
            installed   = entries_[entry.originator_id];
            result      = UpdateResult::NEWER;
            should_fire = true;
            LOG_INFO("LSDB", "New LSA from " << entry.originator_id
                              << " seq=" << entry.seq_num
                              << " links=" << entry.links.size());
        } else {
            LSAEntry& stored = it->second;
            if (entry.seq_num == stored.seq_num) {
                result = UpdateResult::SAME;
                m_lsa_dup.inc();
            } else {
                uint32_t delta = entry.seq_num - stored.seq_num;
                if (delta > 0 && delta < 0x80000000u) {
                    stored             = entry;
                    stored.installed_at = std::chrono::steady_clock::now();
                    installed   = stored;
                    result      = UpdateResult::NEWER;
                    should_fire = true;
                    LOG_INFO("LSDB", "Updated LSA from " << entry.originator_id
                                      << " seq=" << entry.seq_num
                                      << " links=" << entry.links.size());
                } else {
                    m_lsa_stale.inc();
                    LOG_DEBUG("LSDB", "Stale LSA from " << entry.originator_id
                                       << " seq=" << entry.seq_num
                                       << " (have seq=" << stored.seq_num << ")");
                }
            }
        }
    } // exclusive lock released

    if (should_fire) {
        m_lsa_updates.inc();
        m_lsdb_size.set(static_cast<int64_t>(entries_.size()));
        emit_change(installed);
    }
    return result;
}

// ─── Reads (shared lock) ──────────────────────────────────────────────────────

bool LSDB::has(const std::string& id) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    return entries_.count(id) > 0;
}

LSAEntry LSDB::get(const std::string& id) const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    auto it = entries_.find(id);
    if (it == entries_.end())
        throw std::runtime_error("LSDB: no entry for " + id);
    return it->second;
}

std::vector<LSAEntry> LSDB::snapshot() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    std::vector<LSAEntry> result;
    result.reserve(entries_.size());
    for (const auto& kv : entries_)
        result.push_back(kv.second);
    return result;
}

size_t LSDB::size() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    return entries_.size();
}

// ─── O(N·D) graph construction ────────────────────────────────────────────────
//
// Phase 3 searched B's link list linearly for each (A→B) to verify mutual
// adjacency: O(N·D²). Here we use two passes:
//
//   Pass 1 — collect all claimed links into a hash set (O(N·D)):
//     Key: canonical edge ID = (min_node_name + "|" + max_node_name)
//     Actually simpler: encode as uint64_t using NodeId after name interning.
//
//   Pass 2 — for each (A→B) link, check if (B→A) exists in the set (O(1)):
//     Add to AdjacencyList as undirected edge.
//
// Total: O(N·D) instead of O(N·D²).

AdjacencyList LSDB::build_adjacency_list() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);

    if (entries_.empty()) return AdjacencyList{};

    AdjacencyList g(entries_.size());

    // Pass 1: intern all node names and collect every directed link
    // directed_links[originator_id][neighbor_id] = cost
    struct LinkKey { NodeId u, v; };

    // Register all originators first so NodeIds are stable
    for (const auto& kv : entries_)
        g.add_node(kv.first);

    // Build flat set of all directed links: key = u * MAX_NODES + v
    // Use uint64_t: upper 32 bits = u, lower 32 bits = v
    std::unordered_map<uint64_t, int> directed;  // (u<<32|v) → cost
    directed.reserve(entries_.size() * 8);       // rough: 8 links avg per node

    for (const auto& kv : entries_) {
        const LSAEntry& lsa = kv.second;
        NodeId u = g.lookup(lsa.originator_id);
        for (const auto& lk2 : lsa.links) {
            // Register peer even if they don't have their own LSA yet
            NodeId v = g.add_node(lk2.neighbor_id);
            uint64_t key = (static_cast<uint64_t>(u) << 32) |
                           static_cast<uint64_t>(v);
            directed[key] = lk2.cost;
        }
    }

    // Pass 2: emit undirected edge only where A→B and B→A both exist
    // Use min-cost of the two advertised values (conservative)
    std::unordered_set<uint64_t> emitted;
    emitted.reserve(directed.size());

    for (const auto& kv2 : directed) {
        NodeId u = static_cast<NodeId>(kv2.first >> 32);
        NodeId v = static_cast<NodeId>(kv2.first & 0xFFFFFFFF);
        int    cost_uv = kv2.second;

        // Already emitted this edge in the other direction?
        uint64_t canonical = (u < v)
            ? ((static_cast<uint64_t>(u) << 32) | v)
            : ((static_cast<uint64_t>(v) << 32) | u);
        if (emitted.count(canonical)) continue;

        // Check reverse: B→A exists?
        uint64_t rev_key = (static_cast<uint64_t>(v) << 32) |
                           static_cast<uint64_t>(u);
        auto it_rev = directed.find(rev_key);
        if (it_rev == directed.end()) continue;  // asymmetric → skip

        int cost = (it_rev->second < cost_uv) ? it_rev->second : cost_uv;
        g.add_undirected(u, v, cost);
        emitted.insert(canonical);
    }

    return g;
}

// ─── Callbacks ───────────────────────────────────────────────────────────────

void LSDB::on_change(ChangeCallback cb) {
    std::lock_guard<std::mutex> lk(cb_mutex_);
    change_cbs_.push_back(std::move(cb));
}

void LSDB::on_expire(ExpireCallback cb) {
    std::lock_guard<std::mutex> lk(cb_mutex_);
    expire_cbs_.push_back(std::move(cb));
}

void LSDB::emit_change(const LSAEntry& e) {
    std::vector<ChangeCallback> cbs;
    { std::lock_guard<std::mutex> lk(cb_mutex_); cbs = change_cbs_; }
    for (const auto& cb : cbs) cb(e);
}

void LSDB::emit_expire(const std::string& originator_id) {
    std::vector<ExpireCallback> cbs;
    { std::lock_guard<std::mutex> lk(cb_mutex_); cbs = expire_cbs_; }
    for (const auto& cb : cbs) cb(originator_id);
}

// ─── LSA ager ────────────────────────────────────────────────────────────────

void LSDB::start_ager(int tick_s) {
    ager_running_.store(true);
    ager_thread_ = std::thread(&LSDB::ager_loop, this, tick_s);
    LOG_DEBUG("LSDB", "Ager started (tick=" << tick_s << "s max_age=" << lsa_max_age_ << "s)");
}

void LSDB::stop_ager() {
    if (!ager_running_.exchange(false)) return;
    if (ager_thread_.joinable()) ager_thread_.join();
}

void LSDB::ager_loop(int tick_s) {
    while (ager_running_.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(tick_s));
        if (!ager_running_.load()) break;

        std::vector<std::string> expired;
        {
            std::unique_lock<std::shared_mutex> lk(mutex_);
            for (auto it = entries_.begin(); it != entries_.end(); ) {
                it->second.age_secs += static_cast<uint32_t>(tick_s);
                if (it->second.age_secs >= lsa_max_age_) {
                    LOG_WARN("LSDB", "LSA for " << it->first
                                     << " aged out (age=" << it->second.age_secs
                                     << "s seq=" << it->second.seq_num << ")");
                    expired.push_back(it->first);
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        } // exclusive lock released before callbacks

        if (!expired.empty()) {
            m_lsa_expired.inc(expired.size());
            m_lsdb_size.set(static_cast<int64_t>(entries_.size()));
        }
        for (const auto& id : expired)
            emit_expire(id);
    }
}

// ─── Debug dump ──────────────────────────────────────────────────────────────

void LSDB::dump() const {
    std::shared_lock<std::shared_mutex> lk(mutex_);
    LOG_DEBUG("LSDB", "=== LSDB (" << entries_.size() << " entries) ===");
    for (const auto& kv : entries_) {
        const LSAEntry& e = kv.second;
        std::ostringstream ls;
        for (size_t i = 0; i < e.links.size(); ++i) {
            if (i) ls << ", ";
            ls << e.links[i].neighbor_id << ":" << e.links[i].cost;
        }
        LOG_DEBUG("LSDB", "  " << e.originator_id
                           << " seq=" << e.seq_num
                           << " [" << ls.str() << "]");
    }
}
