#include "failure_manager.hpp"
#include "../../include/logger.hpp"

void FailureManager::inject_link_down(const std::string& peer_id) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        down_links_.insert(peer_id);
    }
    record(FailureEvent::Type::LINK_DOWN, peer_id);
    LOG_WARN("FailMgr", "Link DOWN injected: " << peer_id);
}

void FailureManager::inject_link_up(const std::string& peer_id) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        down_links_.erase(peer_id);
    }
    record(FailureEvent::Type::LINK_UP, peer_id);
    LOG_INFO("FailMgr", "Link UP injected: " << peer_id);
}

void FailureManager::inject_node_crash() {
    crashed_.store(true, std::memory_order_relaxed);
    record(FailureEvent::Type::NODE_CRASH);
    LOG_WARN("FailMgr", "Node CRASH injected");
}

void FailureManager::inject_node_recovery() {
    crashed_.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        down_links_.clear();
    }
    record(FailureEvent::Type::NODE_RECOVERY);
    LOG_INFO("FailMgr", "Node RECOVERY injected");
}

bool FailureManager::is_link_down(const std::string& peer_id) const {
    if (crashed_.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> lk(mutex_);
    return down_links_.count(peer_id) > 0;
}

std::vector<std::string> FailureManager::downed_links() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return std::vector<std::string>(down_links_.begin(), down_links_.end());
}

std::vector<FailureEvent> FailureManager::event_log() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return events_;
}

void FailureManager::record(FailureEvent::Type t, const std::string& peer) {
    std::lock_guard<std::mutex> lk(mutex_);
    events_.push_back({ t, peer, std::chrono::steady_clock::now() });
}
