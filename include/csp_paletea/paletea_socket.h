#pragma once

// Portable TCP socket helpers for Windows (Winsock2) and Linux/POSIX.
// Keeps core server and protocol code 100% cross-platform with zero third-party deps.

#include <cstddef>
#include <cstdint>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace cspdp {

#ifdef _WIN32
using PaleteaSocket = SOCKET;
constexpr PaleteaSocket kInvalidSocket = INVALID_SOCKET;
#else
using PaleteaSocket = int;
constexpr PaleteaSocket kInvalidSocket = -1;
#endif

inline void ensureSocketSubsystemInit() {
#ifdef _WIN32
    static const bool sInit = []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        return true;
    }();
    (void)sInit;
#else
    static const bool sInit = []() {
        std::signal(SIGPIPE, SIG_IGN);
        return true;
    }();
    (void)sInit;
#endif
}

inline void closePaleteaSocket(PaleteaSocket s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

inline void shutdownPaleteaSocket(PaleteaSocket s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
}

inline void setSocketNoDelay(PaleteaSocket s) {
    if (s == kInvalidSocket) return;
    int flag = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&flag), sizeof(flag));
}

inline void setSocketKeepAlive(PaleteaSocket s) {
    if (s == kInvalidSocket) return;
    int flag = 1;
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&flag), sizeof(flag));
#ifdef _WIN32
    tcp_keepalive ka{};
    ka.onoff             = 1;
    ka.keepalivetime     = 10000; // Probe after 10s idle (instead of Windows' 2-hour default)
    ka.keepaliveinterval = 2000;  // Retry every 2s
    DWORD bytesReturned = 0;
    WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytesReturned, nullptr, nullptr);
#else
#ifdef TCP_KEEPIDLE
    int idle = 10;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 2;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
    int cnt = 4;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
#endif
}

inline void setSocketReuseAddr(PaleteaSocket s) {
    if (s == kInvalidSocket) return;
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
}

inline void setSocketSendTimeoutMs(PaleteaSocket s, int timeoutMs) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(timeoutMs);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

inline void setSocketRecvTimeoutMs(PaleteaSocket s, int timeoutMs) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(timeoutMs);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

inline bool sendAllPaleteaSocket(PaleteaSocket s, const uint8_t* data, size_t len) {
    size_t sent = 0;
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    while (sent < len) {
#ifdef _WIN32
        int chunk = static_cast<int>((len - sent) > 0x7FFFFFFF ? 0x7FFFFFFF : (len - sent));
        int n = send(s, reinterpret_cast<const char*>(data + sent), chunk, kSendFlags);
        if (n <= 0) return false;
#else
        ssize_t n = send(s, reinterpret_cast<const char*>(data + sent), len - sent, kSendFlags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
#endif
        sent += static_cast<size_t>(n);
    }
    return true;
}

inline bool recvAllPaleteaSocket(PaleteaSocket s, uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
#ifdef _WIN32
        int chunk = static_cast<int>((len - got) > 0x7FFFFFFF ? 0x7FFFFFFF : (len - got));
        int n = recv(s, reinterpret_cast<char*>(data + got), chunk, 0);
        if (n <= 0) return false;
#else
        ssize_t n = recv(s, reinterpret_cast<char*>(data + got), len - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
#endif
        got += static_cast<size_t>(n);
    }
    return true;
}

template <typename ShouldStopFn>
inline bool recvAllPaleteaSocketWhile(PaleteaSocket s, uint8_t* data, size_t len, ShouldStopFn shouldStop) {
    size_t got = 0;
    while (got < len) {
        if (shouldStop()) return false;
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(s, &readSet);
        struct timeval tv{};
        tv.tv_sec  = 0;
        tv.tv_usec = 50 * 1000; // 50ms idle wakeup; 0us when data is ready
#ifdef _WIN32
        int sel = select(0, &readSet, nullptr, nullptr, &tv);
#else
        int sel = select(s + 1, &readSet, nullptr, nullptr, &tv);
        if (sel < 0 && errno == EINTR) continue;
#endif
        if (sel < 0) return false;
        if (sel == 0) continue;
#ifdef _WIN32
        int chunk = static_cast<int>((len - got) > 0x7FFFFFFF ? 0x7FFFFFFF : (len - got));
        int n = recv(s, reinterpret_cast<char*>(data + got), chunk, 0);
        if (n <= 0) return false;
#else
        ssize_t n = recv(s, reinterpret_cast<char*>(data + got), len - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
#endif
        got += static_cast<size_t>(n);
    }
    return true;
}

inline int waitSocketReadableMs(PaleteaSocket s, int timeoutMs) {
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(s, &readSet);
    struct timeval tv{};
    tv.tv_sec  = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
#ifdef _WIN32
    return select(0, &readSet, nullptr, nullptr, &tv);
#else
    int sel = select(s + 1, &readSet, nullptr, nullptr, &tv);
    if (sel < 0 && errno == EINTR) return 0;
    return sel;
#endif
}

} // namespace cspdp
