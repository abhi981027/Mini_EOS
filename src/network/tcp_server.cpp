#include "tcp_server.hpp"
#include "../../include/metrics.hpp"

#include <cstring>
#include <sstream>

static Counter& m_srv_accepted   = METRICS.counter("minieos_tcp_connections_accepted_total",
                                                    "TCP connections accepted by server");
static Counter& m_srv_bytes_recv = METRICS.counter("minieos_tcp_server_bytes_received_total",
                                                    "Bytes received by TCP server");
static Gauge&   m_srv_active     = METRICS.gauge  ("minieos_tcp_server_connections_active",
                                                    "Active inbound TCP server connections");

static constexpr int BACKLOG     = 128;           // deeper queue for burst connects at 10k nodes
static constexpr int SOCK_BUF_SZ = 256 * 1024;   // 256 KB send/recv buffers

static void tune_socket(socket_t s) {
    // Larger kernel buffers absorb LSA flood bursts without dropping segments
#ifdef _WIN32
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF,
                 reinterpret_cast<const char*>(&SOCK_BUF_SZ), sizeof(SOCK_BUF_SZ));
    ::setsockopt(s, SOL_SOCKET, SO_SNDBUF,
                 reinterpret_cast<const char*>(&SOCK_BUF_SZ), sizeof(SOCK_BUF_SZ));
    // TCP_NODELAY: disable Nagle — send control messages (hello, LSA) immediately
    int nodelay = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
#else
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &SOCK_BUF_SZ, sizeof(SOCK_BUF_SZ));
    ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, &SOCK_BUF_SZ, sizeof(SOCK_BUF_SZ));
    int nodelay = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif
}

TCPServer::TCPServer(int port, std::string owner_id)
    : port_(port), owner_id_(std::move(owner_id)) {}

TCPServer::~TCPServer() {
    stop();
}

void TCPServer::set_message_handler(MessageHandler handler) {
    std::lock_guard<std::mutex> lk(handler_mutex_);
    handler_ = std::move(handler);
}

bool TCPServer::start() {
    listen_sock_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock_ == INVALID_SOCK) {
        LOG_ERROR("TCPServer", "socket() failed: " << socket_errno());
        return false;
    }

    // Allow immediate reuse of the port after restart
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

    if (::bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCK_ERR) {
        LOG_ERROR("TCPServer", "bind() on port " << port_ << " failed: " << socket_errno());
        close_socket(listen_sock_);
        listen_sock_ = INVALID_SOCK;
        return false;
    }

    if (::listen(listen_sock_, BACKLOG) == SOCK_ERR) {
        LOG_ERROR("TCPServer", "listen() failed: " << socket_errno());
        close_socket(listen_sock_);
        listen_sock_ = INVALID_SOCK;
        return false;
    }

    running_.store(true);
    accept_thread_ = std::thread(&TCPServer::accept_loop, this);
    LOG_INFO("TCPServer", "Listening on port " << port_);
    return true;
}

void TCPServer::stop() {
    if (!running_.exchange(false)) return;

    // Close the listening socket to unblock accept()
    if (listen_sock_ != INVALID_SOCK) {
        close_socket(listen_sock_);
        listen_sock_ = INVALID_SOCK;
    }
    if (accept_thread_.joinable()) accept_thread_.join();

    // Connection threads will exit when their sockets are closed by the peer
    // or when they detect running_==false on next iteration.
    std::lock_guard<std::mutex> lk(conn_threads_mutex_);
    for (auto& t : conn_threads_)
        if (t.joinable()) t.detach();  // detach; they'll die on socket close
    conn_threads_.clear();
    LOG_INFO("TCPServer", "Stopped");
}

void TCPServer::accept_loop() {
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
            if (!running_.load()) break;  // expected: socket was closed by stop()
            LOG_WARN("TCPServer", "accept() error: " << socket_errno());
            continue;
        }

        char peer_ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer_addr.sin_addr, peer_ip, sizeof(peer_ip));
        std::string peer = std::string(peer_ip) + ":" +
                           std::to_string(ntohs(peer_addr.sin_port));

        tune_socket(conn);
        m_srv_accepted.inc();
        LOG_INFO("TCPServer", "Accepted connection from " << peer);

        std::lock_guard<std::mutex> lk(conn_threads_mutex_);
        conn_threads_.emplace_back(&TCPServer::handle_connection, this, conn, peer);
    }
}

void TCPServer::handle_connection(socket_t sock, std::string peer_addr) {
    m_srv_active.inc();

    while (running_.load()) {
        // Read 4-byte length prefix
        uint32_t net_len = 0;
        if (!recv_exact(sock, reinterpret_cast<char*>(&net_len), 4)) break;

        uint32_t body_len = ntoh32(net_len);
        if (body_len == 0 || body_len > 4 * 1024 * 1024) {  // sanity: max 4 MiB
            LOG_WARN("TCPServer", "Suspicious body_len=" << body_len << " from " << peer_addr);
            break;
        }

        std::string body(body_len, '\0');
        if (!recv_exact(sock, &body[0], body_len)) break;

        m_srv_bytes_recv.inc(4 + body_len);

        Message msg = Message::deserialize_body(body);

        MessageHandler h;
        {
            std::lock_guard<std::mutex> lk(handler_mutex_);
            h = handler_;
        }
        if (h) h(std::move(msg));
    }

    m_srv_active.dec();
    close_socket(sock);
    LOG_DEBUG("TCPServer", "Connection from " << peer_addr << " closed");
}

bool TCPServer::recv_exact(socket_t sock, char* buf, size_t n) {
    size_t received = 0;
    while (received < n) {
        int r = ::recv(sock, buf + received,
                       static_cast<int>(n - received), 0);
        if (r <= 0) return false;   // connection closed or error
        received += static_cast<size_t>(r);
    }
    return true;
}
