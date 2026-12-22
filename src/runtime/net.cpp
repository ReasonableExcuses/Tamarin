// net.cpp - Portable TCP/UDP socket runtime (Winsock2 / POSIX).

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <mutex>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #pragma comment(lib, "ws2_32.lib")
  using TamarinSock = SOCKET;
  constexpr TamarinSock kInvalidSock = INVALID_SOCKET;
  static int sockClose(TamarinSock s) { return closesocket(s); }
  using SockLen = int;
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <sys/types.h>
  #include <unistd.h>
  using TamarinSock = int;
  constexpr TamarinSock kInvalidSock = -1;
  static int sockClose(TamarinSock s) { return close(s); }
  using SockLen = socklen_t;
#endif

static std::once_flag g_wsaInitFlag;
static int g_wsaInitResult = 0;

// One-time thread-safe Winsock 2.2 initialization; no-op on POSIX.
static int ensureNetInit() {
#ifdef _WIN32
    std::call_once(g_wsaInitFlag, []() {
        WSADATA wsa;
        g_wsaInitResult = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) ? 0 : -1;
    });
    return g_wsaInitResult;
#else
    return 0;
#endif
}

// IPv4-only lookup; an empty host sets AI_PASSIVE for wildcard bind.
static bool resolveIPv4OrHost(const char* host, int port, int sockType, struct addrinfo** outRes) {
    if (port < 0 || port > 65535 || !outRes) return false;
    *outRes = nullptr;
    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = sockType;
    if (!host || host[0] == '\0') {
        hints.ai_flags = AI_PASSIVE;
    }
    char portBuf[16];
    std::snprintf(portBuf, sizeof(portBuf), "%d", port);
    const char* node = (host && host[0] != '\0') ? host : nullptr;
    return getaddrinfo(node, portBuf, &hints, outRes) == 0 && *outRes != nullptr;
}

extern "C" {

int tamarin_net_init() {
    return ensureNetInit();
}

int64_t tamarin_tcp_listen(const char* host, int port, int backlog) {
    if (ensureNetInit() != 0) return -1;
    struct addrinfo* res = nullptr;
    if (!resolveIPv4OrHost(host, port, SOCK_STREAM, &res)) return -1;

    TamarinSock s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == kInvalidSock) {
        freeaddrinfo(res);
        return -1;
    }

    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    if (bind(s, res->ai_addr, static_cast<SockLen>(res->ai_addrlen)) != 0) {
        sockClose(s);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);

    if (backlog <= 0) backlog = 128;
    if (listen(s, backlog) != 0) {
        sockClose(s);
        return -1;
    }
    return static_cast<int64_t>(s);
}

int64_t tamarin_tcp_accept(int64_t listener) {
    if (listener < 0 || ensureNetInit() != 0) return -1;
    struct sockaddr_storage addr {};
    SockLen addrLen = sizeof(addr);
    TamarinSock client = accept(static_cast<TamarinSock>(listener),
                                reinterpret_cast<struct sockaddr*>(&addr),
                                &addrLen);
    if (client == kInvalidSock) return -1;
    return static_cast<int64_t>(client);
}

int64_t tamarin_tcp_connect(const char* host, int port) {
    if (!host || host[0] == '\0' || ensureNetInit() != 0) return -1;
    struct addrinfo* res = nullptr;
    if (!resolveIPv4OrHost(host, port, SOCK_STREAM, &res)) return -1;

    TamarinSock s = kInvalidSock;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == kInvalidSock) continue;
        if (connect(s, p->ai_addr, static_cast<SockLen>(p->ai_addrlen)) == 0) {
            break;
        }
        sockClose(s);
        s = kInvalidSock;
    }
    freeaddrinfo(res);
    return (s == kInvalidSock) ? -1 : static_cast<int64_t>(s);
}

int tamarin_tcp_send(int64_t sock, const uint8_t* data, int len) {
    if (sock < 0 || !data || len <= 0) return (len == 0) ? 0 : -1;
    int sent = static_cast<int>(send(static_cast<TamarinSock>(sock),
                                     reinterpret_cast<const char*>(data),
                                     len, 0));
    return sent;
}

int tamarin_tcp_recv(int64_t sock, uint8_t* buf, int maxLen) {
    if (sock < 0 || !buf || maxLen <= 0) return -1;
    int got = static_cast<int>(recv(static_cast<TamarinSock>(sock),
                                    reinterpret_cast<char*>(buf),
                                    maxLen, 0));
    return got;
}

int64_t tamarin_udp_bind(const char* host, int port) {
    if (ensureNetInit() != 0) return -1;
    struct addrinfo* res = nullptr;
    if (!resolveIPv4OrHost(host, port, SOCK_DGRAM, &res)) return -1;

    TamarinSock s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == kInvalidSock) {
        freeaddrinfo(res);
        return -1;
    }
    if (bind(s, res->ai_addr, static_cast<SockLen>(res->ai_addrlen)) != 0) {
        sockClose(s);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    return static_cast<int64_t>(s);
}

int tamarin_udp_send_to(int64_t sock, const char* host, int port, const uint8_t* data, int len) {
    if (sock < 0 || !host || !data || len < 0) return -1;
    struct addrinfo* res = nullptr;
    if (!resolveIPv4OrHost(host, port, SOCK_DGRAM, &res)) return -1;
    int sent = static_cast<int>(sendto(static_cast<TamarinSock>(sock),
                                       reinterpret_cast<const char*>(data),
                                       len, 0,
                                       res->ai_addr,
                                       static_cast<SockLen>(res->ai_addrlen)));
    freeaddrinfo(res);
    return sent;
}

int tamarin_udp_recv_from(int64_t sock, uint8_t* buf, int maxLen) {
    if (sock < 0 || !buf || maxLen <= 0) return -1;
    struct sockaddr_storage src {};
    SockLen srcLen = sizeof(src);
    int got = static_cast<int>(recvfrom(static_cast<TamarinSock>(sock),
                                        reinterpret_cast<char*>(buf),
                                        maxLen, 0,
                                        reinterpret_cast<struct sockaddr*>(&src),
                                        &srcLen));
    return got;
}

int tamarin_net_local_port(int64_t sock) {
    if (sock < 0) return -1;
    struct sockaddr_in addr {};
    SockLen len = sizeof(addr);
    if (getsockname(static_cast<TamarinSock>(sock),
                    reinterpret_cast<struct sockaddr*>(&addr),
                    &len) != 0) {
        return -1;
    }
    return static_cast<int>(ntohs(addr.sin_port));
}

// SO_RCVTIMEO takes DWORD milliseconds on Winsock vs struct timeval on POSIX.
int tamarin_net_set_recv_timeout_ms(int64_t sock, int ms) {
    if (sock < 0 || ms < 0) return -1;
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(ms);
    return setsockopt(static_cast<TamarinSock>(sock), SOL_SOCKET, SO_RCVTIMEO,
                      reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    struct timeval tv {};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return setsockopt(static_cast<TamarinSock>(sock), SOL_SOCKET, SO_RCVTIMEO,
                      &tv, sizeof(tv));
#endif
}

// Win32 toggles non-blocking mode via ioctlsocket(FIONBIO); POSIX updates O_NONBLOCK via fcntl.
int tamarin_net_set_nonblocking(int64_t sock, int nonblocking) {
    if (sock < 0) return -1;
#ifdef _WIN32
    u_long mode = nonblocking ? 1UL : 0UL;
    return (ioctlsocket(static_cast<TamarinSock>(sock), FIONBIO, &mode) == 0) ? 0 : -1;
#else
    int fd = static_cast<int>(sock);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    flags = nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return (fcntl(fd, F_SETFL, flags) == 0) ? 0 : -1;
#endif
}

// timeoutMs: 0 = immediate poll, <0 = block indefinitely.
// Returns 1 if eventMask or POLLHUP fired, 0 on timeout, -1 on POLLERR/POLLNVAL or error.
static int pollSocketEvent(int64_t sock, short eventMask, int timeoutMs) {
    if (sock < 0) return -1;
#ifdef _WIN32
    WSAPOLLFD pfd {};
    pfd.fd = static_cast<SOCKET>(sock);
    pfd.events = eventMask;
    int rc = WSAPoll(&pfd, 1, timeoutMs);
    if (rc <= 0) return rc;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    return (pfd.revents & (eventMask | POLLHUP)) ? 1 : 0;
#else
    struct pollfd pfd {};
    pfd.fd = static_cast<int>(sock);
    pfd.events = eventMask;
    int rc = poll(&pfd, 1, timeoutMs);
    if (rc <= 0) return rc;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    return (pfd.revents & (eventMask | POLLHUP)) ? 1 : 0;
#endif
}

int tamarin_net_poll_read(int64_t sock, int timeoutMs) {
    return pollSocketEvent(sock, POLLIN, timeoutMs);
}

int tamarin_net_poll_write(int64_t sock, int timeoutMs) {
    return pollSocketEvent(sock, POLLOUT, timeoutMs);
}

void tamarin_net_close(int64_t sock) {
    if (sock >= 0) {
        sockClose(static_cast<TamarinSock>(sock));
    }
}

} // extern "C"
