#include "tcp_client.hpp"
#include "../../include/metrics.hpp"

#include <cstring>
#include <sstream>

// ─── Metrics registered once at first use ────────────────────────────────────
static Counter&   m_bytes_sent    = METRICS.counter("minieos_tcp_bytes_sent_total",     "TCP bytes sent");
static Counter&   m_bytes_recv    = METRICS.counter("minieos_tcp_bytes_received_total", "TCP bytes received");
static Counter&   m_reconnects    = METRICS.counter("minieos_tcp_reconnects_total",     "TCP reconnect attempts");
static Counter&   m_send_qfull    = METRICS.counter("minieos_tcp_send_queue_full_total","TCP outbound queue drops");
static Gauge&     m_conns_active  = METRICS.gauge  ("minieos_tcp_connections_active",   "Active TCP connections");

TCPClient::TCPClient(std::string local_id, std::string remote_id,
                     std::string host, int port)
    : local_id_(std::move(local_id))
    , remote_id_(std::move(remote_id))
    , host_(std::move(host))
    , port_(port)
{}

TCPClient::~TCPClient() { stop(); }

void TCPClient::set_message_handler(MessageHandler handler) {
    std::lock_guard<std::mutex> lk(handler_mutex_);
    handler_ = std::move(handler);
}

bool TCPClient::start() {
    running_.store(true);
    worker_thread_ = std::thread(&TCPClient::worker_loop, this);
    sender_thread_ = std::thread(&TCPClient::sender_loop, this);
    return true;
}

void TCPClient::stop() {
    if (!running_.exchange(false)) return;

    connected_.store(false);
    {
        std::lock_guard<std::mutex> lk(sock_mutex_);
        if (sock_ != INVALID_SOCK) {
            close_socket(sock_);
            sock_ = INVALID_SOCK;
        }
    }
    if (worker_thread_.joinable()) worker_thread_.join();
    if (sender_thread_.joinable()) sender_thread_.join();
    LOG_DEBUG("TCPClient", "Client to " << remote_id_ << " stopped");
}

// ─── Lock-free send ───────────────────────────────────────────────────────────
// Callers (PacketEngine workers, hello loop, LSA flood) push a serialised
// frame to the ring buffer.  sender_loop() drains it and writes to the socket.
// The only synchronisation is one CAS in RingBuffer::try_push.

bool TCPClient::send_async(const Message& msg) {
    if (!connected_.load(std::memory_order_relaxed)) return false;

    std::string frame = msg.serialize();
    if (!outbound_.try_push(std::move(frame))) {
        LOG_DEBUG("TCPClient", "Outbound queue full to " << remote_id_);
        m_send_qfull.inc();
        return false;
    }
    return true;
}

// ─── Sender loop (dedicated thread) ──────────────────────────────────────────
// Sole writer of the socket fd.  Drains outbound_ and writes frames.
// Using a dedicated sender thread means:
//   • sock_ write never needs a mutex — only one thread writes to it.
//   • Forwarding workers pay zero lock overhead for sends.

void TCPClient::sender_loop() {
    while (running_.load(std::memory_order_relaxed)) {
        std::string frame;
        if (outbound_.try_pop(frame)) {
            if (!write_frame(frame)) {
                // Socket broke — mark disconnected; worker_loop will reconnect
                connected_.store(false);
            }
        } else {
            std::this_thread::yield();
        }
    }
    // Drain remaining frames (best-effort on shutdown)
    std::string frame;
    while (outbound_.try_pop(frame)) {
        if (connected_.load()) write_frame(frame);
    }
}

bool TCPClient::write_frame(const std::string& frame) {
    // Must be called from sender_loop only — no mutex needed here
    socket_t s;
    { std::lock_guard<std::mutex> lk(sock_mutex_); s = sock_; }
    if (s == INVALID_SOCK) return false;

    size_t total = 0;
    while (total < frame.size()) {
        int sent = ::send(s,
                          frame.data() + total,
                          static_cast<int>(frame.size() - total), 0);
        if (sent <= 0) return false;
        total += static_cast<size_t>(sent);
    }
    m_bytes_sent.inc(total);
    return true;
}

// ─── Admin-down ───────────────────────────────────────────────────────────────

void TCPClient::set_admin_down(bool down) {
    admin_down_.store(down, std::memory_order_relaxed);
    if (down) {
        connected_.store(false);
        std::lock_guard<std::mutex> lk(sock_mutex_);
        if (sock_ != INVALID_SOCK) {
            close_socket(sock_);
            sock_ = INVALID_SOCK;
        }
        LOG_INFO("TCPClient", remote_id_ << ": admin-down set");
    } else {
        LOG_INFO("TCPClient", remote_id_ << ": admin-down cleared — will reconnect");
    }
}

// ─── Worker loop (connect + receive) ─────────────────────────────────────────

void TCPClient::worker_loop() {
    int backoff_ms = INITIAL_BACKOFF_MS;

    while (running_.load()) {
        if (admin_down_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            backoff_ms = INITIAL_BACKOFF_MS;
            continue;
        }

        if (try_connect()) {
            backoff_ms = INITIAL_BACKOFF_MS;
            send_handshake();
            receive_loop();
        }
        if (!running_.load()) break;

        m_reconnects.inc();
        LOG_INFO("TCPClient", "Reconnecting to " << remote_id_
                              << " in " << backoff_ms << "ms");
        std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        backoff_ms = (std::min)(backoff_ms * 2, MAX_BACKOFF_MS);
    }
}

bool TCPClient::try_connect() {
    socket_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCK) {
        LOG_ERROR("TCPClient", "socket() failed: " << socket_errno());
        return false;
    }

    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_str = std::to_string(port_);
    if (::getaddrinfo(host_.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        LOG_WARN("TCPClient", "getaddrinfo() failed for " << host_ << ":" << port_);
        close_socket(s);
        return false;
    }

    int rc = ::connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    ::freeaddrinfo(res);

    if (rc == SOCK_ERR) {
        LOG_DEBUG("TCPClient", "connect() to " << remote_id_
                               << " failed: " << socket_errno());
        close_socket(s);
        return false;
    }

    // Tune socket buffers + TCP_NODELAY
    {
        static constexpr int BUF = 256 * 1024;
        int nd = 1;
#ifdef _WIN32
        ::setsockopt(s, SOL_SOCKET, SO_SNDBUF,
                     reinterpret_cast<const char*>(&BUF), sizeof(BUF));
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF,
                     reinterpret_cast<const char*>(&BUF), sizeof(BUF));
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nd), sizeof(nd));
#else
        ::setsockopt(s, SOL_SOCKET, SO_SNDBUF, &BUF, sizeof(BUF));
        ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &BUF, sizeof(BUF));
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
#endif
    }

    {
        std::lock_guard<std::mutex> lk(sock_mutex_);
        sock_ = s;
    }
    connected_.store(true);
    m_conns_active.inc();
    LOG_INFO("TCPClient", "Connected to " << remote_id_
                          << " (" << host_ << ":" << port_ << ")");
    return true;
}

void TCPClient::send_handshake() {
    Message hs;
    hs.type      = MsgType::HANDSHAKE;
    hs.from_node = local_id_;
    hs.to_node   = remote_id_;
    hs.seq_num   = 0;
    send_async(hs);
    LOG_DEBUG("TCPClient", "Handshake sent to " << remote_id_);
}

void TCPClient::receive_loop() {
    while (running_.load() && connected_.load()) {
        socket_t s;
        { std::lock_guard<std::mutex> lk(sock_mutex_); s = sock_; }
        if (s == INVALID_SOCK) break;

        uint32_t net_len = 0;
        if (!recv_exact(s, reinterpret_cast<char*>(&net_len), 4)) break;

        uint32_t body_len = ntoh32(net_len);
        if (body_len == 0 || body_len > 4 * 1024 * 1024) break;

        std::string body(body_len, '\0');
        if (!recv_exact(s, &body[0], body_len)) break;

        m_bytes_recv.inc(4 + body_len);
        Message msg = Message::deserialize_body(body);

        MessageHandler h;
        { std::lock_guard<std::mutex> lk(handler_mutex_); h = handler_; }
        if (h) h(std::move(msg));
    }

    connected_.store(false);
    m_conns_active.dec();
    std::lock_guard<std::mutex> lk(sock_mutex_);
    if (sock_ != INVALID_SOCK) {
        close_socket(sock_);
        sock_ = INVALID_SOCK;
    }
    LOG_INFO("TCPClient", "Disconnected from " << remote_id_);
}

bool TCPClient::recv_exact(socket_t sock, char* buf, size_t n) {
    size_t received = 0;
    while (received < n) {
        int r = ::recv(sock, buf + received,
                       static_cast<int>(n - received), 0);
        if (r <= 0) return false;
        received += static_cast<size_t>(r);
    }
    return true;
}
