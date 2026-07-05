#pragma once

#include "message.hpp"
#include <functional>
#include <string>

// ─── Abstract transport interface ─────────────────────────────────────────────
// Decouples the routing/switch layer from TCP specifics.
// A future gRPC transport implements this same interface.

class ITransport {
public:
    virtual ~ITransport() = default;

    // Register the handler called whenever a complete message arrives.
    // Called from the transport's reader thread — handler must be thread-safe.
    using MessageHandler = std::function<void(Message)>;
    virtual void set_message_handler(MessageHandler handler) = 0;

    // Send a message to the named destination node.
    // Returns false if the connection is not (yet) available.
    virtual bool send_to(const std::string& dest_id, const Message& msg) = 0;

    // Start/stop the transport (binds sockets, launches threads, etc.)
    virtual bool start() = 0;
    virtual void stop()  = 0;
};
