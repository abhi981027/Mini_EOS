#pragma once

#include "../../include/platform.hpp"
#include "../../include/logger.hpp"
#include "../switch/ring_buffer.hpp"
#include "message.hpp"

#include <string>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <chrono>

// ─── TCPClient ────────────────────────────────────────────────────────────────
// Maintains one persistent TCP connection to a remote node.
//
// Phase 5+ lock-free send path:
//   send_async(msg) — serialises msg and pushes the frame to a per-client
//                     RingBuffer<string, OUTBOUND_DEPTH>.  Lock-free: one CAS.
//   sender_loop()   — dedicated thread that drains the ring buffer and writes
//                     frames to the socket.  Sole writer of the socket fd.
//                     sock_mutex_ is no longer needed on the hot path.
//
//   send(msg)       — control-plane helper; calls send_async() internally.
//                     Kept for API compat (hello, LSA flood, handshake).

class TCPClient {
public:
    using MessageHandler = std::function<void(Message)>;

    static constexpr size_t OUTBOUND_DEPTH = 512;   // per-client outbound ring

    TCPClient(std::string local_id, std::string remote_id,
              std::string host, int port);
    ~TCPClient();

    void set_message_handler(MessageHandler handler);

    bool start();
    void stop();

    // ── Lock-free send (data-plane) ──────────────────────────────────────
    // Serialises msg and enqueues the frame.  Returns false if queue full.
    // Called from PacketEngine workers — must not block or acquire locks.
    bool send_async(const Message& msg);

    // ── Synchronous send (control-plane) ─────────────────────────────────
    // Alias for send_async — control plane doesn't distinguish.
    bool send(const Message& msg) { return send_async(msg); }

    bool is_connected()  const { return connected_.load(); }
    bool is_admin_down() const { return admin_down_.load(); }
    const std::string& remote_id() const { return remote_id_; }

    void set_admin_down(bool down);

private:
    std::string local_id_;
    std::string remote_id_;
    std::string host_;
    int         port_;

    socket_t           sock_ = INVALID_SOCK;
    std::atomic<bool>  connected_{ false };
    std::atomic<bool>  running_{ false };
    std::atomic<bool>  admin_down_{ false };

    // ── Outbound ring buffer (lock-free push from any thread) ─────────────
    RingBuffer<std::string, OUTBOUND_DEPTH> outbound_;

    // sock_ is written ONLY by sender_thread_ — no mutex needed for writes
    mutable std::mutex sock_mutex_;      // guards sock_ for non-sender users
                                         // (close on admin-down, stop)
    mutable std::mutex handler_mutex_;
    MessageHandler     handler_;

    std::thread worker_thread_;   // connect + receive loop
    std::thread sender_thread_;   // drain outbound_ → socket write

    void worker_loop();
    void sender_loop();
    bool try_connect();
    void send_handshake();
    void receive_loop();

    // Direct socket write (called only from sender_loop)
    bool write_frame(const std::string& frame);

    static bool recv_exact(socket_t sock, char* buf, size_t n);

    static constexpr int INITIAL_BACKOFF_MS = 500;
    static constexpr int MAX_BACKOFF_MS     = 8000;
};
