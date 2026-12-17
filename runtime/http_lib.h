// http_lib: a low-level, dependency-free HTTP/1.1 client for Piskra.
//
// This is intentionally "close to the metal": it speaks HTTP/1.1 over a raw
// TCP socket (POSIX / Winsock), parses the wire format by hand, supports
// chunked and content-length transfer, keep-alive connection reuse via a
// process-wide pool, and follows redirects. It does NOT depend on libcurl and
// does NOT implement TLS — for https URLs the caller should fall back to the
// higher-level `requests` path (which uses libcurl). The point is to give the
// language a controllable, inspectable HTTP engine that the `requests` module
// (and future low-level networking work) can build on.
//
// Errors are reported through the HttpErr enum + an out-message string; the
// library never throws across the runtime boundary.
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace piskra_http {

enum class HttpErr {
    None = 0,
    InvalidUrl,
    DnsFailure,
    ConnectFailed,
    ConnectTimeout,
    TlsUnsupported,      // https requested but the low-level client is plaintext-only
    WriteFailed,
    ReadFailed,
    ReadTimeout,
    ClosedPrematurely,
    StatusLineOverflow,
    HeaderOverflow,
    BodyOverflow,
    MalformedStatusLine,
    MalformedHeader,
    ChunkedDecodeError,
    InvalidArgument,
    PoolClosed,
};

const char *errString(HttpErr e);

struct HttpHeader {
    std::string name;   // original (wire) case
    std::string value;
};

struct HttpRequest {
    std::string method = "GET";
    std::string scheme = "http";    // "http" only for the low-level client
    std::string host;               // authority host (no port)
    int port = 80;
    std::string path = "/";         // absolute path + query, must start with '/'
    std::map<std::string, std::string> headers; // keys stored lower-cased
    std::string body;
};

struct HttpResponse {
    std::string protocol = "HTTP/1.1";
    int statusCode = 0;
    std::string statusText;
    std::vector<HttpHeader> headers;                  // in wire order, original case
    std::map<std::string, std::string> headerMap;    // lower-cased -> last value
    std::map<std::string, std::vector<std::string>> headerValues; // lower-cased -> all values (one per occurrence)
    std::string body;
    bool chunked = false;
    bool keepAlive = true;
    size_t contentLength = 0;
    std::string url;          // effective url after redirects
    double connectSec = 0;    // time spent establishing the socket
    double elapsedSec = 0;    // total exchange time
    int redirectCount = 0;
    std::string requestMethod; // for a redirect requiring a TLS-capable caller
    std::string requestBody;
};

struct HttpOptions {
    int connectTimeoutMs = 10000;
    int readTimeoutMs = 30000;     // per network wait
    int totalTimeoutMs = 30000;    // whole exchange (incl. all redirects)
    int maxHeaderBytes = 65536;
    long long maxBodyBytes = 16LL * 1024 * 1024;
    bool followRedirects = true;
    int maxRedirects = 5;
    bool keepAlive = true;
    std::string httpVersion = "1.1";   // "1.0" or "1.1"
    std::string userAgent = "Piskra-httplib/1.0";
    std::string proxy;                 // "host:port" for a simple http proxy
    std::string username;              // basic auth
    std::string password;
    std::string bearer;                // bearer token (adds Authorization)
};

// Parse a URL. On success fills scheme/host/port/path (path always begins
// with '/', query preserved). Returns false and sets *error when malformed.
bool parseUrl(const std::string &url, std::string &scheme, std::string &host,
              int &port, std::string &path, std::string *error = nullptr);
std::string resolveRedirect(const std::string &base, const std::string &location);

// One full request/response exchange. Follows redirects per options. For an
// https URL it returns HttpErr::TlsUnsupported (the caller decides fallback).
HttpErr exchange(const HttpRequest &req, const HttpOptions &opts,
                 HttpResponse &out, std::string &errMsg);

// A persistent, manually-controlled connection. Created with connect(); reused
// across many request() calls while keep-alive holds. Owned by the runtime
// through a registry keyed by an id (see connectionId).
class Connection {
public:
    std::intptr_t fd = -1; // portable storage for POSIX int and Windows SOCKET
    std::string host;
    int port = 80;
    std::string readBuf;   // bytes read past the end of the last response
    bool open = false;
    bool closed = false;
    bool accounted = false;
    ~Connection();
    void close();
};

// Open a connection to host:port (IPv4/IPv6 via getaddrinfo). Returns nullptr
// on failure (err/errMsg set).
std::shared_ptr<Connection> connect(const std::string &host, int port,
                                    const HttpOptions &opts, HttpErr &err,
                                    std::string &errMsg);

// Send a request on an open connection and read exactly one response. The
// connection may be reused afterwards if keep-alive is in force.
HttpErr sendOn(Connection &conn, const HttpRequest &req, const HttpOptions &opts,
               HttpResponse &out, std::string &errMsg);

// Recycle a connection handed out by connect()/sendOn(): return it to the idle
// pool when keepAlive && open, otherwise close the socket. In either case the
// pool's live counter is kept accurate. Resets the shared_ptr to null.
void releaseConnection(std::shared_ptr<Connection> &c, bool keepAlive);

struct PoolStats {
    size_t total = 0;   // connections currently pooled (idle, reusable)
    size_t live = 0;    // all connections ever handed out that are still open
    std::map<std::string, int> perHost;  // "host:port" -> idle count
};

PoolStats poolStats();
// Drop all idle pooled connections (keeps live ones owned by callers).
void poolDrain();

}  // namespace piskra_http
