#pragma once
// ─── Production metrics: Counter / Gauge / Histogram + Prometheus export ─────
//
// All types are lock-free on the hot path (atomic ops only).
// MetricsRegistry is a process-wide singleton; metrics are registered once at
// startup and observed throughout the run.
//
// Usage:
//   auto& c = METRICS.counter("minieos_packets_forwarded_total", "Packets forwarded");
//   c.inc();
//
//   auto& h = METRICS.histogram("minieos_packet_latency_us",
//                               {100,500,1000,5000,10000,50000}, "Fwd latency µs");
//   h.observe(rtt);
//
//   std::cout << METRICS.prometheus_text();

#include <atomic>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <sstream>
#include <iomanip>
#include <memory>
#include <cstdint>

// ─── Counter ──────────────────────────────────────────────────────────────────
class Counter {
public:
    Counter(std::string name, std::string help)
        : name_(std::move(name)), help_(std::move(help)), value_(0) {}

    void     inc(uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
    uint64_t get()  const noexcept        { return value_.load(std::memory_order_relaxed); }
    void     reset()       noexcept       { value_.store(0, std::memory_order_relaxed); }

    const std::string& name() const { return name_; }
    const std::string& help() const { return help_; }

private:
    std::string            name_, help_;
    std::atomic<uint64_t>  value_;
};

// ─── Gauge ────────────────────────────────────────────────────────────────────
class Gauge {
public:
    Gauge(std::string name, std::string help)
        : name_(std::move(name)), help_(std::move(help)), value_(0) {}

    void    set(int64_t v)  noexcept { value_.store(v, std::memory_order_relaxed); }
    void    inc(int64_t n=1)noexcept { value_.fetch_add(n, std::memory_order_relaxed); }
    void    dec(int64_t n=1)noexcept { value_.fetch_sub(n, std::memory_order_relaxed); }
    int64_t get() const noexcept     { return value_.load(std::memory_order_relaxed); }
    void    reset()       noexcept   { value_.store(0, std::memory_order_relaxed); }

    const std::string& name() const { return name_; }
    const std::string& help() const { return help_; }

private:
    std::string           name_, help_;
    std::atomic<int64_t>  value_;
};

// ─── Histogram ────────────────────────────────────────────────────────────────
// Configurable upper-bound buckets; +Inf bucket is implicit.
// observe() value is in whatever unit the caller uses (typically µs).
class Histogram {
public:
    Histogram(std::string name, std::string help, std::vector<double> bounds)
        : name_(std::move(name))
        , help_(std::move(help))
        , bounds_(std::move(bounds))
        , n_buckets_(bounds_.size() + 1)            // +1 for +Inf
        , counts_(new std::atomic<uint64_t>[n_buckets_])
        , sum_scaled_(0), total_(0)
    {
        for (size_t i = 0; i < n_buckets_; ++i)
            counts_[i].store(0, std::memory_order_relaxed);
    }

    void observe(double v) noexcept {
        size_t i = 0;
        for (; i < bounds_.size(); ++i)
            if (v <= bounds_[i]) break;
        counts_[i].fetch_add(1, std::memory_order_relaxed);
        // Store sum as integer (value * 1000) to avoid non-atomic FP ops.
        sum_scaled_.fetch_add(static_cast<int64_t>(v * 1000.0),
                              std::memory_order_relaxed);
        total_.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t count() const noexcept { return total_.load(std::memory_order_relaxed); }
    double   sum()   const noexcept {
        return static_cast<double>(sum_scaled_.load(std::memory_order_relaxed)) / 1000.0;
    }
    void reset() noexcept {
        for (size_t i = 0; i < n_buckets_; ++i)
            counts_[i].store(0, std::memory_order_relaxed);
        sum_scaled_.store(0, std::memory_order_relaxed);
        total_.store(0, std::memory_order_relaxed);
    }

    const std::string&         name()   const { return name_; }
    const std::string&         help()   const { return help_; }
    const std::vector<double>& bounds() const { return bounds_; }

    // Returns per-bucket counts (index i ≤ bounds[i]; last index is +Inf).
    std::vector<uint64_t> bucket_counts() const {
        std::vector<uint64_t> r(n_buckets_);
        for (size_t i = 0; i < n_buckets_; ++i)
            r[i] = counts_[i].load(std::memory_order_relaxed);
        return r;
    }

private:
    std::string              name_, help_;
    std::vector<double>      bounds_;
    size_t                   n_buckets_;
    std::unique_ptr<std::atomic<uint64_t>[]> counts_;
    std::atomic<int64_t>     sum_scaled_;
    std::atomic<uint64_t>    total_;
};

// ─── MetricsRegistry ─────────────────────────────────────────────────────────
class MetricsRegistry {
public:
    static MetricsRegistry& instance() {
        static MetricsRegistry inst;
        return inst;
    }

    // Get-or-create a Counter. Subsequent calls with the same name return the same object.
    Counter& counter(const std::string& name, const std::string& help = "") {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = counters_.find(name);
        if (it != counters_.end()) return *it->second;
        auto res = counters_.emplace(name, std::make_unique<Counter>(name, help));
        order_.push_back({Kind::kCounter, name});
        return *res.first->second;
    }

    Gauge& gauge(const std::string& name, const std::string& help = "") {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = gauges_.find(name);
        if (it != gauges_.end()) return *it->second;
        auto res = gauges_.emplace(name, std::make_unique<Gauge>(name, help));
        order_.push_back({Kind::kGauge, name});
        return *res.first->second;
    }

    Histogram& histogram(const std::string& name,
                         std::vector<double> bounds,
                         const std::string& help = "") {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = hists_.find(name);
        if (it != hists_.end()) return *it->second;
        auto res = hists_.emplace(name,
            std::make_unique<Histogram>(name, help, std::move(bounds)));
        order_.push_back({Kind::kHistogram, name});
        return *res.first->second;
    }

    // Prometheus text exposition format (https://prometheus.io/docs/instrumenting/exposition_formats/)
    std::string prometheus_text() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::ostringstream ss;
        for (const auto& oe : order_) {
            if (oe.kind == Kind::kCounter) {
                const auto& c = *counters_.at(oe.name);
                if (!c.help().empty()) ss << "# HELP " << c.name() << " " << c.help() << "\n";
                ss << "# TYPE " << c.name() << " counter\n";
                ss << c.name() << " " << c.get() << "\n";

            } else if (oe.kind == Kind::kGauge) {
                const auto& g = *gauges_.at(oe.name);
                if (!g.help().empty()) ss << "# HELP " << g.name() << " " << g.help() << "\n";
                ss << "# TYPE " << g.name() << " gauge\n";
                ss << g.name() << " " << g.get() << "\n";

            } else {
                const auto& h = *hists_.at(oe.name);
                if (!h.help().empty()) ss << "# HELP " << h.name() << " " << h.help() << "\n";
                ss << "# TYPE " << h.name() << " histogram\n";
                auto bcs = h.bucket_counts();
                uint64_t cum = 0;
                for (size_t i = 0; i < h.bounds().size(); ++i) {
                    cum += bcs[i];
                    ss << h.name() << "_bucket{le=\"" << h.bounds()[i] << "\"} " << cum << "\n";
                }
                cum += bcs.back();
                ss << h.name() << "_bucket{le=\"+Inf\"} " << cum << "\n";
                ss << h.name() << "_sum " << std::fixed << std::setprecision(3) << h.sum() << "\n";
                ss << h.name() << "_count " << h.count() << "\n";
            }
        }
        return ss.str();
    }

    // Prometheus text for metrics whose name starts with `prefix`.
    std::string prometheus_text(const std::string& prefix) const {
        if (prefix.empty()) return prometheus_text();
        std::lock_guard<std::mutex> lk(mu_);
        std::ostringstream ss;
        for (const auto& oe : order_) {
            if (oe.name.rfind(prefix, 0) != 0) continue;
            if (oe.kind == Kind::kCounter) {
                const auto& c = *counters_.at(oe.name);
                if (!c.help().empty()) ss << "# HELP " << c.name() << " " << c.help() << "\n";
                ss << "# TYPE " << c.name() << " counter\n";
                ss << c.name() << " " << c.get() << "\n";
            } else if (oe.kind == Kind::kGauge) {
                const auto& g = *gauges_.at(oe.name);
                if (!g.help().empty()) ss << "# HELP " << g.name() << " " << g.help() << "\n";
                ss << "# TYPE " << g.name() << " gauge\n";
                ss << g.name() << " " << g.get() << "\n";
            } else {
                const auto& h = *hists_.at(oe.name);
                if (!h.help().empty()) ss << "# HELP " << h.name() << " " << h.help() << "\n";
                ss << "# TYPE " << h.name() << " histogram\n";
                auto bcs = h.bucket_counts();
                uint64_t cum = 0;
                for (size_t i = 0; i < h.bounds().size(); ++i) {
                    cum += bcs[i];
                    ss << h.name() << "_bucket{le=\"" << h.bounds()[i] << "\"} " << cum << "\n";
                }
                cum += bcs.back();
                ss << h.name() << "_bucket{le=\"+Inf\"} " << cum << "\n";
                ss << h.name() << "_sum " << std::fixed << std::setprecision(3) << h.sum() << "\n";
                ss << h.name() << "_count " << h.count() << "\n";
            }
        }
        return ss.str();
    }

    void reset_all() {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& kv : counters_) kv.second->reset();
        for (auto& kv : gauges_)   kv.second->reset();
        for (auto& kv : hists_)    kv.second->reset();
    }

private:
    MetricsRegistry() = default;
    MetricsRegistry(const MetricsRegistry&) = delete;

    enum class Kind { kCounter, kGauge, kHistogram };
    struct OrderEntry { Kind kind; std::string name; };

    mutable std::mutex mu_;
    std::unordered_map<std::string, std::unique_ptr<Counter>>   counters_;
    std::unordered_map<std::string, std::unique_ptr<Gauge>>     gauges_;
    std::unordered_map<std::string, std::unique_ptr<Histogram>> hists_;
    std::vector<OrderEntry> order_;
};

#define METRICS MetricsRegistry::instance()
