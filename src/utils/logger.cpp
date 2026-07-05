#include "../../include/logger.hpp"

#include <iostream>
#include <iomanip>
#include <chrono>
#include <ctime>
#include <cstring>
#include <cstdio>   // std::rename

// ─── Singleton ────────────────────────────────────────────────────────────────

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

Logger::Logger() {
    running_.store(true);
    sink_thread_ = std::thread(&Logger::sink_fn, this);
}

Logger::~Logger() {
    flush_and_stop();
}

// ─── Configuration ────────────────────────────────────────────────────────────

void Logger::set_node_id(const std::string& id) {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    node_id_ = id;
}

void Logger::open_file(const std::string& path, size_t max_bytes, int keep_files) {
    std::lock_guard<std::mutex> lk(q_mu_);   // exclude sink thread during setup
    file_path_      = path;
    file_max_bytes_ = max_bytes;
    file_keep_      = keep_files;
    file_.open(path, std::ios::app | std::ios::binary);
    if (file_.is_open()) {
        file_.seekp(0, std::ios::end);
        file_bytes_ = static_cast<size_t>(file_.tellp());
    }
}

void Logger::set_component_level(const std::string& comp, LogLevel l) {
    {
        std::unique_lock<std::shared_mutex> lk(comp_mu_);
        comp_levels_[comp] = l;
    }
    has_comp_levels_.store(true, std::memory_order_release);
}

void Logger::flush_and_stop() {
    if (!running_.exchange(false)) return;
    q_cv_.notify_all();
    if (sink_thread_.joinable()) sink_thread_.join();
}

// ─── Hot path ─────────────────────────────────────────────────────────────────

void Logger::write(LogLevel level, const char* comp, std::string msg) {
    Entry e;
    e.ts_us = now_us();
    e.level = level;
    e.comp  = comp;
    e.msg   = std::move(msg);

    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (q_.size() >= Q_MAX) q_.pop_front();   // drop oldest under backpressure
        q_.push_back(std::move(e));
    }
    q_cv_.notify_one();
}

// ─── Sink thread ──────────────────────────────────────────────────────────────

void Logger::sink_fn() {
    while (running_.load(std::memory_order_relaxed)) {
        std::deque<Entry> batch;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            q_cv_.wait_for(lk, std::chrono::milliseconds(50),
                           [this]{ return !q_.empty() || !running_.load(); });
            batch.swap(q_);
        }
        for (auto& e : batch) emit(e);
        if (file_.is_open()) file_.flush();
    }

    // Drain remaining entries after stop()
    std::deque<Entry> batch;
    { std::lock_guard<std::mutex> lk(q_mu_); batch.swap(q_); }
    for (auto& e : batch) emit(e);
    if (file_.is_open()) { file_.flush(); file_.close(); }
}

void Logger::emit(const Entry& e) {
    std::string line = json_mode_.load(std::memory_order_relaxed)
        ? format_json(e)
        : format_text(e);

    std::cerr << line << '\n';

    if (file_.is_open()) {
        file_ << line << '\n';
        file_bytes_ += line.size() + 1;
        if (file_max_bytes_ > 0 && file_bytes_ >= file_max_bytes_) {
            file_.flush();
            file_.close();
            rotate();
            file_.open(file_path_, std::ios::trunc | std::ios::binary);
            file_bytes_ = 0;
        }
    }

    {
        std::lock_guard<std::mutex> lk(ring_mu_);
        ring_.push_back(line);
        if (ring_.size() > RING_CAP) ring_.pop_front();
    }
}

// ─── File rotation ────────────────────────────────────────────────────────────
// Renames: file.log.4→drop, .3→.4, .2→.3, .1→.2, file.log→.log.1

void Logger::rotate() {
    for (int i = file_keep_ - 1; i >= 1; --i) {
        std::string from = file_path_ + "." + std::to_string(i);
        std::string to   = file_path_ + "." + std::to_string(i + 1);
        std::rename(from.c_str(), to.c_str());
    }
    std::rename(file_path_.c_str(), (file_path_ + ".1").c_str());
}

// ─── In-memory ring ───────────────────────────────────────────────────────────

std::vector<std::string> Logger::tail(size_t n) const {
    std::lock_guard<std::mutex> lk(ring_mu_);
    size_t start = (ring_.size() > n) ? ring_.size() - n : 0;
    return { ring_.begin() + static_cast<std::ptrdiff_t>(start), ring_.end() };
}

// ─── Formatting ───────────────────────────────────────────────────────────────

std::string Logger::format_text(const Entry& e) const {
    uint64_t us   = e.ts_us;
    uint64_t secs = us / 1'000'000;
    uint64_t ms   = (us % 1'000'000) / 1'000;

    std::time_t tt = static_cast<std::time_t>(secs);
    std::tm     tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char tbuf[16];
    std::strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tm_buf);

    std::string node;
    { std::lock_guard<std::mutex> lk(cfg_mu_); node = node_id_; }

    std::ostringstream oss;
    oss << '[' << tbuf << '.'
        << std::setw(3) << std::setfill('0') << ms << ']'
        << '[' << level_tag(e.level) << ']'
        << '[' << node << '/' << e.comp << "] "
        << e.msg;
    return oss.str();
}

std::string Logger::format_json(const Entry& e) const {
    uint64_t us   = e.ts_us;
    uint64_t secs = us / 1'000'000;
    uint64_t ms   = (us % 1'000'000) / 1'000;

    std::time_t tt = static_cast<std::time_t>(secs);
    std::tm     tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char tbuf[32];
    std::strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%S", &tm_buf);

    std::string node;
    { std::lock_guard<std::mutex> lk(cfg_mu_); node = node_id_; }

    // Minimal JSON escaping for the msg field
    std::string esc;
    esc.reserve(e.msg.size());
    for (char c : e.msg) {
        switch (c) {
            case '"':  esc += "\\\""; break;
            case '\\': esc += "\\\\"; break;
            case '\n': esc += "\\n";  break;
            case '\r': esc += "\\r";  break;
            case '\t': esc += "\\t";  break;
            default:   esc += c;      break;
        }
    }

    std::ostringstream oss;
    oss << "{\"ts\":\"" << tbuf << '.'
        << std::setw(3) << std::setfill('0') << ms << "\""
        << ",\"level\":\"" << level_tag(e.level) << "\""
        << ",\"node\":\""  << node    << "\""
        << ",\"comp\":\""  << e.comp  << "\""
        << ",\"msg\":\""   << esc     << "\"}";
    return oss.str();
}

// ─── Utilities ────────────────────────────────────────────────────────────────

uint64_t Logger::now_us() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(system_clock::now().time_since_epoch()).count());
}

const char* Logger::level_tag(LogLevel l) {
    switch (l) {
        case LogLevel::kDebug: return "DBG";
        case LogLevel::kInfo:  return "INF";
        case LogLevel::kWarn:  return "WRN";
        case LogLevel::kError: return "ERR";
    }
    return "???";
}
