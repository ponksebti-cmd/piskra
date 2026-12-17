// http_lib implementation: see http_lib.h. HTTP/1.1 over raw TCP.
#include "http_lib.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using Socket = SOCKET;
using PollFd = WSAPOLLFD;
#define PISKRA_CLOSE_SOCKET closesocket
#define PISKRA_POLL WSAPoll
#define PISKRA_GETLASTERROR WSAGetLastError()
#define PISKRA_EINTR WSAEINTR
#define PISKRA_INVALID_SOCKET INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using Socket = int;
using PollFd = pollfd;
#define PISKRA_CLOSE_SOCKET ::close
#define PISKRA_POLL ::poll
#define PISKRA_GETLASTERROR errno
#define PISKRA_EINTR EINTR
#define PISKRA_INVALID_SOCKET (-1)
#endif

namespace piskra_http {

// Forward declarations (defined at the bottom of this translation unit).
std::string base64Encode(const std::string &in);
std::string buildUrl(const HttpRequest &r);
void releaseOrClose(std::shared_ptr<Connection> &c, const HttpOptions &opts);

using Clock = std::chrono::steady_clock;
using TimePoint = std::chrono::time_point<Clock>;

int msLeft(const TimePoint &deadline) {
    auto d = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (d < 0) return 0;
    if (d > 2147483647) return 2147483647;
    return (int)d;
}

std::string lastErr() {
#ifdef _WIN32
    return "socket error " + std::to_string(PISKRA_GETLASTERROR);
#else
    return std::string(strerror(PISKRA_GETLASTERROR));
#endif
}

std::string lower(std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
    return s.substr(a, b - a);
}

bool headerToken(const std::string &s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || std::string("!#$%&'*+-.^_`|~").find((char)c) != std::string::npos) continue;
        return false;
    }
    return true;
}

bool parseDecimal(const std::string &s, size_t &out) {
    if (s.empty()) return false;
    size_t n = 0;
    for (unsigned char c : s) {
        if (c < '0' || c > '9' || n > (std::numeric_limits<size_t>::max() - (c - '0')) / 10) return false;
        n = n * 10 + (c - '0');
    }
    out = n;
    return true;
}

bool bodyless(int status, const std::string &method) {
    return method == "HEAD" || status == 204 || status == 304 || (status >= 100 && status < 200);
}

bool sensitiveHeader(const std::string &s) {
    return s == "authorization" || s == "proxy-authorization" || s == "cookie" || s == "cookie2";
}

std::string hostAuthority(const std::string &host) {
    return host.find(':') == std::string::npos ? host : "[" + host + "]";
}

// ---- connection pool -------------------------------------------------------
struct Pool {
    std::mutex mtx;
    std::map<std::string, std::vector<std::shared_ptr<Connection>>> idle;
    size_t live = 0;
};
Pool &pool() {
    static Pool p;
    return p;
}
std::string keyFor(const std::string &host, int port) { return host + ":" + std::to_string(port); }

// ---- socket lifecycle ------------------------------------------------------
bool setNonBlocking(Socket fd, bool on) {
#ifdef _WIN32
    u_long mode = on ? 1 : 0;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

void Connection::close() {
    if (fd != -1) {
        PISKRA_CLOSE_SOCKET((Socket)fd);
        fd = -1;
    }
    open = false;
    closed = true;
}
Connection::~Connection() { close(); }


// ---- low-level IO (deadline driven) ----------------------------------------
bool waitWritable(Socket fd, int readTimeoutMs, const TimePoint &deadline, HttpErr &err, std::string &msg) {
    int to = std::min(readTimeoutMs, msLeft(deadline));
    if (to <= 0) { err = HttpErr::WriteFailed; msg = "write timeout"; return false; }
    PollFd pfd{fd, POLLOUT, 0};
    int pr;
    do { pr = PISKRA_POLL(&pfd, 1, to); } while (pr < 0 && PISKRA_GETLASTERROR == PISKRA_EINTR);
    if (pr < 0) { err = HttpErr::WriteFailed; msg = "poll(write): " + lastErr(); return false; }
    if (pr == 0) { err = HttpErr::WriteFailed; msg = "write timeout"; return false; }
    return true;
}
bool waitReadable(Socket fd, int readTimeoutMs, const TimePoint &deadline, HttpErr &err, std::string &msg) {
    int to = std::min(readTimeoutMs, msLeft(deadline));
    if (to <= 0) { err = HttpErr::ReadTimeout; msg = "read timeout"; return false; }
    PollFd pfd{fd, POLLIN, 0};
    int pr;
    do { pr = PISKRA_POLL(&pfd, 1, to); } while (pr < 0 && PISKRA_GETLASTERROR == PISKRA_EINTR);
    if (pr < 0) { err = HttpErr::ReadFailed; msg = "poll(read): " + lastErr(); return false; }
    if (pr == 0) { err = HttpErr::ReadTimeout; msg = "read timeout"; return false; }
    return true;
}

bool sendAll(Connection &c, const char *data, size_t len, int readTimeoutMs, const TimePoint &deadline,
             HttpErr &err, std::string &msg) {
    size_t sent = 0;
    while (sent < len) {
        if (!waitWritable((Socket)c.fd, readTimeoutMs, deadline, err, msg)) return false;
#ifdef _WIN32
        int n = ::send((Socket)c.fd, data + sent, (int)std::min<size_t>(len - sent, INT_MAX), 0);
#else
        ssize_t n = ::send((Socket)c.fd, data + sent, len - sent, MSG_NOSIGNAL);
#endif
        if (n < 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e == WSAEINTR || e == WSAEWOULDBLOCK) continue;
#else
            if (errno == EINTR || errno == EAGAIN) continue;
#endif
            err = HttpErr::WriteFailed; msg = "send: " + lastErr(); return false;
        }
        if (n == 0) { err = HttpErr::WriteFailed; msg = "send returned zero"; return false; }
        sent += (size_t)n;
    }
    return true;
}

// Append up to one recv's worth of bytes; sets eof=true on clean close.
bool recvSome(Connection &c, std::string &buf, int readTimeoutMs, const TimePoint &deadline,
              HttpErr &err, std::string &msg, bool &eof) {
    eof = false;
    char tmp[65536];
    for (;;) {
        if (!waitReadable((Socket)c.fd, readTimeoutMs, deadline, err, msg)) return false;
#ifdef _WIN32
        int n = ::recv((Socket)c.fd, tmp, (int)sizeof tmp, 0);
#else
        ssize_t n = ::recv((Socket)c.fd, tmp, sizeof tmp, 0);
#endif
        if (n < 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e == WSAEINTR || e == WSAEWOULDBLOCK) continue;
#else
            if (errno == EINTR || errno == EAGAIN) continue;
#endif
            err = HttpErr::ReadFailed; msg = "recv: " + lastErr(); return false;
        }
        if (n == 0) { eof = true; return true; }
        buf.append(tmp, (size_t)n);
        return true;
    }
}

// ---- response parsing -------------------------------------------------------
// Locate the end of the header block. Returns offset just past the terminator,
// or std::string::npos if not yet present.
size_t findHeaderEnd(const std::string &s) {
    auto crlf = s.find("\r\n\r\n");
    if (crlf != std::string::npos) return crlf + 4;
    auto lf = s.find("\n\n");
    if (lf != std::string::npos) return lf + 2;
    return std::string::npos;
}

// Parse chunked body beginning at bodyStart in `s`. On success fills body and
// sets *consumed to the offset just past the terminating 0-chunk (leftover).
// Returns true when a complete chunked body is present in s.
bool parseChunked(const std::string &s, size_t bodyStart, std::string &body, size_t &consumed,
                  const HttpOptions &opts, HttpErr &err, std::string &msg) {
    size_t pos = bodyStart;
    std::string out;
    auto lineAt = [&](size_t start, size_t &end, size_t &next) {
        end = s.find('\n', start);
        if (end == std::string::npos) return false;
        next = end + 1;
        if (end > start && s[end-1] == '\r') --end;
        return true;
    };
    auto malformed = [&](const char *m) { err = HttpErr::ChunkedDecodeError; msg = m; return false; };
    for (;;) {
        size_t eol, dataStart;
        if (!lineAt(pos, eol, dataStart)) {
            if (s.size() - pos > (size_t)opts.maxHeaderBytes) return malformed("chunk size line exceeds limit");
            return false;
        }
        if (eol - pos > (size_t)opts.maxHeaderBytes) return malformed("chunk size line exceeds limit");
        std::string sizeLine = s.substr(pos, eol - pos);
        auto semi = sizeLine.find(';');
        if (semi != std::string::npos) sizeLine.resize(semi);
        if (sizeLine.empty()) return malformed("invalid chunk size");
        size_t chunkSize = 0;
        for (unsigned char c : sizeLine) {
            unsigned d = c >= '0' && c <= '9' ? c-'0' : c >= 'a' && c <= 'f' ? c-'a'+10 : c >= 'A' && c <= 'F' ? c-'A'+10 : 16;
            if (d == 16 || chunkSize > (std::numeric_limits<size_t>::max() - d) / 16) return malformed("invalid chunk size");
            chunkSize = chunkSize * 16 + d;
        }
        if (chunkSize == 0) {
            pos = dataStart;
            size_t trailerBytes = 0;
            for (;;) {
                if (!lineAt(pos, eol, dataStart)) {
                    if (s.size() - pos + trailerBytes > (size_t)opts.maxHeaderBytes) return malformed("trailers exceed limit");
                    return false;
                }
                size_t bytes = dataStart - pos;
                if (bytes > (size_t)opts.maxHeaderBytes - trailerBytes) return malformed("trailers exceed limit");
                trailerBytes += bytes;
                if (eol == pos) { consumed = dataStart; body = std::move(out); return true; }
                std::string line = s.substr(pos, eol - pos);
                size_t colon = line.find(':');
                if (colon == std::string::npos || !headerToken(line.substr(0, colon))) return malformed("invalid trailer header");
                for (unsigned char c : line) if (c < 32 && c != '\t') return malformed("invalid trailer header");
                pos = dataStart;
            }
        }
        if (out.size() > (size_t)opts.maxBodyBytes || chunkSize > (size_t)opts.maxBodyBytes - out.size()) { err = HttpErr::BodyOverflow; msg = "body exceeds limit"; return false; }
        if (s.size() - dataStart < chunkSize) return false;
        size_t tail = dataStart + chunkSize;
        if (s.size() == tail) return false;
        if (s[tail] == '\r') {
            if (s.size() == tail + 1) return false;
            if (s[tail+1] != '\n') return malformed("invalid chunk terminator");
            pos = tail + 2;
        } else if (s[tail] == '\n') pos = tail + 1;
        else return malformed("invalid chunk terminator");
        out.append(s, dataStart, chunkSize);
    }
}

// Attempt to parse a complete response from `stream`. Fills out on success.
// Returns:
//   Complete  -> out populated, *leftover set to unused bytes
//   NeedMore  -> incomplete, caller should read more bytes
//   (err set) -> malformed
enum class ParseState { Complete, NeedMore, Error };
ParseState parseResponse(const std::string &stream, const std::string &method, const HttpOptions &opts, HttpResponse &out, size_t &leftover,
                         HttpErr &err, std::string &msg) {
    // Reset parsed fields: this may be called repeatedly as bytes arrive.
    out.statusCode = 0; out.statusText.clear(); out.protocol = "HTTP/1.1";
    out.headers.clear(); out.headerMap.clear(); out.headerValues.clear();
    out.chunked = false; out.keepAlive = (out.protocol.find("1.1") != std::string::npos);
    out.contentLength = 0; out.body.clear();
    size_t hend = findHeaderEnd(stream);
    if (hend == std::string::npos) {
        if (stream.size() > (size_t)opts.maxHeaderBytes) { err = HttpErr::HeaderOverflow; msg = "headers exceed limit"; return ParseState::Error; }
        return ParseState::NeedMore;
    }
    if (hend > (size_t)opts.maxHeaderBytes) { err = HttpErr::HeaderOverflow; msg = "headers exceed limit"; return ParseState::Error; }
    size_t sol = stream.find('\n');
    if (sol == std::string::npos) return ParseState::NeedMore;
    size_t statusEnd = sol > 0 && stream[sol-1] == '\r' ? sol-1 : sol;
    std::string statusLine = stream.substr(0, statusEnd);
    size_t sp1 = statusLine.find(' ');
    size_t sp2 = statusLine.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) { err = HttpErr::MalformedStatusLine; msg = "bad status line"; return ParseState::Error; }
    out.protocol = statusLine.substr(0, sp1);
    if (out.protocol != "HTTP/1.0" && out.protocol != "HTTP/1.1") { err = HttpErr::MalformedStatusLine; msg = "bad HTTP version"; return ParseState::Error; }
    std::string codeStr = statusLine.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t code = 0;
    if (codeStr.size() != 3 || !parseDecimal(codeStr, code) || code < 100 || code > 599) { err = HttpErr::MalformedStatusLine; msg = "bad status code"; return ParseState::Error; }
    out.statusCode = (int)code;
    out.statusText = statusLine.substr(sp2 + 1);

    // headers (between status line end and hend)
    size_t hstart = sol + 1;
    std::string headerBlock = stream.substr(hstart, hend - hstart);
    bool keepAlive = (out.protocol == "HTTP/1.1");
    bool chunked = false, transferSeen = false, lengthSeen = false;
    size_t contentLength = 0;
    std::stringstream hs(headerBlock);
    std::string line;
    while (std::getline(hs, line)) {
        if (!line.empty() && (line.back() == '\r')) line.pop_back();
        if (line.empty()) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos || !headerToken(line.substr(0, colon))) { err = HttpErr::MalformedHeader; msg = "invalid header name or missing ':'"; return ParseState::Error; }
        std::string k = line.substr(0, colon);
        std::string v = trim(line.substr(colon + 1));
        for (unsigned char c : v) if ((c < 32 && c != '\t') || c == 127) { err = HttpErr::MalformedHeader; msg = "invalid header value"; return ParseState::Error; }
        out.headers.push_back({k, v});
        std::string lk = lower(k);
        out.headerMap[lk] = v;
        out.headerValues[lk].push_back(v);
        if (lk == "transfer-encoding") {
            if (transferSeen) { err = HttpErr::MalformedHeader; msg = "duplicate transfer-encoding"; return ParseState::Error; }
            transferSeen = true;
            if (lower(v) != "chunked") { err = HttpErr::MalformedHeader; msg = "unsupported transfer-encoding"; return ParseState::Error; }
            chunked = true;
        } else if (lk == "content-length") {
            size_t n = 0;
            if (!parseDecimal(v, n) || (lengthSeen && n != contentLength)) { err = HttpErr::MalformedHeader; msg = "invalid or conflicting content-length"; return ParseState::Error; }
            lengthSeen = true; contentLength = n;
        } else if (lk == "connection") {
            std::string lv = lower(v);
            size_t pos = 0;
            while (pos < lv.size()) {
                size_t comma = lv.find(',', pos); if (comma == std::string::npos) comma = lv.size();
                std::string token = trim(lv.substr(pos, comma - pos));
                if (token == "close") keepAlive = false;
                else if (token == "keep-alive") keepAlive = true;
                pos = comma + 1;
            }
        }
    }
    out.keepAlive = keepAlive;
    out.chunked = chunked;
    if (transferSeen && lengthSeen) { err = HttpErr::MalformedHeader; msg = "transfer-encoding and content-length conflict"; return ParseState::Error; }
    size_t bodyStart = hend;
    if (bodyless(out.statusCode, method)) {
        if (lengthSeen) out.contentLength = contentLength;
        leftover = bodyStart;
        return ParseState::Complete;
    }
    if (chunked) {
        size_t consumed = 0;
        if (!parseChunked(stream, bodyStart, out.body, consumed, opts, err, msg)) {
            if (err != HttpErr::None) return ParseState::Error;
            return ParseState::NeedMore;
        }
        leftover = consumed;
        return ParseState::Complete;
    }
    if (lengthSeen) {
        if (contentLength > (size_t)opts.maxBodyBytes) { err = HttpErr::BodyOverflow; msg = "body exceeds limit"; return ParseState::Error; }
        if (stream.size() - bodyStart < contentLength) return ParseState::NeedMore;
        out.body = stream.substr(bodyStart, contentLength);
        out.contentLength = contentLength;
        leftover = bodyStart + contentLength;
        return ParseState::Complete;
    }
    // No length and not chunked: read until connection close (EOF).
    if (stream.size() - bodyStart > (size_t)opts.maxBodyBytes) { err = HttpErr::BodyOverflow; msg = "body exceeds limit"; return ParseState::Error; }
    return ParseState::NeedMore;
}

// ---- request serialization --------------------------------------------------
std::string serializeRequest(const HttpRequest &req, const HttpOptions &opts, bool proxyAbsolute) {
    std::string target;
    if (proxyAbsolute) {
        target = req.scheme + "://" + hostAuthority(req.host);
        if (!((req.scheme == "http" && req.port == 80) || (req.scheme == "https" && req.port == 443)))
            target += ":" + std::to_string(req.port);
        target += req.path;
    } else {
        target = req.path;
    }
    std::ostringstream out;
    out << req.method << " " << target << " HTTP/" << opts.httpVersion << "\r\n";
    // managed headers
    std::map<std::string, std::string> h;
    for (const auto &kv : req.headers) h[lower(kv.first)] = kv.second;
    std::string hostHeader = hostAuthority(req.host);
    if (!((req.scheme == "http" && req.port == 80) || (req.scheme == "https" && req.port == 443)))
        hostHeader += ":" + std::to_string(req.port);
    h["host"] = hostHeader;
    if (!h.count("user-agent")) h["user-agent"] = opts.userAgent;
    if (!h.count("connection")) h["connection"] = opts.keepAlive ? "keep-alive" : "close";
    if (!req.body.empty()) h["content-length"] = std::to_string(req.body.size());
    if (!opts.bearer.empty()) h["authorization"] = "Bearer " + opts.bearer;
    else if (!opts.username.empty() || !opts.password.empty()) {
        std::string cred = opts.username + ":" + opts.password;
        std::string b64 = base64Encode(cred);
        h["authorization"] = "Basic " + b64;
    }
    for (const auto &kv : h) out << kv.first << ": " << kv.second << "\r\n";
    out << "\r\n";
    out << req.body;
    return out.str();
}

std::string base64Encode(const std::string &in) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o; o.reserve(((in.size() + 2) / 3) * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned char b0 = in[i], b1 = (i + 1 < in.size()) ? in[i + 1] : 0, b2 = (i + 2 < in.size()) ? in[i + 2] : 0;
        unsigned int n = (b0 << 16) | (b1 << 8) | b2;
        o.push_back(tbl[(n >> 18) & 63]); o.push_back(tbl[(n >> 12) & 63]);
        o.push_back((i + 1 < in.size()) ? tbl[(n >> 6) & 63] : '=');
        o.push_back((i + 2 < in.size()) ? tbl[n & 63] : '=');
    }
    return o;
}


const char *errString(HttpErr e) {
    switch (e) {
        case HttpErr::None: return "ok";
        case HttpErr::InvalidUrl: return "invalid URL";
        case HttpErr::DnsFailure: return "DNS resolution failed";
        case HttpErr::ConnectFailed: return "connection failed";
        case HttpErr::ConnectTimeout: return "connection timeout";
        case HttpErr::TlsUnsupported: return "https not supported by low-level client";
        case HttpErr::WriteFailed: return "write failed";
        case HttpErr::ReadFailed: return "read failed";
        case HttpErr::ReadTimeout: return "read timeout";
        case HttpErr::ClosedPrematurely: return "connection closed before full response";
        case HttpErr::StatusLineOverflow: return "status line too large";
        case HttpErr::HeaderOverflow: return "headers exceed limit";
        case HttpErr::BodyOverflow: return "body exceeds limit";
        case HttpErr::MalformedStatusLine: return "malformed status line";
        case HttpErr::MalformedHeader: return "malformed header";
        case HttpErr::ChunkedDecodeError: return "chunked decode error";
        case HttpErr::InvalidArgument: return "invalid argument";
        case HttpErr::PoolClosed: return "connection pool closed";
    }
    return "unknown error";
}

bool parseUrl(const std::string &url, std::string &scheme, std::string &host, int &port, std::string &path,
              std::string *error) {
    auto fail = [&](const char *m) { if (error) *error = m; return false; };
    for (unsigned char c : url) if (c <= 0x20 || c == 0x7f) return fail("URL contains whitespace or control characters");
    size_t sp = url.find("://");
    if (sp == std::string::npos) return fail("URL must include a scheme (http:// or https://)");
    scheme = lower(url.substr(0, sp));
    if (scheme != "http" && scheme != "https") return fail("only http/https supported");
    std::string rest = url.substr(sp + 3);
    size_t end = rest.find_first_of("/?#");
    std::string authority = end == std::string::npos ? rest : rest.substr(0, end);
    if (authority.empty() || authority.find('@') != std::string::npos) return fail("URL has empty host or unsupported userinfo");
    size_t hash = rest.find('#');
    if (hash != std::string::npos) rest.resize(hash);
    if (end == std::string::npos || end >= rest.size()) path = "/";
    else if (rest[end] == '?') path = "/" + rest.substr(end);
    else path = rest.substr(end);
    port = scheme == "https" ? 443 : 80;
    if (authority.front() == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos) return fail("invalid IPv6 host");
        host = authority.substr(1, close - 1);
        if (host.empty() || host.find(':') == std::string::npos) return fail("invalid IPv6 host");
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return fail("invalid port");
            size_t n = 0; std::string p = authority.substr(close + 2);
            if (!parseDecimal(p, n) || n == 0 || n > 65535) return fail("invalid port");
            port = (int)n;
        }
    } else {
        size_t colon = authority.find(':');
        if (colon != std::string::npos) {
            if (authority.find(':', colon + 1) != std::string::npos) return fail("invalid host (IPv6 must be bracketed)");
            host = authority.substr(0, colon);
            size_t n = 0; std::string p = authority.substr(colon + 1);
            if (!parseDecimal(p, n) || n == 0 || n > 65535) return fail("invalid port");
            port = (int)n;
        } else host = authority;
    }
    if (host.empty()) return fail("URL has empty host");
    host = lower(host);
    return true;
}

std::shared_ptr<Connection> connectUntil(const std::string &host, int port, const HttpOptions &opts, HttpErr &err,
                                         std::string &msg, const TimePoint &overall) {
#ifdef _WIN32
    static std::once_flag once; static int wsaStatus = 0;
    std::call_once(once, [] { WSADATA d; wsaStatus = WSAStartup(MAKEWORD(2, 2), &d); });
    if (wsaStatus != 0) { err = HttpErr::ConnectFailed; msg = "Winsock initialization failed"; return nullptr; }
#endif
    if (port <= 0 || port > 65535) { err = HttpErr::InvalidArgument; msg = "invalid port"; return nullptr; }
    if (msLeft(overall) <= 0) { err = HttpErr::ConnectTimeout; msg = "total timeout"; return nullptr; }
    TimePoint connectStart = Clock::now();
    TimePoint deadline = std::min(overall, connectStart + std::chrono::milliseconds(opts.connectTimeoutMs));
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo *res = nullptr;
    int dns = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
    if (msLeft(deadline) <= 0) { if (res) freeaddrinfo(res); err = HttpErr::ConnectTimeout; msg = "connection timeout"; return nullptr; }
    if (dns != 0 || !res) { if (res) freeaddrinfo(res); err = HttpErr::DnsFailure; msg = "getaddrinfo failed for " + host; return nullptr; }
    Socket fd = PISKRA_INVALID_SOCKET;
    std::string connectErr;
    for (addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (msLeft(deadline) <= 0) { connectErr = "connection timeout"; break; }
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == PISKRA_INVALID_SOCKET) continue;
        if (!setNonBlocking(fd, true)) { connectErr = "nonblocking socket: " + lastErr(); PISKRA_CLOSE_SOCKET(fd); fd = PISKRA_INVALID_SOCKET; continue; }
        int r = ::connect(fd, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (r == 0) break;
        int e = PISKRA_GETLASTERROR;
#ifdef _WIN32
        if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) {
#else
        if (e == EINPROGRESS || e == EAGAIN || e == EINTR) {
#endif
            PollFd pfd{fd, POLLOUT, 0};
            int to = msLeft(deadline);
            int pr; do { pr = PISKRA_POLL(&pfd, 1, to); } while (pr < 0 && PISKRA_GETLASTERROR == PISKRA_EINTR);
            if (pr > 0) {
                int serr = 0;
#ifdef _WIN32
                int sl = sizeof serr;
#else
                socklen_t sl = sizeof serr;
#endif
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&serr, &sl) != 0) { connectErr = "getsockopt: " + lastErr(); }
                else if (serr == 0) break;
                else connectErr = "connect: " + std::string(strerror(serr));
            } else if (pr == 0) {
                connectErr = "connection timeout";
            } else {
                connectErr = "connect poll failed";
            }
        } else {
            connectErr = "connect: " + lastErr();
        }
        PISKRA_CLOSE_SOCKET(fd);
        fd = PISKRA_INVALID_SOCKET;
    }
    if (res) freeaddrinfo(res);
    if (fd == PISKRA_INVALID_SOCKET) {
        if (connectErr.empty()) connectErr = "could not connect to " + host;
        err = (connectErr.find("timeout") != std::string::npos) ? HttpErr::ConnectTimeout : HttpErr::ConnectFailed;
        msg = connectErr;
        return nullptr;
    }
    auto c = std::make_shared<Connection>();
    c->fd = (std::intptr_t)fd; c->host = host; c->port = port; c->open = true; c->accounted = true;
    {
        std::lock_guard<std::mutex> l(pool().mtx);
        pool().live++;
    }
    err = HttpErr::None; msg.clear();
    return c;
}

std::shared_ptr<Connection> connect(const std::string &host, int port, const HttpOptions &opts, HttpErr &err, std::string &msg) {
    return connectUntil(host, port, opts, err, msg, Clock::now() + std::chrono::milliseconds(opts.totalTimeoutMs));
}

HttpErr sendOnUntil(Connection &conn, const HttpRequest &req, const HttpOptions &opts, HttpResponse &out,
                    std::string &errMsg, const TimePoint &deadline) {
    HttpErr err = HttpErr::None;
    std::string wire = serializeRequest(req, opts, false);
    if (!sendAll(conn, wire.data(), wire.size(), opts.readTimeoutMs, deadline, err, errMsg)) { conn.close(); return err; }
    std::string stream = conn.readBuf;
    conn.readBuf.clear();
    bool eof = false;
    size_t leftover = 0;
    for (;;) {
        ParseState st = parseResponse(stream, req.method, opts, out, leftover, err, errMsg);
        if (st == ParseState::Complete) {
            if (out.statusCode >= 100 && out.statusCode < 200 && out.statusCode != 101) {
                stream.erase(0, leftover);
                continue;
            }
            conn.readBuf = stream.substr(leftover);
            break;
        }
        if (st == ParseState::Error) { conn.close(); return err; }
        if (eof) {
            bool closeDelimited = out.statusCode > 0 && !out.chunked && out.headerMap.count("content-length") == 0 && !bodyless(out.statusCode, req.method);
            size_t hend = findHeaderEnd(stream);
            if (hend != std::string::npos && closeDelimited) {
                if (stream.size() - hend > (size_t)opts.maxBodyBytes) { err = HttpErr::BodyOverflow; errMsg = "body exceeds limit"; conn.close(); return err; }
                out.body = stream.substr(hend);
                conn.close();
                break;
            }
            err = HttpErr::ClosedPrematurely; errMsg = hend == std::string::npos ? "connection closed before headers" : "connection closed before full response"; conn.close(); return err;
        }
        if (!recvSome(conn, stream, opts.readTimeoutMs, deadline, err, errMsg, eof)) { conn.close(); return err; }
    }
    if (!out.keepAlive && conn.fd != -1) conn.close();
    return HttpErr::None;
}

HttpErr sendOn(Connection &conn, const HttpRequest &req, const HttpOptions &opts, HttpResponse &out, std::string &errMsg) {
    return sendOnUntil(conn, req, opts, out, errMsg, Clock::now() + std::chrono::milliseconds(opts.totalTimeoutMs));
}

HttpErr exchange(const HttpRequest &reqIn, const HttpOptions &opts, HttpResponse &out, std::string &errMsg) {
    const TimePoint deadline = Clock::now() + std::chrono::milliseconds(opts.totalTimeoutMs);
    if (reqIn.scheme == "https") { errMsg = errString(HttpErr::TlsUnsupported); return HttpErr::TlsUnsupported; }
    std::string scheme, host, path; int port;
    if (!parseUrl(buildUrl(reqIn), scheme, host, port, path, &errMsg)) return HttpErr::InvalidUrl;
    HttpErr err = HttpErr::None;
    std::shared_ptr<Connection> conn;
    if (opts.keepAlive) {
        std::lock_guard<std::mutex> l(pool().mtx);
        auto &v = pool().idle[keyFor(host, port)];
        while (!v.empty()) {
            auto c = v.back(); v.pop_back();
            if (c->open) { conn = c; break; }
            c->close(); if (c->accounted && pool().live > 0) pool().live--; c->accounted = false;
        }
    }
    if (!conn) { conn = connectUntil(host, port, opts, err, errMsg, deadline); if (!conn) return err; }
    std::string currentHost = host, currentPath = path, currentScheme = scheme;
    int currentPort = port;
    std::string currentMethod = reqIn.method, body = reqIn.body, currentUrl = buildUrl(reqIn);
    std::map<std::string, std::string> headers = reqIn.headers;
    HttpOptions currentOpts = opts;
    out.redirectCount = 0; out.elapsedSec = 0;
    for (;;) {
        if (msLeft(deadline) <= 0) { err = HttpErr::ReadTimeout; errMsg = "total timeout"; releaseOrClose(conn, opts); return err; }
        HttpRequest r;
        r.method = currentMethod; r.scheme = currentScheme; r.host = currentHost; r.port = currentPort;
        r.path = currentPath; r.headers = headers; r.body = body;
        TimePoint start = Clock::now();
        err = sendOnUntil(*conn, r, currentOpts, out, errMsg, deadline);
        if (err != HttpErr::None) { releaseOrClose(conn, opts); return err; }
        out.elapsedSec += std::chrono::duration<double>(Clock::now() - start).count();
        out.url = currentUrl;
        bool redirectStatus = out.statusCode == 301 || out.statusCode == 302 || out.statusCode == 303 || out.statusCode == 307 || out.statusCode == 308;
        if (!(opts.followRedirects && redirectStatus)) break;
        auto loc = out.headerMap.find("location");
        if (loc == out.headerMap.end()) break;
        if (out.redirectCount >= opts.maxRedirects) { err = HttpErr::InvalidArgument; errMsg = "redirect limit exceeded"; releaseOrClose(conn, opts); return err; }
        std::string next = resolveRedirect(currentUrl, loc->second);
        std::string ns, nh, npath; int np;
        if (!parseUrl(next, ns, nh, np, npath, &errMsg)) { releaseOrClose(conn, opts); return HttpErr::InvalidUrl; }
        if (ns != "http") {
            out.url = next; out.requestMethod = currentMethod; out.requestBody = body;
            if ((out.statusCode == 303 && currentMethod != "HEAD") || ((out.statusCode == 301 || out.statusCode == 302) && currentMethod == "POST")) {
                out.requestMethod = "GET"; out.requestBody.clear();
            }
            out.redirectCount++;
            err = HttpErr::TlsUnsupported; errMsg = errString(err); releaseOrClose(conn, opts); return err;
        }
        bool sameOrigin = nh == host && np == port && ns == scheme;
        if (!sameOrigin) {
            for (auto it = headers.begin(); it != headers.end();) {
                if (sensitiveHeader(lower(it->first))) it = headers.erase(it); else ++it;
            }
            currentOpts.bearer.clear(); currentOpts.username.clear(); currentOpts.password.clear();
        }
        bool sameConnection = nh == currentHost && np == currentPort && ns == currentScheme;
        if (!sameConnection || !conn->open) {
            releaseOrClose(conn, opts);
            conn = connectUntil(nh, np, currentOpts, err, errMsg, deadline);
            if (!conn) return err;
        }
        currentHost = nh; currentPort = np; currentPath = npath; currentUrl = next; currentScheme = ns;
        if ((out.statusCode == 303 && currentMethod != "HEAD") || ((out.statusCode == 301 || out.statusCode == 302) && currentMethod == "POST")) {
            currentMethod = "GET"; body.clear();
        }
        out.redirectCount++;
    }
    releaseOrClose(conn, opts);
    return HttpErr::None;
}

// ---- helpers used above (kept in anonymous namespace via forward decls) ------
std::string buildUrl(const HttpRequest &r) {
    std::string u = r.scheme + "://" + hostAuthority(r.host);
    if (!((r.scheme == "http" && r.port == 80) || (r.scheme == "https" && r.port == 443)))
        u += ":" + std::to_string(r.port);
    u += r.path;
    return u;
}
std::string resolveRedirect(const std::string &base, const std::string &loc) {
    if (loc.empty()) return base;
    std::string lowerLoc = lower(loc);
    if (lowerLoc.rfind("http://", 0) == 0 || lowerLoc.rfind("https://", 0) == 0) return loc;
    if (loc.rfind("//", 0) == 0) return base.substr(0, base.find(':')) + ":" + loc;
    size_t scheme = base.find("://");
    size_t authorityStart = scheme + 3, pathStart = base.find_first_of("/?#", authorityStart);
    std::string origin = base.substr(0, pathStart == std::string::npos ? base.size() : pathStart);
    if (loc[0] == '/') return origin + loc;
    std::string b = base.substr(0, base.find('#'));
    if (loc[0] == '?') return b.substr(0, b.find('?')) + loc;
    if (loc[0] == '#') return b + loc;
    size_t query = b.find('?');
    std::string directory = query == std::string::npos ? b : b.substr(0, query);
    size_t last = directory.find_last_of('/');
    if (last < authorityStart) return origin + "/" + loc;
    return directory.substr(0, last + 1) + loc;
}
void releaseConnection(std::shared_ptr<Connection> &c, bool keepAlive) {
    if (!c) return;
    if (keepAlive && c->open && !c->closed) {
        std::lock_guard<std::mutex> l(pool().mtx);
        pool().idle[keyFor(c->host, c->port)].push_back(c);
    } else {
        c->close();
        std::lock_guard<std::mutex> l(pool().mtx);
        if (c->accounted && pool().live > 0) pool().live--;
        c->accounted = false;
    }
    c = nullptr;
}

void releaseOrClose(std::shared_ptr<Connection> &c, const HttpOptions &opts) {
    releaseConnection(c, opts.keepAlive);
}

PoolStats poolStats() {
    PoolStats s;
    std::lock_guard<std::mutex> l(pool().mtx);
    for (auto &kv : pool().idle) {
        int n = 0;
        for (auto &c : kv.second) if (c->open) n++;
        if (n) { s.perHost[kv.first] = n; s.total += n; }
    }
    s.live = pool().live;
    return s;
}
void poolDrain() {
    std::lock_guard<std::mutex> l(pool().mtx);
    for (auto &kv : pool().idle) for (auto &c : kv.second) {
        c->close();
        if (c->accounted && pool().live > 0) pool().live--;
        c->accounted = false;
    }
    pool().idle.clear();
}

}  // namespace piskra_http
