#include "net.hpp"

#ifdef _WIN32
    #ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
        #define _WINSOCK_DEPRECATED_NO_WARNINGS
    #endif
    // Geode's precompiled header already pulls in <windows.h>, and with it the old winsock.h; winsock2.h
    // cannot be included after that (redefinition errors). Everything used below exists in both headers,
    // so only include winsock2.h when no winsock header has been included yet.
    #ifndef _WINSOCKAPI_
        #ifndef WIN32_LEAN_AND_MEAN
            #define WIN32_LEAN_AND_MEAN
        #endif
        #ifndef NOMINMAX
            #define NOMINMAX
        #endif
        #include <winsock2.h>
    #endif
    #ifndef TCP_NODELAY
        #define TCP_NODELAY 0x0001
    #endif
    namespace {
        using sock_t = SOCKET;
        constexpr sock_t kBad = INVALID_SOCKET;
        void closeSock(sock_t s) { closesocket(s); }
        void ensureWsa() {
            static bool ok = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
            (void)ok;
        }
        constexpr int kSendFlags = 0;
    }
#else
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <sys/select.h>
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <unistd.h>
    namespace {
        using sock_t = int;
        constexpr sock_t kBad = -1;
        void closeSock(sock_t s) { ::close(s); }
        void ensureWsa() {}
        #ifdef MSG_NOSIGNAL
        constexpr int kSendFlags = MSG_NOSIGNAL;
        #else
        constexpr int kSendFlags = 0;
        #endif
    }
#endif

bool FlyNet::connect(std::string const& host, int port) {
    close();
    ensureWsa();
    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(port));
    std::string h = (host == "localhost") ? "127.0.0.1" : host;
    unsigned long ip = inet_addr(h.c_str());
    if (ip == INADDR_NONE) { closeSock(s); return false; }
    addr.sin_addr.s_addr = ip;
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { closeSock(s); return false; }

    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&one), sizeof(one));
    m_sock = static_cast<long long>(s);
    m_buf.clear();
    return true;
}

void FlyNet::close() {
    if (m_sock != -1) closeSock(static_cast<sock_t>(m_sock));
    m_sock = -1;
    m_buf.clear();
}

bool FlyNet::sendLine(std::string const& line) {
    if (m_sock == -1) return false;
    std::string msg = line + "\n";
    size_t off = 0;
    while (off < msg.size()) {
        auto n = ::send(static_cast<sock_t>(m_sock), msg.data() + off, static_cast<int>(msg.size() - off), kSendFlags);
        if (n <= 0) { close(); return false; }
        off += static_cast<size_t>(n);
    }
    return true;
}

bool FlyNet::recvLine(std::string& out, int timeoutMs) {
    while (true) {
        auto pos = m_buf.find('\n');
        if (pos != std::string::npos) {
            out = m_buf.substr(0, pos);
            m_buf.erase(0, pos + 1);
            if (!out.empty() && out.back() == '\r') out.pop_back();
            return true;
        }
        if (m_sock == -1) return false;

        sock_t s = static_cast<sock_t>(m_sock);
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
#ifdef _WIN32
        int r = ::select(0, &rf, nullptr, nullptr, &tv);
#else
        int r = ::select(s + 1, &rf, nullptr, nullptr, &tv);
#endif
        if (r <= 0) return false;  // timeout or error

        char tmp[512];
        auto n = ::recv(s, tmp, sizeof(tmp), 0);
        if (n <= 0) { close(); return false; }
        m_buf.append(tmp, static_cast<size_t>(n));
    }
}
