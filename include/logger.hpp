#pragma once
// ─── Production-grade async logger ────────────────────────────────────────────
//
// Features:
//   • Async write path — LOG_* macros push to a bounded queue; a background
//     thread drains to stderr and an optional file sink.  Hot path = one mutex
//     lock + queue push; no I/O on the calling thread.
//   • JSON structured output — {"ts":"HH:MM:SS.mmm","level":"INF",
//                                "node":"A","comp":"PktEng","msg":"..."}
//   • Per-component log-level overrides — Logger::instance().set_component_level()
//   • In-memory ring (last 1000 entries) — exposed via Logger::instance().tail(N)
//     for the "show log" CLI command.
//   • Size-based file rotation — rename .log → .log.1 → .log.2 …
//
// Drop-in replacement: LOG_DEBUG/INFO/WARN/ERROR macros are unchanged.

#include <string>
#include <sstream>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <condition_variable>
#include <deque>
#include <unordered_map>
#include <atomic>
#include <vector>
#include <cstdint>
#include <fstream>

// ─── Log levels ───────────────────────────────────────────────────────────────
// Prefixed with k to avoid clashing with Windows macros (ERROR, DEBUG, WARN …)
enum class LogLevel : int { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3 };

// ─── Logger ───────────────────────────────────────────────────────────────────
class Logger {
public:
    static Logger& instance();

    // ── Configuration (safe to call at any time) ──────────────────────────
    void set_level    (LogLevel l)  noexcept { global_level_.store(static_cast<int>(l)); }
    void set_min_level(LogLevel l)  noexcept { set_level(l); }   // backward-compat alias
    void set_json     (bool on)     noexcept { json_mode_.store(on); }
    void set_node_id  (const std::string& id);
    // Open a file sink (call before node.run()).  max_bytes=0 disables rotation.
    void open_file    (const std::string& path,
                       size_t max_bytes  = 10 * 1024 * 1024,
                       int    keep_files = 5);
    // Per-component override: Logger::instance().set_component_level("PktEng", LogLevel::kDebug)
    void set_component_level(const std::string& comp, LogLevel l);

    // Drain the async queue and stop the sink thread (called on shutdown).
    void flush_and_stop();

    // ── Hot path ──────────────────────────────────────────────────────────
    // should_log() is inlined so the level check costs only atomic loads
    // and never blocks.
    bool should_log(LogLevel level, const char* comp) const noexcept {
        if (static_cast<int>(level) < global_level_.load(std::memory_order_relaxed))
            return false;
        if (has_comp_levels_.load(std::memory_order_acquire)) {
            std::shared_lock<std::shared_mutex> lk(comp_mu_);
            auto it = comp_levels_.find(comp);
            if (it != comp_levels_.end())
                return static_cast<int>(level) >= static_cast<int>(it->second);
        }
        return true;
    }

    // Push one log entry to the async queue.
    void write(LogLevel level, const char* comp, std::string msg);

    // ── In-memory ring for "show log [N]" ─────────────────────────────────
    std::vector<std::string> tail(size_t n) const;

private:
    Logger();
    ~Logger();
    Logger(const Logger&)            = delete;
    Logger& operator=(const Logger&) = delete;

    struct Entry {
        uint64_t    ts_us;
        LogLevel    level;
        std::string comp;
        std::string msg;
    };

    std::string format_text(const Entry& e) const;
    std::string format_json(const Entry& e) const;
    void        sink_fn();
    void        emit(const Entry& e);
    void        rotate();

    static uint64_t    now_us();
    static const char* level_tag(LogLevel l);

    // Level control
    std::atomic<int>          global_level_{ static_cast<int>(LogLevel::kInfo) };
    std::atomic<bool>         json_mode_{ false };
    std::atomic<bool>         has_comp_levels_{ false };
    mutable std::shared_mutex comp_mu_;
    std::unordered_map<std::string, LogLevel> comp_levels_;

    // Node id for formatting
    mutable std::mutex cfg_mu_;
    std::string        node_id_{ "?" };

    // Async sink queue (bounded — oldest entry dropped when full)
    mutable std::mutex      q_mu_;
    std::condition_variable q_cv_;
    std::deque<Entry>       q_;
    static constexpr size_t Q_MAX = 8192;

    std::atomic<bool> running_{ false };
    std::thread       sink_thread_;

    // File sink state (accessed only from sink_thread_)
    std::ofstream file_;
    std::string   file_path_;
    size_t        file_max_bytes_{ 10 * 1024 * 1024 };
    int           file_keep_{ 5 };
    size_t        file_bytes_{ 0 };

    // In-memory ring (protected by ring_mu_)
    mutable std::mutex       ring_mu_;
    std::deque<std::string>  ring_;
    static constexpr size_t  RING_CAP = 1000;
};

// ─── Macros ───────────────────────────────────────────────────────────────────
// Same calling convention as before — all existing call sites compile unchanged.
#define LOG(klevel, comp, expr) \
    do { \
        if (Logger::instance().should_log(LogLevel::klevel, (comp))) { \
            std::ostringstream _oss_; \
            _oss_ << expr; \
            Logger::instance().write(LogLevel::klevel, (comp), _oss_.str()); \
        } \
    } while (0)

#define LOG_DEBUG(comp, msg) LOG(kDebug, comp, msg)
#define LOG_INFO(comp, msg)  LOG(kInfo,  comp, msg)
#define LOG_WARN(comp, msg)  LOG(kWarn,  comp, msg)
#define LOG_ERROR(comp, msg) LOG(kError, comp, msg)
