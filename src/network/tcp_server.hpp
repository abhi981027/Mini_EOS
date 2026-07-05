#pragma once

#include "../../include/platform.hpp"
#include "../../include/logger.hpp"
#include "message.hpp"

#include <string>
#include <thread>
#include <vector>
#include <mutex>
#include <atomic>
#include <functional>

// ─── TCPServer ────────────────────────────────────────────────────────────────
// Listens on a port; spawns a reader thread per accepted connection.
// Each incoming message is decoded and forwarded to the registered handler.

class TCPServer {
public:
    using MessageHandler = std::function<void(Message)>;

    explicit TCPServer(int port, std::string owner_id);
    ~TCPServer();

    void set_message_handler(MessageHandler handler);

    // Bind socket and start accept loop. Non-blocking (runs in background thread).
    bool start();

    // Signal all threads to stop and wait for them to join.
    void stop();

    bool is_running() const { return running_.load(); }

private:
    int         port_;
    std::string owner_id_;  // for logging

    socket_t    listen_sock_ = INVALID_SOCK;
    std::atomic<bool> running_{ false };

    MessageHandler   handler_;
    std::mutex       handler_mutex_;

    std::thread              accept_thread_;
    std::vector<std::thread> conn_threads_;
    std::mutex               conn_threads_mutex_;

    void accept_loop();
    void handle_connection(socket_t conn_sock, std::string peer_addr);

    // Read exactly `n` bytes from socket into buf. Returns false on error/close.
    static bool recv_exact(socket_t sock, char* buf, size_t n);
};
