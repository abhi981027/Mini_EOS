#pragma once

#include <string>
#include <functional>

// ─── Adjacency FSM states ─────────────────────────────────────────────────��───
// Mirrors OSPF neighbour state machine (simplified to Phase-2 relevant states).
//
//   DOWN ──► INIT ──► TWO_WAY
//    ▲         │          │
//    └─────────┴─��────────┘  (dead timer / lost bidirectionality)
//
//  DOWN     – no hellos received, or dead timer expired.
//  INIT     – hello received but we have not seen ourselves in their neighbor list.
//  TWO_WAY  – bidirectional: we appear in their NEIGHBORS field.
//
//  Phases 4+ will add EXSTART / EXCHANGE / LOADING / FULL for DB sync.
enum class AdjState : uint8_t {
    DOWN     = 0,
    INIT     = 1,
    TWO_WAY  = 2,
};

inline const char* adj_state_str(AdjState s) {
    switch (s) {
        case AdjState::DOWN:    return "DOWN";
        case AdjState::INIT:    return "INIT";
        case AdjState::TWO_WAY: return "TWO_WAY";
    }
    return "?";
}

// ─── Events emitted by NeighborManager ───────────────────────────────────────
enum class AdjEventType : uint8_t {
    NEIGHBOR_UP,        // state reached TWO_WAY
    NEIGHBOR_DOWN,      // state fell to DOWN from any UP state
    NEIGHBOR_INIT,      // state reached INIT (first hello)
};

struct AdjacencyEvent {
    AdjEventType type;
    std::string  neighbor_id;
    AdjState     old_state;
    AdjState     new_state;
};

using AdjacencyCallback = std::function<void(const AdjacencyEvent&)>;
