// raw.net — TCP/UDP sockets (IPv4) and poll. Socket handles are opaque
// integers validated against a registry, like raw.memory blocks.
// Blocking calls block the OS thread; from async fibers use non-blocking
// sockets with poll(), or use thread functions.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if RAW_WINDOWS
#include <ws2tcpip.h>
#include <windows.h>
using sock_t = SOCKET;
static const sock_t BAD_SOCK = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
static const sock_t BAD_SOCK = -1;
#endif

namespace {

using rawi::deref;

std::mutex g_mutex;
std::unordered_map<long long, sock_t> g_socks;
long long g_nextHandle = 1;
std::once_flag g_netOnce;

void netInit() {
#if RAW_WINDOWS
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    std::signal(SIGPIPE, SIG_IGN); // report EPIPE instead of dying
#endif
}

void ensureNet() { std::call_once(g_netOnce, netInit); }

std::string sockErr() {
#if RAW_WINDOWS
    int e = WSAGetLastError();
    char *msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
                   nullptr, (DWORD)e, 0, (char *)&msg, 0, nullptr);
    std::string s = msg ? msg : " winsock error";
    if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    char buf[512];
    std::snprintf(buf, sizeof buf, "%s (WSA %d)", s.c_str(), e);
    return buf;
#else
    return std::strerror(errno);
#endif
}

[[noreturn]] void failInvalid(const char *fn, long long h) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "raw.net.%s: invalid socket handle %lld", fn, h);
    rawi::fail(P_ERR_TYPE, msg);
}

[[noreturn]] void failNet(const char *fn, const std::string &what) {
    rawi::fail(P_ERR_IO, (std::string("raw.net.") + fn + ": " + what + ": " + sockErr()).c_str());
}

sock_t findSock(long long h, const char *fn) {
    ensureNet();
    g_mutex.lock();
    auto it = g_socks.find(h);
    sock_t s = it == g_socks.end() ? BAD_SOCK : it->second;
    bool found = it != g_socks.end();
    g_mutex.unlock();
    if (!found) failInvalid(fn, h);
    return s;
}

sock_t sockArg(PValue **a, int64_t n, int64_t i, const char *fn) {
    long long h;
    if (!rawi::intArg(a, n, i, h)) {
        std::string msg = std::string("raw.net.") + fn + ": expects a socket handle";
        rawi::fail(P_ERR_TYPE, msg.c_str());
    }
    return findSock(h, fn);
}

long long registerSock(sock_t s) {
    std::lock_guard<std::mutex> lock(g_mutex);
    long long h = g_nextHandle++;
    g_socks[h] = s;
    return h;
}

void needStr(PValue **a, int64_t n, int64_t i, std::string &out, const char *msg) {
    const char *d; size_t len;
    if (!rawi::strArg(a, n, i, &d, &len)) rawi::fail(P_ERR_TYPE, msg);
    out.assign(d, len);
}

sockaddr_in makeAddr(const std::string &host, long long port) {
    sockaddr_in sin;
    std::memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    if (host.empty() || host == "0.0.0.0") {
        sin.sin_addr.s_addr = htonl(INADDR_ANY);
        return sin;
    }
    if (inet_pton(AF_INET, host.c_str(), &sin.sin_addr) == 1) return sin;
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) {
        failNet("resolve", "cannot resolve '" + host + "'");
    }
    sin = *(sockaddr_in *)res->ai_addr;
    sin.sin_port = htons((uint16_t)port);
    freeaddrinfo(res);
    return sin;
}

long long portArg(PValue **a, int64_t n, int64_t i, const char *fn) {
    long long port;
    if (!rawi::intArg(a, n, i, port) || port < 0 || port > 65535) {
        std::string msg = std::string("raw.net.") + fn + ": expects a port in [0, 65535]";
        rawi::fail(P_ERR_TYPE, msg.c_str());
    }
    return port;
}

PValue *bi_tcpServer(PEnv *, int64_t n, PValue **a) {
    ensureNet();
    long long port = portArg(a, n, 0, "tcpServer");
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == BAD_SOCK) failNet("tcpServer", "socket() failed");
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    sockaddr_in sin = makeAddr("", port);
    if (bind(s, (sockaddr *)&sin, sizeof(sin)) != 0) {
#if RAW_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        failNet("tcpServer", "bind() failed");
    }
    if (listen(s, 128) != 0) {
#if RAW_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        failNet("tcpServer", "listen() failed");
    }
    return p_int(registerSock(s));
}

PValue *bi_tcpClient(PEnv *, int64_t n, PValue **a) {
    ensureNet();
    std::string host;
    needStr(a, n, 0, host, "raw.net.tcpClient: expects (host, port)");
    long long port = portArg(a, n, 1, "tcpClient");
    sockaddr_in sin = makeAddr(host, port);
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == BAD_SOCK) failNet("tcpClient", "socket() failed");
    if (connect(s, (sockaddr *)&sin, sizeof(sin)) != 0) {
#if RAW_WINDOWS
        closesocket(s);
#else
        close(s);
#endif
        failNet("tcpClient", "connect() to '" + host + "' failed");
    }
    return p_int(registerSock(s));
}

PValue *bi_accept(PEnv *, int64_t n, PValue **a) {
    sock_t srv = sockArg(a, n, 0, "accept");
    for (;;) {
        sock_t c = accept(srv, nullptr, nullptr);
        if (c != BAD_SOCK) return p_int(registerSock(c));
#if RAW_WINDOWS
        if (WSAGetLastError() != WSAEINTR) break;
#else
        if (errno != EINTR) break;
#endif
    }
    failNet("accept", "accept() failed");
}

PValue *bi_udp(PEnv *, int64_t, PValue **) {
    ensureNet();
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) failNet("udp", "socket() failed");
    return p_int(registerSock(s));
}

PValue *bi_bindUdp(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "bindUdp");
    long long port = portArg(a, n, 1, "bindUdp");
    sockaddr_in sin = makeAddr("", port);
    if (bind(s, (sockaddr *)&sin, sizeof(sin)) != 0)
        failNet("bindUdp", "bind() failed");
    return p_nil();
}

PValue *bi_localPort(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "localPort");
    sockaddr_in sin;
    socklen_t len = sizeof(sin);
    if (getsockname(s, (sockaddr *)&sin, &len) != 0)
        failNet("localPort", "getsockname() failed");
    return p_int((long long)ntohs(sin.sin_port));
}

PValue *bi_localAddr(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "localAddr");
    sockaddr_in sin;
    socklen_t len = sizeof(sin);
    if (getsockname(s, (sockaddr *)&sin, &len) != 0)
        failNet("localAddr", "getsockname() failed");
    char buf[64];
    const char *host = inet_ntop(AF_INET, &sin.sin_addr, buf, sizeof(buf));
    PValue *map = p_map();
    p_index_set_string(map, "host", p_string(host ? host : ""));
    p_index_set_string(map, "port", p_int((long long)ntohs(sin.sin_port)));
    return map;
}

PValue *bi_send(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "send");
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.net.send: expects (socket, data)");
#if RAW_WINDOWS
    int r = send(s, d ? d : "", (int)len, 0);
    if (r == SOCKET_ERROR) failNet("send", "send() failed");
    return p_int((long long)r);
#else
    ssize_t r = send(s, d, len, MSG_NOSIGNAL);
    if (r < 0) failNet("send", "send() failed");
    return p_int((long long)r);
#endif
}

PValue *bi_sendAll(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "sendAll");
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.net.sendAll: expects (socket, data)");
    size_t sent = 0;
    while (sent < len) {
#if RAW_WINDOWS
        int r = send(s, d + sent, (int)(len - sent), 0);
        if (r == SOCKET_ERROR) failNet("sendAll", "send() failed");
#else
        ssize_t r = send(s, d + sent, len - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            failNet("sendAll", "send() failed");
        }
#endif
        if (r == 0) failNet("sendAll", "connection closed during send");
        sent += (size_t)r;
    }
    return p_int((long long)sent);
}

PValue *bi_recv(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "recv");
    long long count;
    if (!rawi::intArg(a, n, 1, count) || count < 0)
        rawi::fail(P_ERR_TYPE, "raw.net.recv: expects (socket, maxBytes)");
    std::vector<char> buf((size_t)count);
#if RAW_WINDOWS
    int r = count ? recv(s, buf.data(), (int)count, 0) : 0;
    if (r == SOCKET_ERROR) failNet("recv", "recv() failed");
#else
    ssize_t r = count ? recv(s, buf.data(), (size_t)count, 0) : 0;
    if (r < 0) {
        if (errno == EINTR) return p_string("");
        failNet("recv", "recv() failed");
    }
#endif
    // r == 0: orderly EOF -> empty string
    return p_string_len(buf.data(), (int64_t)r);
}

PValue *bi_recvAll(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "recvAll");
    long long count;
    if (!rawi::intArg(a, n, 1, count) || count < 0)
        rawi::fail(P_ERR_TYPE, "raw.net.recvAll: expects (socket, byteCount)");
    std::string out;
    std::vector<char> buf(8192);
    while ((long long)out.size() < count) {
        size_t want = buf.size();
        long long remain = count - (long long)out.size();
        if (remain < (long long)want) want = (size_t)remain;
#if RAW_WINDOWS
        int r = recv(s, buf.data(), (int)want, 0);
        if (r == SOCKET_ERROR) failNet("recvAll", "recv() failed");
#else
        ssize_t r = recv(s, buf.data(), want, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            failNet("recvAll", "recv() failed");
        }
#endif
        if (r == 0) break; // EOF: short read
        out.append(buf.data(), (size_t)r);
    }
    return rawi::makeStr(out);
}

PValue *bi_sendTo(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "sendTo");
    const char *d; size_t len;
    std::string host;
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.net.sendTo: expects (socket, data, host, port)");
    needStr(a, n, 2, host, "raw.net.sendTo: expects (socket, data, host, port)");
    long long port = portArg(a, n, 3, "sendTo");
    sockaddr_in sin = makeAddr(host, port);
#if RAW_WINDOWS
    int r = sendto(s, d ? d : "", (int)len, 0, (sockaddr *)&sin, sizeof(sin));
    if (r == SOCKET_ERROR) failNet("sendTo", "sendto() failed");
    return p_int((long long)r);
#else
    ssize_t r = sendto(s, d, len, MSG_NOSIGNAL, (sockaddr *)&sin, sizeof(sin));
    if (r < 0) failNet("sendTo", "sendto() failed");
    return p_int((long long)r);
#endif
}

PValue *bi_recvFrom(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "recvFrom");
    long long count;
    if (!rawi::intArg(a, n, 1, count) || count < 0)
        rawi::fail(P_ERR_TYPE, "raw.net.recvFrom: expects (socket, maxBytes)");
    std::vector<char> buf((size_t)count);
    sockaddr_in from;
    socklen_t flen = sizeof(from);
#if RAW_WINDOWS
    int r = count ? recvfrom(s, buf.data(), (int)count, 0, (sockaddr *)&from, &flen) : 0;
    if (r == SOCKET_ERROR) failNet("recvFrom", "recvfrom() failed");
#else
    ssize_t r = count ? recvfrom(s, buf.data(), (size_t)count, 0, (sockaddr *)&from, &flen) : 0;
    if (r < 0) failNet("recvFrom", "recvfrom() failed");
#endif
    char ipbuf[64];
    const char *host = inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
    PValue *map = p_map();
    p_index_set_string(map, "data", p_string_len(buf.data(), (int64_t)r));
    p_index_set_string(map, "host", p_string(host ? host : ""));
    p_index_set_string(map, "port", p_int((long long)ntohs(from.sin_port)));
    return map;
}

PValue *bi_close(PEnv *, int64_t n, PValue **a) {
    long long h;
    if (!rawi::intArg(a, n, 0, h))
        rawi::fail(P_ERR_TYPE, "raw.net.close: expects a socket handle");
    ensureNet();
    g_mutex.lock();
    auto it = g_socks.find(h);
    if (it == g_socks.end()) {
        g_mutex.unlock();
        failInvalid("close", h);
    }
    sock_t s = it->second;
    g_socks.erase(it);
    g_mutex.unlock();
#if RAW_WINDOWS
    closesocket(s);
#else
    close(s);
#endif
    return p_nil();
}

PValue *bi_setNonBlocking(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "setNonBlocking");
    PValue *v = n > 1 ? deref(a[1]) : nullptr;
    bool on = v && ((tagof(v) == V_BOOL && v->as.boolean) || (p_is_int(v) && p_as_int(v) != 0));
#if RAW_WINDOWS
    u_long mode = on ? 1 : 0;
    if (ioctlsocket(s, FIONBIO, &mode) != 0)
        failNet("setNonBlocking", "ioctlsocket() failed");
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) failNet("setNonBlocking", "fcntl() failed");
    int nf = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (fcntl(s, F_SETFL, nf) != 0) failNet("setNonBlocking", "fcntl() failed");
#endif
    return p_nil();
}

PValue *bi_setTimeout(PEnv *, int64_t n, PValue **a) {
    sock_t s = sockArg(a, n, 0, "setTimeout");
    double secs;
    if (!rawi::numArg(a, n, 1, secs) || secs < 0)
        rawi::fail(P_ERR_TYPE, "raw.net.setTimeout: expects (socket, seconds)");
#if RAW_WINDOWS
    DWORD ms = (DWORD)(secs * 1000.0);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = (time_t)secs;
    tv.tv_usec = (suseconds_t)((secs - (double)tv.tv_sec) * 1e6);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    return p_nil();
}

PValue *bi_resolve(PEnv *, int64_t n, PValue **a) {
    ensureNet();
    std::string host;
    needStr(a, n, 0, host, "raw.net.resolve: expects a hostname");
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
        failNet("resolve", "cannot resolve '" + host + "'");
    PValue *list = p_list();
    for (addrinfo *ai = res; ai; ai = ai->ai_next) {
        char buf[64];
        sockaddr_in *sin = (sockaddr_in *)ai->ai_addr;
        const char *ip = inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
        if (ip) p_list_add(list, p_string(ip));
    }
    freeaddrinfo(res);
    return list;
}

PValue *bi_poll(PEnv *, int64_t n, PValue **a) {
    ensureNet();
    double timeout = -1;
    PValue *readLst = n > 0 ? deref(a[0]) : nullptr;
    PValue *writeLst = n > 1 ? deref(a[1]) : nullptr;
    if (n > 2 && !rawi::numArg(a, n, 2, timeout))
        rawi::fail(P_ERR_TYPE, "raw.net.poll: expects (readList, writeList, timeoutSeconds)");
    int64_t nr = rawi::listLen(readLst);
    int64_t nw = rawi::listLen(writeLst);
    if (nr < 0 || nw < 0)
        rawi::fail(P_ERR_TYPE, "raw.net.poll: expects (readList, writeList, timeoutSeconds)");
    struct pollItem { long long handle; sock_t s; };
    std::vector<pollItem> reads, writes;
    for (int64_t i = 0; i < nr; i++) {
        long long h;
        if (!rawi::listIntArg(readLst, i, h))
            rawi::fail(P_ERR_TYPE, "raw.net.poll: read list must contain socket handles");
        reads.push_back(pollItem{h, findSock(h, "poll")});
    }
    for (int64_t i = 0; i < nw; i++) {
        long long h;
        if (!rawi::listIntArg(writeLst, i, h))
            rawi::fail(P_ERR_TYPE, "raw.net.poll: write list must contain socket handles");
        writes.push_back(pollItem{h, findSock(h, "poll")});
    }
    size_t total = reads.size() + writes.size();
    std::vector<struct pollfd> fds(total);
    size_t idx = 0;
    for (auto &it : reads) {
#if RAW_WINDOWS
        fds[idx].fd = it.s;
#else
        fds[idx].fd = (int)it.s;
#endif
        fds[idx].events = POLLIN;
        fds[idx].revents = 0;
        idx++;
    }
    for (auto &it : writes) {
#if RAW_WINDOWS
        fds[idx].fd = it.s;
#else
        fds[idx].fd = (int)it.s;
#endif
        fds[idx].events = POLLOUT;
        fds[idx].revents = 0;
        idx++;
    }
    int ms = timeout < 0 ? -1 : (int)(timeout * 1000.0);
#if RAW_WINDOWS
    int r = WSAPoll(fds.data(), (ULONG)fds.size(), ms);
    if (r == SOCKET_ERROR) failNet("poll", "WSAPoll() failed");
#else
    int r;
    do { r = poll(fds.data(), fds.size(), ms); } while (r < 0 && errno == EINTR);
    if (r < 0) failNet("poll", "poll() failed");
#endif
    PValue *readyRead = p_list();
    PValue *readyWrite = p_list();
    for (size_t i = 0; i < reads.size(); i++)
        if (fds[i].revents & (POLLIN | POLLERR | POLLHUP))
            p_list_add(readyRead, p_int(reads[i].handle));
    for (size_t i = 0; i < writes.size(); i++)
        if (fds[reads.size() + i].revents & (POLLOUT | POLLERR | POLLHUP))
            p_list_add(readyWrite, p_int(writes[i].handle));
    PValue *map = p_map();
    p_index_set_string(map, "read", readyRead);
    p_index_set_string(map, "write", readyWrite);
    return map;
}

} // namespace

void raw_net_define(PEnv *env) {
    ensureNet();
    PValue *net = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(net, name, p_function(fn, env, "", params, 0, 0));
    };
    def("tcpServer", bi_tcpServer, 1);
    def("tcpClient", bi_tcpClient, 2);
    def("accept", bi_accept, 1);
    def("udp", bi_udp, 0);
    def("bindUdp", bi_bindUdp, 2);
    def("localPort", bi_localPort, 1);
    def("localAddr", bi_localAddr, 1);
    def("send", bi_send, 2);
    def("sendAll", bi_sendAll, 2);
    def("recv", bi_recv, 2);
    def("recvAll", bi_recvAll, 2);
    def("sendTo", bi_sendTo, 4);
    def("recvFrom", bi_recvFrom, 2);
    def("close", bi_close, 1);
    def("setNonBlocking", bi_setNonBlocking, 2);
    def("setTimeout", bi_setTimeout, 2);
    def("resolve", bi_resolve, 1);
    def("poll", bi_poll, 3);
    p_env_define(env, "net", net);
}
