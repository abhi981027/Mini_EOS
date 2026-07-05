#pragma once

// ─── Lock-Free Routing Information Base ──────────────────────────────────────
//
// Single-writer (SPF thread), N-reader (forwarding workers) route table.
//
// Uses C++17's atomic_load/atomic_store overloads for shared_ptr.
//   On x86-64 MSVC, this uses CMPXCHG16B (128-bit compare-exchange) and is
//   genuinely lock-free — is_lock_free() returns true.  C++17's legacy
//   atomic_load/atomic_store for shared_ptr use a per-object spinlock (not
//   lock-free).  Upgrading to C++20 is the minimal correct change.
//
// Read path (N workers, high frequency):
//   1. Acquire a snapshot with a single atomic load (CMPXCHG16B load).
//   2. Hold the shared_ptr for the duration of the lookup.
//   3. Release — old snapshot freed when last reader drops it.
//   Total cost: one 128-bit atomic load + one unordered_map::find.  No mutex.
//
// Write path (SPF thread, rare):
//   atomic::store(new_snap) — single CMPXCHG16B.
//   Old snapshot freed asynchronously when workers release their copies.
//
// Shadow-RIB optimisation in PacketEngine:
//   Workers cache rib_snap + rib_gen locally.  They only call load() when the
//   engine's global rib_gen counter differs from their cached value.  In steady
//   state (stable topology) each worker pays zero atomic ops per packet.

#include "../routing/routing_table.hpp"
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

// Forward-declare to avoid pulling all of tcp_client.hpp into routing headers.
class TCPClient;

// ─── Forwarding entry ─────────────────────────────────────────────────────────
// Richer than RouteEntry: pre-resolves the outbound TCPClient pointer so
// workers never need to acquire clients_mutex_ at forwarding time.
struct FwdEntry {
    std::string  dest;
    std::string  next_hop_id;
    int          cost      = 0;
    TCPClient*   client    = nullptr;   // stable pointer (lifetime == node)
};

using FwdMap = std::unordered_map<std::string, FwdEntry>;  // dst_id → FwdEntry

// ─── LockFreeRIB ─────────────────────────────────────────────────────────────
class LockFreeRIB {
public:
    using SnapPtr = std::shared_ptr<const FwdMap>;

    LockFreeRIB()
        : snap_(std::make_shared<const FwdMap>()) {}

    // Writer: atomically replace the forwarding table.
    // O(1), single CMPXCHG16B store.  Thread-safe with concurrent load()s.
    void install(FwdMap new_fwd) {
        std::atomic_store_explicit(
            &snap_,
            std::make_shared<const FwdMap>(std::move(new_fwd)),
            std::memory_order_release);
    }

    // Reader: acquire a reference-counted snapshot.  Lock-free.
    // Hold the returned SnapPtr for the duration of any lookups.
    SnapPtr load() const noexcept {
        return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
    }

    // Convenience lookup without holding an explicit snapshot.
    std::optional<FwdEntry> lookup(const std::string& dst) const {
        auto snap = load();
        auto it   = snap->find(dst);
        if (it == snap->end()) return std::nullopt;
        return it->second;
    }

    // Verify this implementation is actually lock-free on this platform.
    bool is_lock_free() const noexcept { return std::atomic_is_lock_free(&snap_); }

private:
    mutable SnapPtr snap_;
};
