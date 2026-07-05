#pragma once
// ─── Prometheus HTTP scrape endpoint ──────────────────────────────────────────
// Binds a TCP listen socket and handles one connection at a time.
// Any GET request is answered with the full Prometheus text exposition.
//
// Usage:
//   MetricsServer srv(9100);
//   if (!srv.start()) { /* port busy */ }
//   // ... run node ...
//   srv.stop();
//
// Prometheus scrape config:
//   - targets: ['127.0.0.1:9100']
//
// init_sockets() must have been called before start() on Windows.

#include "metrics.hpp"
#include "platform.hpp"
#include "logger.hpp"

#include <atomic>
#include <sstream>
#include <string>
#include <thread>

class MetricsServer {
public:
    explicit MetricsServer(int port) : port_(port) {}
    ~MetricsServer() { stop(); }

    MetricsServer(const MetricsServer&)            = delete;
    MetricsServer& operator=(const MetricsServer&) = delete;

    bool start() {
        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_sock_ == INVALID_SOCK) {
            LOG_ERROR("MetricsSrv", "socket() failed: " << socket_errno());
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
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port        = htons(static_cast<uint16_t>(port_));

        if (::bind(listen_sock_,
                   reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCK_ERR) {
            LOG_ERROR("MetricsSrv", "bind() on port " << port_
                                    << " failed: " << socket_errno());
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
            return false;
        }
        if (::listen(listen_sock_, 8) == SOCK_ERR) {
            LOG_ERROR("MetricsSrv", "listen() failed: " << socket_errno());
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
            return false;
        }

        running_.store(true);
        thread_ = std::thread(&MetricsServer::accept_loop, this);
        LOG_INFO("MetricsSrv", "Scrape endpoint ready → http://0.0.0.0:"
                               << port_ << "/metrics");
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (listen_sock_ != INVALID_SOCK) {
            close_socket(listen_sock_);
            listen_sock_ = INVALID_SOCK;
        }
        if (thread_.joinable()) thread_.join();
        LOG_INFO("MetricsSrv", "Stopped");
    }

private:
    // ── Accept loop ───────────────────────────────────────────────────────────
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
                LOG_WARN("MetricsSrv", "accept() error: " << socket_errno());
                continue;
            }
            serve_one(conn);
        }
    }

    // ── Single HTTP/1.1 request: drain → write Prometheus body → close ────────
    void serve_one(socket_t conn) {
        // Drain the HTTP request header (we don't inspect path or method).
        char buf[4096];
        ::recv(conn, buf, sizeof(buf) - 1, 0);

        std::string body = METRICS.prometheus_text();

        std::ostringstream hdr;
        hdr << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n"
            << "\r\n";
        std::string resp = hdr.str() + body;

        const char* ptr = resp.data();
        int         rem = static_cast<int>(resp.size());
        while (rem > 0) {
            int n = ::send(conn, ptr, rem, 0);
            if (n <= 0) break;
            ptr += n;
            rem -= n;
        }
        close_socket(conn);
    }

    int               port_;
    socket_t          listen_sock_{ INVALID_SOCK };
    std::atomic<bool> running_{ false };
    std::thread       thread_;
};
