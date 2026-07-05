#pragma once

// ─── Socket portability layer ─────────────────────────────────────────────────
// Abstracts away Winsock2 vs POSIX so upper layers use socket_t uniformly.

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #define NOMINMAX                  // suppress min/max macros from windows.h
    #ifndef _WIN32_WINNT
        #define _WIN32_WINNT 0x0601   // Windows 7+
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")

    using socket_t = SOCKET;
    #define INVALID_SOCK  INVALID_SOCKET
    #define SOCK_ERR      SOCKET_ERROR

    inline void  close_socket(socket_t s) { ::closesocket(s); }
    inline int   socket_errno()           { return ::WSAGetLastError(); }

    inline bool init_sockets() {
        WSADATA wsa{};
        return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }
    inline void cleanup_sockets() { ::WSACleanup(); }

#else
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <netdb.h>
    #include <cerrno>

    using socket_t = int;
    #define INVALID_SOCK  (-1)
    #define SOCK_ERR      (-1)

    inline void  close_socket(socket_t s) { ::close(s); }
    inline int   socket_errno()           { return errno; }
    inline bool  init_sockets()           { return true; }
    inline void  cleanup_sockets()        {}
#endif

#include <cstdint>

// ─── Byte-order helpers ────────────────────────────────────────────────────────
inline uint32_t hton32(uint32_t v) { return htonl(v); }
inline uint32_t ntoh32(uint32_t v) { return ntohl(v); }
