// http_lib implementation: see http_lib.h. HTTP/1.1 over raw TCP.
#include "http_lib.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sstream>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using Socket = SOCKET;
#define PISKRA_CLOSE_SOCKET closesocket
#define PISKRA_POLL WSAPoll
#define PISKRA_GETLASTERROR WSAGetLastError()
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
#define PISKRA_CLOSE_SOCKET ::close
#define PISKRA_POLL ::poll
#define PISKRA_GETLASTERROR errno
#endif

namespace piskra_http {

// Forward declarations (defined at the bottom of this translation unit).
std::string base64Encode(const std::string &in);
std::string buildUrl(const HttpRequest &r);
std::string resolveRedirect(const std::string &base, const std::string &loc);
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
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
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
    if (fd >= 0) {
        PISKRA_CLOSE_SOCKET(fd);
        fd = -1;
    }
    open = false;
}
Connection::~Connection() { close(); }


// ---- low-level IO (deadline driven) ----------------------------------------
bool waitWritable(Socket fd, int readTimeoutMs, const TimePoint &deadline, HttpErr &err, std::string &msg) {
    int to = std::min(readTimeoutMs, msLeft(deadline));
    if (to <= 0) { err = HttpErr::WriteFailed; msg = "write timeout"; return false; }
    pollfd pfd{fd, POLLOUT, 0};
    int pr = PISKRA_POLL(&pfd, 1, to);
    if (pr < 0) { err = HttpErr::WriteFailed; msg = "poll(write): " + lastErr(); return false; }
    if (pr == 0) { err = HttpErr::WriteFailed; msg = "write timeout"; return false; }
    return true;
}
bool waitReadable(Socket fd, int readTimeoutMs, const TimePoint &deadline, HttpErr &err, std::string &msg) {
    int to = std::min(readTimeoutMs, msLeft(deadline));
    if (to <= 0) { err = HttpErr::ReadTimeout; msg = "read timeout"; return false; }
    pollfd pfd{fd, POLLIN, 0};
    int pr = PISKRA_POLL(&pfd, 1, to);
    if (pr < 0) { err = HttpErr::ReadFailed; msg = "poll(read): " + lastErr(); return false; }
    if (pr == 0) { err = HttpErr::ReadTimeout; msg = "read timeout"; return false; }
    return true;
}

bool sendAll(Connection &c, const char *data, size_t len, int readTimeoutMs, const TimePoint &deadline,
             HttpErr &err, std::string &msg) {
    size_t sent = 0;
    while (sent < len) {
        if (!waitWritable(c.fd, readTimeoutMs, deadline, err, msg)) return false;
#ifdef _WIN32
        int n = ::send(c.fd, data + sent, (int)(len - sent), 0);
#else
        ssize_t n = ::send(c.fd, data + sent, len - sent, MSG_NOSIGNAL);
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
        sent += (size_t)n;
    }
    return true;
}

// Append up to one recv's worth of bytes; sets eof=true on clean close.
bool recvSome(Connection &c, std::string &buf, int readTimeoutMs, const TimePoint &deadline,
              HttpErr &err, std::string &msg, bool &eof) {
    eof = false;
    if (!waitReadable(c.fd, readTimeoutMs, deadline, err, msg)) return false;
    char tmp[65536];
#ifdef _WIN32
    int n = ::recv(c.fd, tmp, sizeof tmp, 0);
#else
    ssize_t n = ::recv(c.fd, tmp, sizeof tmp, 0);
#endif
    if (n < 0) {
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEINTR || e == WSAEWOULDBLOCK) return recvSome(c, buf, readTimeoutMs, deadline, err, msg, eof);
#else
        if (errno == EINTR || errno == EAGAIN) return recvSome(c, buf, readTimeoutMs, deadline, err, msg, eof);
#endif
        err = HttpErr::ReadFailed; msg = "recv: " + lastErr(); return false;
    }
    if (n == 0) { eof = true; return true; }
    buf.append(tmp, (size_t)n);
    return true;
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
bool parseChunked(const std::string &s, size_t bodyStart, std::string &body, size_t &consumed, HttpErr &err,
                  std::string &msg) {
    size_t pos = bodyStart;
    std::string out;
    for (;;) {
        size_t eol = s.find("\r\n", pos);
        if (eol == std::string::npos) {
            // try a lone \n (tolerant)
            eol = s.find("\n", pos);
            if (eol == std::string::npos) return false;  // need more
        }
        size_t lineEnd = (s[eol] == '\r' && eol + 1 < s.size() && s[eol + 1] == '\n') ? eol : eol;
        std::string sizeLine = trim(s.substr(pos, lineEnd - pos));
        // strip chunk extensions after ';'
        auto semi = sizeLine.find(';');
        if (semi != std::string::npos) sizeLine = sizeLine.substr(0, semi);
        if (sizeLine.empty()) return false;
        errno = 0;
        char *endp = nullptr;
        long long chunkSize = std::strtoll(sizeLine.c_str(), &endp, 16);
        if (endp == sizeLine.c_str() || chunkSize < 0) { err = HttpErr::ChunkedDecodeError; msg = "invalid chunk size"; return false; }
        size_t dataStart = (s[eol] == '\r' && eol + 1 < s.size() && s[eol + 1] == '\n') ? eol + 2 : eol + 1;
        if (chunkSize == 0) {
            // trailer headers may follow; we stop at the 0-chunk CRLF
            consumed = dataStart;
            body = out;
            return true;
        }
        size_t need = dataStart + (size_t)chunkSize + 2;  // data + trailing CRLF
        if (s.size() < need) return false;                // need more
        out.append(s, dataStart, (size_t)chunkSize);
        pos = need;  // skip CRLF after chunk data
    }
}

// Attempt to parse a complete response from `stream`. Fills out on success.
// Returns:
//   Complete  -> out populated, *leftover set to unused bytes
//   NeedMore  -> incomplete, caller should read more bytes
//   (err set) -> malformed
enum class ParseState { Complete, NeedMore, Error };
ParseState parseResponse(const std::string &stream, const HttpOptions &opts, HttpResponse &out, size_t &leftover,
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
    // status line
    size_t sol = stream.find("\r\n");
    if (sol == std::string::npos) sol = stream.find("\n");
    std::string statusLine = stream.substr(0, sol);
    // HTTP-version SP status-code SP reason
    size_t sp1 = statusLine.find(' ');
    size_t sp2 = statusLine.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) { err = HttpErr::MalformedStatusLine; msg = "bad status line"; return ParseState::Error; }
    out.protocol = statusLine.substr(0, sp1);
    std::string codeStr = statusLine.substr(sp1 + 1, sp2 - sp1 - 1);
    if (codeStr.empty()) { err = HttpErr::MalformedStatusLine; msg = "missing status code"; return ParseState::Error; }
    errno = 0; char *e = nullptr;
    long code = std::strtol(codeStr.c_str(), &e, 10);
    if (e == codeStr.c_str() || *e != '\0' || code < 100 || code > 599) { err = HttpErr::MalformedStatusLine; msg = "bad status code"; return ParseState::Error; }
    out.statusCode = (int)code;
    out.statusText = statusLine.substr(sp2 + 1);

    // headers (between status line end and hend)
    size_t hstart = (sol == std::string::npos) ? 0 : sol + (stream[sol] == '\r' ? 2 : 1);
    std::string headerBlock = stream.substr(hstart, hend - hstart);
    bool keepAlive = (out.protocol.find("1.1") != std::string::npos);  // default keep-alive for 1.1
    bool chunked = false;
    long long contentLength = -1;
    std::stringstream hs(headerBlock);
    std::string line;
    while (std::getline(hs, line)) {
        if (!line.empty() && (line.back() == '\r')) line.pop_back();
        if (line.empty()) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) { err = HttpErr::MalformedHeader; msg = "header without ':'"; return ParseState::Error; }
        std::string k = trim(line.substr(0, colon));
        std::string v = trim(line.substr(colon + 1));
        out.headers.push_back({k, v});
        std::string lk = lower(k);
        out.headerMap[lk] = v;
        out.headerValues[lk].push_back(v);
        if (lk == "transfer-encoding" && lower(v).find("chunked") != std::string::npos) chunked = true;
        else if (lk == "content-length") { errno = 0; char *ee = nullptr; contentLength = std::strtoll(v.c_str(), &ee, 10); }
        else if (lk == "connection") {
            std::string lv = lower(v);
            if (lv.find("close") != std::string::npos) keepAlive = false;
            else if (lv.find("keep-alive") != std::string::npos) keepAlive = true;
        }
    }
    out.keepAlive = keepAlive;
    out.chunked = chunked;

    size_t bodyStart = hend;
    if (chunked) {
        size_t consumed = 0;
        if (!parseChunked(stream, bodyStart, out.body, consumed, err, msg)) {
            if (err != HttpErr::None) return ParseState::Error;
            return ParseState::NeedMore;
        }
        leftover = consumed;
        return ParseState::Complete;
    }
    if (contentLength >= 0) {
        if ((long long)out.body.max_size() < contentLength || contentLength > opts.maxBodyBytes) { err = HttpErr::BodyOverflow; msg = "body exceeds limit"; return ParseState::Error; }
        if (stream.size() < bodyStart + (size_t)contentLength) return ParseState::NeedMore;
        out.body = stream.substr(bodyStart, (size_t)contentLength);
        out.contentLength = (size_t)contentLength;
        leftover = bodyStart + (size_t)contentLength;
        return ParseState::Complete;
    }
    // No length and not chunked: read until connection close (EOF).
    return ParseState::NeedMore;  // caller reads until EOF
}

// ---- request serialization --------------------------------------------------
std::string serializeRequest(const HttpRequest &req, const HttpOptions &opts, bool proxyAbsolute) {
    std::string target;
    if (proxyAbsolute) {
        target = req.scheme + "://" + req.host;
        if (!((req.scheme == "http" && req.port == 80) || (req.scheme == "https" && req.port == 443)))
            target += ":" + std::to_string(req.port);
        target += req.path;
    } else {
        target = req.path;
    }
    std::ostringstream out;
    out << req.method << " " << target << " HTTP/" << opts.httpVersion << "\r\n";
    // managed headers
    std::map<std::string, std::string> h = req.headers;
    std::string hostHeader = req.host;
    if (!((req.scheme == "http" && req.port == 80) || (req.scheme == "https" && req.port == 443)))
        hostHeader += ":" + std::to_string(req.port);
    h["host"] = hostHeader;
    h["user-agent"] = opts.userAgent;
    h["connection"] = opts.keepAlive ? "keep-alive" : "close";
    if (!req.body.empty()) h["content-length"] = std::to_string(req.body.size());
    if (!opts.bearer.empty()) h["authorization"] = "Bearer " + opts.bearer;
    else if (!opts.username.empty() || !opts.password.empty()) {
        std::string cred = opts.username + ":" + opts.password;
        std::string b64 = base64Encode(cred);
        h["authorization"] = "Basic " + b64;
    }
    for (const auto &kv : h)
        if (lower(kv.first) != "host" || h.count("host"))  // ensure single host
            out << kv.first << ": " << kv.second << "\r\n";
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
    size_t sp = url.find("://");
    if (sp == std::string::npos) return fail("URL must include a scheme (http:// or https://)");
    scheme = lower(url.substr(0, sp));
    if (scheme != "http" && scheme != "https") return fail("only http/https supported");
    std::string rest = url.substr(sp + 3);
    size_t authEnd = rest.find('/');
    std::string authority = (authEnd == std::string::npos) ? rest : rest.substr(0, authEnd);
    path = (authEnd == std::string::npos) ? "/" : rest.substr(authEnd);
    if (authority.empty()) return fail("URL has empty host");
    std::string h = authority;
    if (!h.empty() && h.back() == ']') { /* ipv6 literal end */ }
    size_t colon = h.rfind(':');
    bool isIpv6 = !h.empty() && h.front() == '[';
    if (!isIpv6 && colon != std::string::npos) {
        host = h.substr(0, colon);
        std::string ps = h.substr(colon + 1);
        if (ps.empty()) return fail("URL has empty port");
        errno = 0; char *e = nullptr; long p = std::strtol(ps.c_str(), &e, 10);
        if (e == ps.c_str() || *e != '\0' || p <= 0 || p > 65535) return fail("invalid port");
        port = (int)p;
    } else {
        host = h;
        port = (scheme == "https") ? 443 : 80;
    }
    if (host.empty()) return fail("URL has empty host");
    if (path.empty()) path = "/";
    return true;
}

std::shared_ptr<Connection> connect(const std::string &host, int port, const HttpOptions &opts, HttpErr &err,
                                   std::string &msg) {
#ifdef _WIN32
    static bool init = false;
    if (!init) { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); init = true; }
#endif
    if (port <= 0 || port > 65535) { err = HttpErr::InvalidArgument; msg = "invalid port"; return nullptr; }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        err = HttpErr::DnsFailure; msg = "getaddrinfo failed for " + host; return nullptr;
    }
    Socket fd = -1;
    std::string connectErr;
    for (addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        setNonBlocking(fd, true);
        int r = ::connect(fd, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (r == 0) { setNonBlocking(fd, false); break; }
        int e = PISKRA_GETLASTERROR;
#ifdef _WIN32
        if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS) {
#else
        if (e == EINPROGRESS || e == EAGAIN || e == EINTR) {
#endif
            pollfd pfd{fd, POLLOUT, 0};
            int to = opts.connectTimeoutMs;
            int pr = PISKRA_POLL(&pfd, 1, to);
            if (pr > 0) {
                int serr = 0; socklen_t sl = sizeof serr;
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&serr, &sl);
                if (serr == 0) { setNonBlocking(fd, false); break; }
                connectErr = "connect: " + std::string(strerror(serr));
            } else if (pr == 0) {
                connectErr = "connection timeout";
            } else {
                connectErr = "connect poll failed";
            }
        } else {
            connectErr = "connect: " + lastErr();
        }
        PISKRA_CLOSE_SOCKET(fd);
        fd = -1;
    }
    if (res) freeaddrinfo(res);
    if (fd < 0) {
        if (connectErr.empty()) connectErr = "could not connect to " + host;
        err = (connectErr.find("timeout") != std::string::npos) ? HttpErr::ConnectTimeout : HttpErr::ConnectFailed;
        msg = connectErr;
        return nullptr;
    }
    auto c = std::make_shared<Connection>();
    c->fd = fd; c->host = host; c->port = port; c->open = true;
    {
        std::lock_guard<std::mutex> l(pool().mtx);
        pool().live++;
    }
    err = HttpErr::None; msg.clear();
    return c;
}

HttpErr sendOn(Connection &conn, const HttpRequest &req, const HttpOptions &opts, HttpResponse &out,
               std::string &errMsg) {
    HttpErr err = HttpErr::None;
    TimePoint deadline = Clock::now() + std::chrono::milliseconds(opts.totalTimeoutMs);
    std::string wire = serializeRequest(req, opts, false);
    if (!sendAll(conn, wire.data(), wire.size(), opts.readTimeoutMs, deadline, err, errMsg)) return err;

    std::string stream = conn.readBuf;
    conn.readBuf.clear();
    bool eof = false;
    size_t leftover = 0;
    bool closeDelimited = false;  // body is everything to EOF (no length/chunked)
    for (;;) {
        ParseState st = parseResponse(stream, opts, out, leftover, err, errMsg);
        if (st == ParseState::Complete) { conn.readBuf = stream.substr(leftover); break; }
        if (st == ParseState::Error) { conn.close(); return err; }
        // NeedMore: figure out if this is a close-delimited body once headers exist.
        if (out.statusCode > 0 && !out.chunked && out.headerMap.count("content-length") == 0)
            closeDelimited = true;
        if (closeDelimited && eof) {
            size_t hend = findHeaderEnd(stream);
            if (hend == std::string::npos) { err = HttpErr::ClosedPrematurely; errMsg = "closed before headers"; conn.close(); return err; }
            out.body = stream.substr(hend);
            conn.readBuf.clear();
            if (!out.keepAlive) conn.close();
            break;
        }
        if (!recvSome(conn, stream, opts.readTimeoutMs, deadline, err, errMsg, eof)) { conn.close(); return err; }
        if (eof && !closeDelimited && out.statusCode == 0) {
            err = HttpErr::ClosedPrematurely; errMsg = "connection closed before response"; conn.close(); return err;
        }
    }
    if (!out.keepAlive && conn.fd >= 0) conn.close();
    return HttpErr::None;
}

HttpErr exchange(const HttpRequest &reqIn, const HttpOptions &opts, HttpResponse &out, std::string &errMsg) {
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
        }
    }
    if (!conn) {
        conn = connect(host, port, opts, err, errMsg);
        if (!conn) return err;
    }
    std::string currentHost = host; int currentPort = port;
    std::string currentPath = path;
    std::string currentMethod = reqIn.method;
    std::string body = reqIn.body;
    std::string currentUrl = buildUrl(reqIn);
    out.redirectCount = 0;
    for (;;) {
        HttpRequest r;
        r.method = currentMethod; r.scheme = "http"; r.host = currentHost; r.port = currentPort;
        r.path = currentPath; r.headers = reqIn.headers; r.body = body;
        TimePoint start = Clock::now();
        err = sendOn(*conn, r, opts, out, errMsg);
        if (err != HttpErr::None) { releaseOrClose(conn, opts); return err; }
        out.elapsedSec += std::chrono::duration<double>(Clock::now() - start).count();
        out.url = currentUrl;
        bool redirectStatus = out.statusCode == 301 || out.statusCode == 302 || out.statusCode == 303 ||
                             out.statusCode == 307 || out.statusCode == 308;
        if (!(opts.followRedirects && redirectStatus)) break;
        if (out.redirectCount >= opts.maxRedirects) { err = HttpErr::InvalidArgument; errMsg = "redirect limit exceeded"; releaseOrClose(conn, opts); return err; }
        auto loc = out.headerMap.find("location");
        if (loc == out.headerMap.end()) break;
        std::string next = resolveRedirect(currentUrl, loc->second);
        std::string ns, nh; int np; std::string npath;
        if (!parseUrl(next, ns, nh, np, npath, &errMsg)) { releaseOrClose(conn, opts); return HttpErr::InvalidUrl; }
        bool sameHost = (nh == currentHost && np == currentPort);
        if (!sameHost) { releaseOrClose(conn, opts); conn = connect(nh, np, opts, err, errMsg); if (!conn) return err; }
        currentHost = nh; currentPort = np; currentPath = npath; currentUrl = next;
        if ((out.statusCode == 303) || ((out.statusCode == 301 || out.statusCode == 302) && currentMethod == "POST")) {
            currentMethod = "GET"; body.clear();
        }
        out.redirectCount++;
    }
    releaseOrClose(conn, opts);
    return HttpErr::None;
}

// ---- helpers used above (kept in anonymous namespace via forward decls) ------
std::string buildUrl(const HttpRequest &r) {
    std::string u = r.scheme + "://" + r.host;
    if (!((r.scheme == "http" && r.port == 80) || (r.scheme == "https" && r.port == 443)))
        u += ":" + std::to_string(r.port);
    u += r.path;
    return u;
}
std::string resolveRedirect(const std::string &base, const std::string &loc) {
    if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) return loc;
    if (loc.rfind("//", 0) == 0) {
        size_t sc = base.find(':'); return base.substr(0, sc) + ":" + loc;
    }
    size_t scheme = base.find("://");
    std::string auth = base.substr(scheme + 3);
    size_t slash = auth.find('/');
    std::string origin = (slash == std::string::npos) ? auth : auth.substr(0, slash);
    if (!loc.empty() && loc[0] == '/') return base.substr(0, scheme + 3) + origin + loc;
    std::string basePath = (slash == std::string::npos) ? base : base.substr(0, scheme + 3 + slash + 1);
    size_t last = basePath.find_last_of('/');
    std::string dir = (last == std::string::npos) ? basePath : basePath.substr(0, last + 1);
    return dir + loc;
}
void releaseConnection(std::shared_ptr<Connection> &c, bool keepAlive) {
    if (!c) return;
    if (keepAlive && c->open && !c->closed) {
        std::lock_guard<std::mutex> l(pool().mtx);
        pool().idle[keyFor(c->host, c->port)].push_back(c);
    } else {
        c->close();
        std::lock_guard<std::mutex> l(pool().mtx);
        if (pool().live > 0) pool().live--;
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
    for (auto &kv : pool().idle) for (auto &c : kv.second) c->close();
    pool().idle.clear();
}

}  // namespace piskra_http
