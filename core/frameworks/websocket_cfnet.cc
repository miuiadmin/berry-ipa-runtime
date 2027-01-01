// RFC 6455 Live WebSocket (NSURLSessionWebSocketMessage / NSURLSessionWebSocketTask) +
// CFNetwork Core C APIs (CFNetworkCopySystemProxySettings / CFHTTPMessage*)
#include "bir/objc.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {

// Mirror layouts of Foundation / Network objects for zero-copy Toll-Free Bridging.
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };

struct BirUrlObj {
    ObjcObject hdr;
    std::string raw;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path;
};

struct BirWsMessageObj {
    ObjcObject hdr;
    int64_t type = 0; // 0 = NSURLSessionWebSocketMessageTypeData, 1 = NSURLSessionWebSocketMessageTypeString
    std::string str_val;
    std::vector<uint8_t> data_val;
};

struct BirCFHTTPMessageObj {
    ObjcObject hdr;
    bool is_request = true;
    std::string method;
    std::string url_raw;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path;
    std::string http_version;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
};

namespace {

constexpr size_t kMaxWsHandshakeBytes      = 64u << 10;
constexpr size_t kMaxWsMessageBytes        = 16u << 20;
constexpr int    kSslCtrlSetTlsextHostname = 55;
constexpr long   kTlsextNametypeHostName   = 0;

ObjcClass* g_ws_msg_cls = nullptr;
ObjcClass* g_ws_task_cls = nullptr;

// CFNetwork exported constant CFStringRefs
BirStringObj g_http_ver_1_0_obj{{nullptr, 1000000, 1}, "HTTP/1.0"};
BirStringObj g_http_ver_1_1_obj{{nullptr, 1000000, 1}, "HTTP/1.1"};
BirStringObj g_proxy_http_enable_obj{{nullptr, 1000000, 1}, "HTTPEnable"};
BirStringObj g_proxy_http_host_obj{{nullptr, 1000000, 1}, "HTTPProxy"};
BirStringObj g_proxy_http_port_obj{{nullptr, 1000000, 1}, "HTTPPort"};
BirStringObj g_proxy_https_enable_obj{{nullptr, 1000000, 1}, "HTTPSEnable"};
BirStringObj g_proxy_https_host_obj{{nullptr, 1000000, 1}, "HTTPSProxy"};
BirStringObj g_proxy_https_port_obj{{nullptr, 1000000, 1}, "HTTPSPort"};

void* g_http_ver_1_0_ref       = &g_http_ver_1_0_obj;
void* g_http_ver_1_1_ref       = &g_http_ver_1_1_obj;
void* g_proxy_http_enable_ref  = &g_proxy_http_enable_obj;
void* g_proxy_http_host_ref    = &g_proxy_http_host_obj;
void* g_proxy_http_port_ref    = &g_proxy_http_port_obj;
void* g_proxy_https_enable_ref = &g_proxy_https_enable_obj;
void* g_proxy_https_host_ref   = &g_proxy_https_host_obj;
void* g_proxy_https_port_ref   = &g_proxy_https_port_obj;

// ---- ObjC / Foundation helpers ----
void* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? fn(name) : nullptr;
}

void ensure_cfnet_const_isa() {
    auto* str_cls = static_cast<ObjcClass*>(get_cls("NSString"));
    if (!str_cls) return;
    BirStringObj* objs[] = {
        &g_http_ver_1_0_obj,
        &g_http_ver_1_1_obj,
        &g_proxy_http_enable_obj,
        &g_proxy_http_host_obj,
        &g_proxy_http_port_obj,
        &g_proxy_https_enable_obj,
        &g_proxy_https_host_obj,
        &g_proxy_https_port_obj,
    };
    for (auto* o : objs) {
        if (!o->hdr.isa) o->hdr.isa = str_cls;
    }
}

void* make_nsstr(const std::string& s) {
    auto* cls = static_cast<ObjcClass*>(get_cls("NSString"));
    if (cls) {
        auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
        if (o) {
            o->text = s;
            return o;
        }
    }
    auto* o = new BirStringObj();
    o->hdr.isa = cls;
    o->hdr.refcount = 1;
    o->hdr.kind = 1;
    o->text = s;
    return o;
}

void* make_nsdata(const uint8_t* ptr, size_t len) {
    auto* cls = static_cast<ObjcClass*>(get_cls("NSData"));
    if (cls) {
        if (void* imp = bir_objc_lookup_imp(cls, "dataWithBytes:length:")) {
            return reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(imp)(
                cls, "dataWithBytes:length:", ptr, static_cast<uint64_t>(len));
        }
    }
    auto* d = new BirDataObj();
    d->hdr.isa = cls;
    d->hdr.refcount = 1;
    if (ptr && len > 0) {
        d->bytes.assign(ptr, ptr + len);
    }
    return d;
}

void* make_nsnumber_int(int32_t v) {
    auto* cls = static_cast<ObjcClass*>(get_cls("NSNumber"));
    if (cls) {
        if (void* imp = bir_objc_lookup_imp(cls, "numberWithInt:")) {
            return reinterpret_cast<void* (*)(void*, const char*, int32_t)>(imp)(
                cls, "numberWithInt:", v);
        }
    }
    auto* n = new BirNumberObj();
    n->hdr.isa = cls;
    n->hdr.refcount = 1;
    n->val = static_cast<double>(v);
    return n;
}

void* make_nserror(const char* domain, int64_t code) {
    void* err_cls = get_cls("NSError");
    if (!err_cls) return nullptr;
    auto make_imp = reinterpret_cast<void* (*)(void*, const char*, void*, int64_t, void*)>(
        bir_objc_lookup_imp(err_cls, "errorWithDomain:code:userInfo:"));
    if (!make_imp) return nullptr;
    return make_imp(err_cls,
                    "errorWithDomain:code:userInfo:",
                    make_nsstr(domain ? domain : "NSURLErrorDomain"),
                    code,
                    nullptr);
}

bool is_nsstring_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1) return true;
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSString" || c->name == "NSConstantString" || c->name == "NSMutableString") {
            return true;
        }
    }
    return false;
}

bool extract_nsdata_bytes(void* ns_data, std::vector<uint8_t>& out) {
    out.clear();
    if (!ns_data) return false;
    if (is_nsstring_obj(ns_data)) {
        const char* cs = nsstring_to_cstr(ns_data);
        if (cs && cs[0] != '\0') {
            size_t len = std::strlen(cs);
            out.assign(reinterpret_cast<const uint8_t*>(cs),
                       reinterpret_cast<const uint8_t*>(cs) + len);
        }
        return true;
    }
    auto bytes_imp = reinterpret_cast<const void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(ns_data, "bytes"));
    auto len_imp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
        bir_objc_lookup_imp(ns_data, "length"));
    if (bytes_imp && len_imp) {
        uint64_t len = len_imp(ns_data, "length");
        const auto* ptr = static_cast<const uint8_t*>(bytes_imp(ns_data, "bytes"));
        if (ptr && len > 0) {
            out.assign(ptr, ptr + static_cast<size_t>(len));
        }
        return true;
    }
    const auto* bd = static_cast<const BirDataObj*>(ns_data);
    out = bd->bytes;
    return true;
}

void* copy_apple_block(void* blk) {
    if (!blk) return nullptr;
    auto fn = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    return fn ? fn(blk) : blk;
}

void release_apple_block(void* blk) {
    if (!blk) return;
    auto fn = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
    if (fn) fn(blk);
}

void invoke_err_block(void* blk, void* err) {
    if (!blk) return;
    struct RawBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*);
    };
    auto* b = static_cast<RawBlock*>(blk);
    if (b->invoke) b->invoke(b, err);
}

void invoke_msg_block(void* blk, void* msg, void* err) {
    if (!blk) return;
    struct RawBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*, void*);
    };
    auto* b = static_cast<RawBlock*>(blk);
    if (b->invoke) b->invoke(b, msg, err);
}

// ---- String & URL utilities ----
std::string ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch + ('a' - 'A')));
        else out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::string trim_ows(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

struct ParsedUrl {
    std::string raw;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
};

ParsedUrl parse_url_string(const std::string& raw) {
    ParsedUrl u;
    u.raw = raw;
    if (raw.empty()) {
        u.path = "/";
        return u;
    }

    size_t sp = raw.find("://");
    if (sp == std::string::npos) {
        // Relative URL path
        size_t frag = raw.find('#');
        std::string p = (frag == std::string::npos) ? raw : raw.substr(0, frag);
        if (p.empty()) p = "/";
        else if (p[0] != '/') p = "/" + p;
        u.path = std::move(p);
        return u;
    }

    u.scheme = raw.substr(0, sp);
    const std::string scheme_lo = ascii_lower(u.scheme);
    u.port = (scheme_lo == "wss" || scheme_lo == "https") ? 443 : 80;

    size_t host_start = sp + 3;
    size_t path_delim = raw.find_first_of("/?#", host_start);
    std::string authority = (path_delim == std::string::npos)
                                ? raw.substr(host_start)
                                : raw.substr(host_start, path_delim - host_start);

    // Strip optional userinfo@ from authority
    size_t at_pos = authority.rfind('@');
    if (at_pos != std::string::npos) {
        authority = authority.substr(at_pos + 1);
    }

    if (path_delim == std::string::npos || raw[path_delim] == '#') {
        u.path = "/";
    } else {
        size_t frag = raw.find('#', path_delim);
        std::string p = (frag == std::string::npos)
                            ? raw.substr(path_delim)
                            : raw.substr(path_delim, frag - path_delim);
        if (p.empty()) u.path = "/";
        else if (p[0] == '?') u.path = "/" + p;
        else u.path = std::move(p);
    }

    if (!authority.empty() && authority[0] == '[') {
        size_t rb = authority.find(']');
        if (rb != std::string::npos) {
            u.host = authority.substr(1, rb - 1);
            if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
                int pval = std::atoi(authority.substr(rb + 2).c_str());
                if (pval > 0 && pval <= 65535) u.port = static_cast<uint16_t>(pval);
            }
        } else {
            u.host = authority;
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            u.host = authority.substr(0, colon);
            int pval = std::atoi(authority.substr(colon + 1).c_str());
            if (pval > 0 && pval <= 65535) u.port = static_cast<uint16_t>(pval);
        } else {
            u.host = authority;
        }
    }

    return u;
}

std::string url_obj_to_string(const void* url_obj) {
    if (!url_obj) return "";
    if (is_nsstring_obj(url_obj)) {
        return nsstring_to_cstr(url_obj);
    }
    void* mut = const_cast<void*>(url_obj);
    if (void* imp = bir_objc_lookup_imp(mut, "absoluteString")) {
        void* ns = reinterpret_cast<void* (*)(void*, const char*)>(imp)(mut, "absoluteString");
        if (ns) return nsstring_to_cstr(ns);
    }
    return static_cast<const BirUrlObj*>(url_obj)->raw;
}

bool is_ip_literal(const std::string& host) {
    in_addr v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) return true;
    in6_addr v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) return true;
    return false;
}

bool is_ipv6_literal(const std::string& host) {
    in6_addr v6{};
    return inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

// ---- CSPRNG + Base64 for RFC 6455 Sec-WebSocket-Key & Masking Key ----
std::atomic<uint64_t> g_prng_nonce{0x9E3779B97F4A7C15ull};

void fill_random_bytes(uint8_t* out, size_t n) {
    if (!out || n == 0) return;
    size_t got = 0;
    int rfd = open("/dev/urandom", O_RDONLY);
    if (rfd >= 0) {
        while (got < n) {
            ssize_t r = read(rfd, out + got, n - got);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            got += static_cast<size_t>(r);
        }
        close(rfd);
    }
    if (got < n) {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t x = static_cast<uint64_t>(ts.tv_nsec) ^
                     (static_cast<uint64_t>(ts.tv_sec) << 21) ^
                     static_cast<uint64_t>(getpid()) ^
                     g_prng_nonce.fetch_add(0x9E3779B97F4A7C15ull, std::memory_order_relaxed);
        if (x == 0) x = 0x2545F4914F6CDD1Dull;
        while (got < n) {
            x ^= x >> 12;
            x ^= x << 25;
            x ^= x >> 27;
            uint64_t v = x * 0x2545F4914F6CDD1Dull;
            for (int shift = 0; shift < 64 && got < n; shift += 8) {
                out[got++] = static_cast<uint8_t>((v >> shift) & 0xFFu);
            }
        }
    }
}

std::string base64_encode(const uint8_t* data, size_t len) {
    static constexpr char kTab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    size_t i = 0;
    while (i + 3u <= len) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTab[(v >> 18) & 0x3Fu]);
        out.push_back(kTab[(v >> 12) & 0x3Fu]);
        out.push_back(kTab[(v >> 6) & 0x3Fu]);
        out.push_back(kTab[v & 0x3Fu]);
        i += 3u;
    }
    size_t rem = len - i;
    if (rem == 1u) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kTab[(v >> 18) & 0x3Fu]);
        out.push_back(kTab[(v >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kTab[(v >> 18) & 0x3Fu]);
        out.push_back(kTab[(v >> 12) & 0x3Fu]);
        out.push_back(kTab[(v >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

// ---- Optional Dynamic OpenSSL Bridge (enables wss:// without compile-time headers) ----
template <typename Fn>
bool load_ssl_sym(void* handle, const char* name, Fn& out) {
    void* sym = dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}

struct DynamicOpenSsl {
    void* handle = nullptr;
    bool loaded = false;

    const void* (*TLS_client_method)() = nullptr;
    void* (*SSL_CTX_new)(const void*) = nullptr;
    void  (*SSL_CTX_free)(void*) = nullptr;
    void* (*SSL_new)(void*) = nullptr;
    void  (*SSL_free)(void*) = nullptr;
    int   (*SSL_set_fd)(void*, int) = nullptr;
    long  (*SSL_ctrl)(void*, int, long, void*) = nullptr;
    int   (*SSL_connect)(void*) = nullptr;
    int   (*SSL_write)(void*, const void*, int) = nullptr;
    int   (*SSL_read)(void*, void*, int) = nullptr;
    int   (*SSL_shutdown)(void*) = nullptr;
};

DynamicOpenSsl g_ws_openssl;
std::once_flag g_ws_openssl_once;

void init_ws_openssl() {
    static const char* const kCandidates[] = {
        "libssl.so",
        "libssl.so.3",
        "libssl.so.1.1",
        "libssl.3.dylib",
        "libssl.1.1.dylib",
        "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib",
        "/usr/local/opt/openssl@3/lib/libssl.3.dylib",
    };

    for (const char* lib : kCandidates) {
        void* h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
        if (!h) continue;

        DynamicOpenSsl api{};
        api.handle = h;
        bool ok = true;
        ok &= load_ssl_sym(h, "TLS_client_method", api.TLS_client_method);
        ok &= load_ssl_sym(h, "SSL_CTX_new", api.SSL_CTX_new);
        ok &= load_ssl_sym(h, "SSL_CTX_free", api.SSL_CTX_free);
        ok &= load_ssl_sym(h, "SSL_new", api.SSL_new);
        ok &= load_ssl_sym(h, "SSL_free", api.SSL_free);
        ok &= load_ssl_sym(h, "SSL_set_fd", api.SSL_set_fd);
        ok &= load_ssl_sym(h, "SSL_ctrl", api.SSL_ctrl);
        ok &= load_ssl_sym(h, "SSL_connect", api.SSL_connect);
        ok &= load_ssl_sym(h, "SSL_write", api.SSL_write);
        ok &= load_ssl_sym(h, "SSL_read", api.SSL_read);
        if (!ok) {
            dlclose(h);
            continue;
        }
        (void)load_ssl_sym(h, "SSL_shutdown", api.SSL_shutdown);
        api.loaded = true;
        g_ws_openssl = api;
        return;
    }
    g_ws_openssl.loaded = false;
}

const DynamicOpenSsl& get_ws_openssl() {
    std::call_once(g_ws_openssl_once, init_ws_openssl);
    return g_ws_openssl;
}

bool ws_send_all(int fd, void* ssl, const DynamicOpenSsl* tls, const uint8_t* data, size_t len) {
    size_t sent = 0;
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    while (sent < len) {
        size_t rem = len - sent;
        if (ssl && tls) {
            int chunk = static_cast<int>(std::min<size_t>(rem, 16384u));
            int n = tls->SSL_write(ssl, data + sent, chunk);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        } else {
            ssize_t n = send(fd, data + sent, rem, kSendFlags);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            sent += static_cast<size_t>(n);
        }
    }
    return true;
}

ssize_t ws_recv_some(int fd, void* ssl, const DynamicOpenSsl* tls, uint8_t* buf, size_t cap) {
    if (ssl && tls) {
        int n = tls->SSL_read(ssl, buf, static_cast<int>(std::min<size_t>(cap, 16384u)));
        return static_cast<ssize_t>(n);
    }
    while (true) {
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

// ---- RFC 6455 Framing ----
std::vector<uint8_t> build_rfc6455_client_frame(uint8_t opcode,
                                                const uint8_t* payload,
                                                size_t len,
                                                bool fin = true) {
    std::vector<uint8_t> frame;
    frame.reserve(14u + len);

    const uint8_t b0 = static_cast<uint8_t>((fin ? 0x80u : 0x00u) | (opcode & 0x0Fu));
    frame.push_back(b0);

    if (len <= 125u) {
        frame.push_back(static_cast<uint8_t>(0x80u | len));
    } else if (len <= 65535u) {
        frame.push_back(static_cast<uint8_t>(0x80u | 126u));
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
        frame.push_back(static_cast<uint8_t>(len & 0xFFu));
    } else {
        frame.push_back(static_cast<uint8_t>(0x80u | 127u));
        uint64_t len64 = static_cast<uint64_t>(len);
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<uint8_t>((len64 >> shift) & 0xFFu));
        }
    }

    uint8_t mask[4]{};
    fill_random_bytes(mask, sizeof(mask));
    frame.insert(frame.end(), mask, mask + 4);

    if (payload && len > 0) {
        size_t start = frame.size();
        frame.resize(start + len);
        for (size_t i = 0; i < len; ++i) {
            frame[start + i] = static_cast<uint8_t>(payload[i] ^ mask[i & 3u]);
        }
    }
    return frame;
}

bool find_http_header_end(const uint8_t* data, size_t len, size_t& hdr_end, size_t& delim_len) {
    for (size_t i = 0; i + 3 < len; ++i) {
        if (data[i] == '\r' && data[i + 1] == '\n' &&
            data[i + 2] == '\r' && data[i + 3] == '\n') {
            hdr_end = i;
            delim_len = 4;
            return true;
        }
    }
    for (size_t i = 0; i + 1 < len; ++i) {
        if (data[i] == '\n' && data[i + 1] == '\n') {
            hdr_end = i;
            delim_len = 2;
            return true;
        }
    }
    return false;
}

int parse_http_status_code(const uint8_t* data, size_t hdr_end) {
    if (hdr_end < 12) return 0;
    if (std::memcmp(data, "HTTP/", 5) != 0) return 0;
    size_t sp = 5;
    while (sp < hdr_end && data[sp] != ' ' && data[sp] != '\r' && data[sp] != '\n') ++sp;
    while (sp < hdr_end && data[sp] == ' ') ++sp;
    if (sp + 3 > hdr_end) return 0;
    if (data[sp] < '0' || data[sp] > '9' ||
        data[sp + 1] < '0' || data[sp + 1] > '9' ||
        data[sp + 2] < '0' || data[sp + 2] > '9') {
        return 0;
    }
    return (data[sp] - '0') * 100 + (data[sp + 1] - '0') * 10 + (data[sp + 2] - '0');
}

// ---- Refcounted WebSocket Connection State ----
enum class WsConnPhase : int {
    Suspended  = 0,
    Connecting = 1,
    Open       = 2,
    Closed     = 3,
    Cancelled  = 4,
    Failed     = 5,
};

struct WsConnState {
    std::atomic<int> refs{1};

    ParsedUrl url;
    std::vector<std::string> protocols;

    std::mutex mu;
    std::condition_variable cv;
    WsConnPhase phase = WsConnPhase::Suspended;
    int64_t err_code = -1004;

    int fd = -1;
    void* ssl_ctx = nullptr;
    void* ssl = nullptr;
    const DynamicOpenSsl* tls = nullptr;

    // Active I/O counter so close() never races an in-flight recv/send.
    int active_io = 0;
    bool close_sent = false;
    int64_t close_code = 0;
    std::vector<uint8_t> close_reason;

    // FIFO ordering for full-duplex send & receive operations
    uint64_t next_send_seq = 0;
    uint64_t cur_send_seq  = 0;
    uint64_t next_recv_seq = 0;
    uint64_t cur_recv_seq  = 0;

    // Separate write mutex so Pong replies and sendMessage never interleave bytes
    std::mutex write_mu;

    // Receive buffer preserving any bytes coalesced after HTTP 101 \r\n\r\n
    std::vector<uint8_t> rx_buf;
    size_t rx_off = 0;
};

WsConnState* retain_ws_state(WsConnState* st) {
    if (st) st->refs.fetch_add(1, std::memory_order_relaxed);
    return st;
}

void destroy_transport_locked(WsConnState* st) {
    if (!st) return;
    if (st->ssl && st->tls) {
        if (st->tls->SSL_shutdown) (void)st->tls->SSL_shutdown(st->ssl);
        st->tls->SSL_free(st->ssl);
        st->ssl = nullptr;
    }
    if (st->ssl_ctx && st->tls) {
        st->tls->SSL_CTX_free(st->ssl_ctx);
        st->ssl_ctx = nullptr;
    }
    if (st->fd >= 0) {
        close(st->fd);
        st->fd = -1;
    }
    st->tls = nullptr;
}

void release_ws_state(WsConnState* st) {
    if (!st) return;
    if (st->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        destroy_transport_locked(st);
        delete st;
    }
}

struct BirWsTaskObj {
    ObjcObject hdr;
    WsConnState* state = nullptr;
};

// Reads exactly n bytes from st->rx_buf + underlying socket/SSL.
// Caller must have incremented st->active_io and hold exclusive receive turn.
bool ws_read_exact(WsConnState* st,
                   int fd,
                   void* ssl,
                   const DynamicOpenSsl* tls,
                   uint8_t* dst,
                   size_t n) {
    size_t copied = 0;
    while (copied < n) {
        if (st->rx_off < st->rx_buf.size()) {
            size_t avail = st->rx_buf.size() - st->rx_off;
            size_t take = std::min<size_t>(avail, n - copied);
            std::memcpy(dst + copied, st->rx_buf.data() + st->rx_off, take);
            st->rx_off += take;
            copied += take;
            if (st->rx_off == st->rx_buf.size()) {
                st->rx_buf.clear();
                st->rx_off = 0;
            }
            continue;
        }
        uint8_t tmp[4096];
        size_t want = std::min<size_t>(sizeof(tmp), n - copied);
        ssize_t r = ws_recv_some(fd, ssl, tls, tmp, want);
        if (r <= 0) return false;
        std::memcpy(dst + copied, tmp, static_cast<size_t>(r));
        copied += static_cast<size_t>(r);
    }
    return true;
}

bool ws_send_frame_locked_write(WsConnState* st,
                                int fd,
                                void* ssl,
                                const DynamicOpenSsl* tls,
                                uint8_t opcode,
                                const uint8_t* payload,
                                size_t len) {
    std::vector<uint8_t> frame = build_rfc6455_client_frame(opcode, payload, len, true);
    std::lock_guard<std::mutex> wlk(st->write_mu);
    return ws_send_all(fd, ssl, tls, frame.data(), frame.size());
}

// ---- NSURLSessionWebSocketMessage IMPs ----
void* imp_WsMsg_alloc(void* cls, const char*) {
    auto* m = new BirWsMessageObj();
    m->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_ws_msg_cls;
    m->hdr.refcount = 1;
    return m;
}

void* imp_WsMsg_initWithString(void* self, const char*, void* ns_str) {
    if (!self) return nullptr;
    auto* m = static_cast<BirWsMessageObj*>(self);
    m->type = 1;
    m->str_val = ns_str ? nsstring_to_cstr(ns_str) : "";
    m->data_val.clear();
    return m;
}

void* imp_WsMsg_initWithData(void* self, const char*, void* ns_data) {
    if (!self) return nullptr;
    auto* m = static_cast<BirWsMessageObj*>(self);
    m->type = 0;
    m->str_val.clear();
    (void)extract_nsdata_bytes(ns_data, m->data_val);
    return m;
}

int64_t imp_WsMsg_type(void* self, const char*) {
    return self ? static_cast<BirWsMessageObj*>(self)->type : 0;
}

void* imp_WsMsg_string(void* self, const char*) {
    if (!self) return nullptr;
    const auto* m = static_cast<const BirWsMessageObj*>(self);
    if (m->type != 1) return nullptr;
    return make_nsstr(m->str_val);
}

void* imp_WsMsg_data(void* self, const char*) {
    if (!self) return nullptr;
    const auto* m = static_cast<const BirWsMessageObj*>(self);
    if (m->type != 0) return nullptr;
    return make_nsdata(m->data_val.data(), m->data_val.size());
}

BirWsMessageObj* make_ws_text_message(const std::string& text) {
    auto* m = new BirWsMessageObj();
    m->hdr.isa = g_ws_msg_cls;
    m->hdr.refcount = 1;
    m->type = 1;
    m->str_val = text;
    return m;
}

BirWsMessageObj* make_ws_data_message(std::vector<uint8_t>&& bytes) {
    auto* m = new BirWsMessageObj();
    m->hdr.isa = g_ws_msg_cls;
    m->hdr.refcount = 1;
    m->type = 0;
    m->data_val = std::move(bytes);
    return m;
}

// ---- NSURLSessionWebSocketTask Workers ----
void* ws_handshake_worker(void* arg) {
    auto* st = static_cast<WsConnState*>(arg);

    int fd = -1;
    void* ssl_ctx = nullptr;
    void* ssl = nullptr;
    const DynamicOpenSsl* tls = nullptr;
    int64_t fail_code = -1004;
    bool handshake_ok = false;

    const std::string scheme_lo = ascii_lower(st->url.scheme);
    const bool is_wss = (scheme_lo == "wss" || scheme_lo == "https");

    bool tls_ready = true;
    if (is_wss) {
        tls = &get_ws_openssl();
        if (!tls->loaded) {
            tls_ready = false;
            fail_code = -1200;
        }
    }

    if (tls_ready && !st->url.host.empty()) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;

        char port_str[16];
        std::snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned>(st->url.port));

        if (getaddrinfo(st->url.host.c_str(), port_str, &hints, &res) == 0 && res) {
            for (addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
                int cand = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
                if (cand < 0) continue;
#ifdef SO_NOSIGPIPE
                int nosig = 1;
                (void)setsockopt(cand, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
                timeval tv{};
                tv.tv_sec = 20;
                tv.tv_usec = 0;
                (void)setsockopt(cand, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                (void)setsockopt(cand, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

                if (connect(cand, rp->ai_addr, rp->ai_addrlen) == 0) {
                    fd = cand;
                    break;
                }
                close(cand);
            }
            freeaddrinfo(res);
            if (fd < 0) fail_code = -1004;
        } else {
            fail_code = -1003;
        }
    } else if (tls_ready) {
        fail_code = -1000;
    }

    if (fd >= 0 && is_wss) {
        const void* method = tls->TLS_client_method();
        ssl_ctx = method ? tls->SSL_CTX_new(method) : nullptr;
        ssl = ssl_ctx ? tls->SSL_new(ssl_ctx) : nullptr;
        bool ssl_ok = false;
        if (ssl && tls->SSL_set_fd(ssl, fd) == 1) {
            if (!is_ip_literal(st->url.host)) {
                (void)tls->SSL_ctrl(ssl,
                                    kSslCtrlSetTlsextHostname,
                                    kTlsextNametypeHostName,
                                    const_cast<char*>(st->url.host.c_str()));
            }
            if (tls->SSL_connect(ssl) == 1) {
                ssl_ok = true;
            }
        }
        if (!ssl_ok) {
            if (ssl) {
                tls->SSL_free(ssl);
                ssl = nullptr;
            }
            if (ssl_ctx) {
                tls->SSL_CTX_free(ssl_ctx);
                ssl_ctx = nullptr;
            }
            close(fd);
            fd = -1;
            fail_code = -1200;
        }
    }

    if (fd >= 0) {
        uint8_t key_raw[16]{};
        fill_random_bytes(key_raw, sizeof(key_raw));
        const std::string ws_key = base64_encode(key_raw, sizeof(key_raw));

        const std::string req_target = st->url.path.empty() ? std::string("/") : st->url.path;
        std::string host_hdr = is_ipv6_literal(st->url.host)
                                   ? ("[" + st->url.host + "]")
                                   : st->url.host;
        const bool default_port = (is_wss && st->url.port == 443) || (!is_wss && st->url.port == 80);
        if (!default_port && st->url.port != 0) {
            char pbuf[16];
            std::snprintf(pbuf, sizeof(pbuf), ":%u", static_cast<unsigned>(st->url.port));
            host_hdr += pbuf;
        }

        std::string req;
        req.reserve(256);
        req += "GET ";
        req += req_target;
        req += " HTTP/1.1\r\n";
        req += "Host: ";
        req += host_hdr;
        req += "\r\n";
        req += "Upgrade: websocket\r\n";
        req += "Connection: Upgrade\r\n";
        req += "Sec-WebSocket-Key: ";
        req += ws_key;
        req += "\r\n";
        req += "Sec-WebSocket-Version: 13\r\n";
        if (!st->protocols.empty()) {
            req += "Sec-WebSocket-Protocol: ";
            for (size_t i = 0; i < st->protocols.size(); ++i) {
                if (i > 0) req += ", ";
                req += st->protocols[i];
            }
            req += "\r\n";
        }
        req += "\r\n";

        if (ws_send_all(fd, ssl, tls, reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
            std::vector<uint8_t> hbuf;
            hbuf.reserve(512);
            uint8_t chunk[1024];
            size_t hdr_end = 0;
            size_t delim_len = 0;
            bool found_end = false;

            while (hbuf.size() < kMaxWsHandshakeBytes) {
                ssize_t r = ws_recv_some(fd, ssl, tls, chunk, sizeof(chunk));
                if (r <= 0) break;
                hbuf.insert(hbuf.end(), chunk, chunk + static_cast<size_t>(r));
                if (find_http_header_end(hbuf.data(), hbuf.size(), hdr_end, delim_len)) {
                    found_end = true;
                    break;
                }
            }

            if (found_end) {
                int code = parse_http_status_code(hbuf.data(), hdr_end);
                if (code == 101) {
                    handshake_ok = true;
                    size_t body_start = hdr_end + delim_len;
                    if (body_start < hbuf.size()) {
                        st->rx_buf.assign(hbuf.begin() + static_cast<ptrdiff_t>(body_start),
                                          hbuf.end());
                        st->rx_off = 0;
                    }
                } else {
                    fail_code = -1011;
                }
            } else {
                fail_code = -1005;
            }
        } else {
            fail_code = -1005;
        }
    }

    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->phase == WsConnPhase::Cancelled) {
            if (ssl && tls) {
                if (tls->SSL_shutdown) (void)tls->SSL_shutdown(ssl);
                tls->SSL_free(ssl);
            }
            if (ssl_ctx && tls) tls->SSL_CTX_free(ssl_ctx);
            if (fd >= 0) close(fd);
        } else if (handshake_ok) {
            st->fd = fd;
            st->ssl = ssl;
            st->ssl_ctx = ssl_ctx;
            st->tls = tls;
            st->phase = WsConnPhase::Open;
        } else {
            if (ssl && tls) {
                if (tls->SSL_shutdown) (void)tls->SSL_shutdown(ssl);
                tls->SSL_free(ssl);
            }
            if (ssl_ctx && tls) tls->SSL_CTX_free(ssl_ctx);
            if (fd >= 0) close(fd);
            st->err_code = fail_code;
            st->phase = WsConnPhase::Failed;
        }
    }
    st->cv.notify_all();
    release_ws_state(st);
    return nullptr;
}

struct WsSendWork {
    WsConnState* st = nullptr;
    uint64_t seq = 0;
    uint8_t opcode = 0x1;
    std::vector<uint8_t> payload;
    void* completion_block = nullptr;
};

void* ws_send_worker(void* arg) {
    auto* work = static_cast<WsSendWork*>(arg);
    WsConnState* st = work->st;
    void* out_err = nullptr;

    int fd = -1;
    void* ssl = nullptr;
    const DynamicOpenSsl* tls = nullptr;
    bool can_send = false;
    int64_t err_code = -1005;

    {
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait(lk, [&]() {
            if (st->cur_send_seq != work->seq) return false;
            return st->phase != WsConnPhase::Suspended && st->phase != WsConnPhase::Connecting;
        });

        if (st->phase == WsConnPhase::Open && st->fd >= 0) {
            fd = st->fd;
            ssl = st->ssl;
            tls = st->tls;
            st->active_io++;
            can_send = true;
        } else {
            err_code = (st->phase == WsConnPhase::Cancelled) ? -999 : st->err_code;
            st->cur_send_seq++;
        }
    }

    if (can_send) {
        bool ok = ws_send_frame_locked_write(st,
                                             fd,
                                             ssl,
                                             tls,
                                             work->opcode,
                                             work->payload.data(),
                                             work->payload.size());
        if (!ok) {
            out_err = make_nserror("NSURLErrorDomain", -1005);
        }

        std::lock_guard<std::mutex> lk(st->mu);
        st->active_io--;
        if (!ok && st->phase == WsConnPhase::Open) {
            st->phase = WsConnPhase::Closed;
        }
        if (st->active_io == 0 &&
            (st->phase == WsConnPhase::Closed || st->phase == WsConnPhase::Cancelled)) {
            destroy_transport_locked(st);
        }
        st->cur_send_seq++;
    } else {
        out_err = make_nserror("NSURLErrorDomain", err_code);
    }

    st->cv.notify_all();

    if (work->completion_block) {
        invoke_err_block(work->completion_block, out_err);
        release_apple_block(work->completion_block);
    }

    release_ws_state(st);
    delete work;
    return nullptr;
}

struct WsRecvWork {
    WsConnState* st = nullptr;
    uint64_t seq = 0;
    void* completion_block = nullptr;
};

void* ws_recv_worker(void* arg) {
    auto* work = static_cast<WsRecvWork*>(arg);
    WsConnState* st = work->st;
    void* out_msg = nullptr;
    void* out_err = nullptr;

    int fd = -1;
    void* ssl = nullptr;
    const DynamicOpenSsl* tls = nullptr;
    bool can_recv = false;
    int64_t err_code = -1005;

    {
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait(lk, [&]() {
            if (st->cur_recv_seq != work->seq) return false;
            return st->phase != WsConnPhase::Suspended && st->phase != WsConnPhase::Connecting;
        });

        if (st->phase == WsConnPhase::Open && st->fd >= 0) {
            fd = st->fd;
            ssl = st->ssl;
            tls = st->tls;
            st->active_io++;
            can_recv = true;
        } else {
            err_code = (st->phase == WsConnPhase::Cancelled) ? -999 : st->err_code;
            st->cur_recv_seq++;
        }
    }

    if (can_recv) {
        bool peer_closed = false;
        uint8_t msg_opcode = 0;
        std::vector<uint8_t> msg_buf;

        while (true) {
            uint8_t hdr2[2]{};
            if (!ws_read_exact(st, fd, ssl, tls, hdr2, 2)) {
                peer_closed = true;
                out_err = make_nserror("NSURLErrorDomain", -1005);
                break;
            }

            const bool fin = (hdr2[0] & 0x80u) != 0;
            const uint8_t opcode = static_cast<uint8_t>(hdr2[0] & 0x0Fu);
            const bool masked = (hdr2[1] & 0x80u) != 0;
            const uint8_t len7 = static_cast<uint8_t>(hdr2[1] & 0x7Fu);

            uint64_t payload_len = len7;
            if (len7 == 126u) {
                uint8_t ext2[2]{};
                if (!ws_read_exact(st, fd, ssl, tls, ext2, 2)) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1005);
                    break;
                }
                payload_len = (static_cast<uint64_t>(ext2[0]) << 8) |
                              static_cast<uint64_t>(ext2[1]);
            } else if (len7 == 127u) {
                uint8_t ext8[8]{};
                if (!ws_read_exact(st, fd, ssl, tls, ext8, 8)) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1005);
                    break;
                }
                payload_len = 0;
                for (int i = 0; i < 8; ++i) {
                    payload_len = (payload_len << 8) | static_cast<uint64_t>(ext8[i]);
                }
                if ((payload_len & (1ull << 63)) != 0 || payload_len > kMaxWsMessageBytes) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1011);
                    break;
                }
            }

            uint8_t mask_key[4]{};
            if (masked) {
                if (!ws_read_exact(st, fd, ssl, tls, mask_key, 4)) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1005);
                    break;
                }
            }

            if (payload_len > kMaxWsMessageBytes) {
                peer_closed = true;
                out_err = make_nserror("NSURLErrorDomain", -1011);
                break;
            }

            std::vector<uint8_t> payload(static_cast<size_t>(payload_len));
            if (payload_len > 0) {
                if (!ws_read_exact(st, fd, ssl, tls, payload.data(), static_cast<size_t>(payload_len))) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1005);
                    break;
                }
                if (masked) {
                    for (size_t i = 0; i < payload.size(); ++i) {
                        payload[i] = static_cast<uint8_t>(payload[i] ^ mask_key[i & 3u]);
                    }
                }
            }

            // RFC 6455 §5.5 Control frames
            if (opcode == 0x9u) {
                // Ping -> reply immediately with masked Pong (0xA) echoing identical payload
                (void)ws_send_frame_locked_write(st, fd, ssl, tls, 0xAu, payload.data(), payload.size());
                continue;
            }
            if (opcode == 0xAu) {
                // Unsolicited Pong -> ignore
                continue;
            }
            if (opcode == 0x8u) {
                // Close frame
                int64_t rcode = 1000;
                std::vector<uint8_t> rreason;
                if (payload.size() >= 2u) {
                    rcode = static_cast<int64_t>((static_cast<uint16_t>(payload[0]) << 8) |
                                                 static_cast<uint16_t>(payload[1]));
                    if (payload.size() > 2u) {
                        rreason.assign(payload.begin() + 2, payload.end());
                    }
                }
                bool need_reply = false;
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    st->close_code = rcode;
                    st->close_reason = std::move(rreason);
                    if (!st->close_sent) {
                        st->close_sent = true;
                        need_reply = true;
                    }
                }
                if (need_reply) {
                    uint8_t cbody[2] = {
                        static_cast<uint8_t>((rcode >> 8) & 0xFF),
                        static_cast<uint8_t>(rcode & 0xFF)
                    };
                    (void)ws_send_frame_locked_write(st, fd, ssl, tls, 0x8u, cbody, sizeof(cbody));
                }
                peer_closed = true;
                out_err = make_nserror("NSURLErrorDomain", -1005);
                break;
            }

            // RFC 6455 §5.4 Data / Continuation frames
            if (opcode == 0x1u || opcode == 0x2u) {
                if (msg_opcode != 0) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1011);
                    break;
                }
                msg_opcode = opcode;
                if (msg_buf.size() + payload.size() > kMaxWsMessageBytes) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1011);
                    break;
                }
                msg_buf.insert(msg_buf.end(), payload.begin(), payload.end());
                if (fin) {
                    if (msg_opcode == 0x1u) {
                        std::string s(reinterpret_cast<const char*>(msg_buf.data()), msg_buf.size());
                        out_msg = make_ws_text_message(s);
                    } else {
                        out_msg = make_ws_data_message(std::move(msg_buf));
                    }
                    break;
                }
            } else if (opcode == 0x0u) {
                if (msg_opcode == 0) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1011);
                    break;
                }
                if (msg_buf.size() + payload.size() > kMaxWsMessageBytes) {
                    peer_closed = true;
                    out_err = make_nserror("NSURLErrorDomain", -1011);
                    break;
                }
                msg_buf.insert(msg_buf.end(), payload.begin(), payload.end());
                if (fin) {
                    if (msg_opcode == 0x1u) {
                        std::string s(reinterpret_cast<const char*>(msg_buf.data()), msg_buf.size());
                        out_msg = make_ws_text_message(s);
                    } else {
                        out_msg = make_ws_data_message(std::move(msg_buf));
                    }
                    break;
                }
            } else {
                // Unknown opcode
                peer_closed = true;
                out_err = make_nserror("NSURLErrorDomain", -1011);
                break;
            }
        }

        std::lock_guard<std::mutex> lk(st->mu);
        st->active_io--;
        if (peer_closed && st->phase == WsConnPhase::Open) {
            st->phase = WsConnPhase::Closed;
        }
        if (st->active_io == 0 &&
            (st->phase == WsConnPhase::Closed || st->phase == WsConnPhase::Cancelled)) {
            destroy_transport_locked(st);
        }
        st->cur_recv_seq++;
    } else {
        out_err = make_nserror("NSURLErrorDomain", err_code);
    }

    st->cv.notify_all();

    if (work->completion_block) {
        invoke_msg_block(work->completion_block, out_msg, out_err);
        release_apple_block(work->completion_block);
    }

    release_ws_state(st);
    delete work;
    return nullptr;
}

// ---- NSURLSessionWebSocketTask IMPs ----
void imp_WsTask_resume(void* self, const char*) {
    if (!self) return;
    auto* task = static_cast<BirWsTaskObj*>(self);
    WsConnState* st = task->state;
    if (!st) return;

    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->phase != WsConnPhase::Suspended) return;
        st->phase = WsConnPhase::Connecting;
    }

    retain_ws_state(st);
    pthread_t th{};
    if (pthread_create(&th, nullptr, ws_handshake_worker, st) == 0) {
        pthread_detach(th);
    } else {
        ws_handshake_worker(st);
    }
}

void imp_WsTask_sendMessage(void* self, const char*, void* message, void* completion_handler) {
    if (!self) return;
    auto* task = static_cast<BirWsTaskObj*>(self);
    WsConnState* st = task->state;
    if (!st) return;

    auto* work = new WsSendWork();
    work->st = retain_ws_state(st);
    work->completion_block = copy_apple_block(completion_handler);

    int64_t mtype = 0;
    if (message) {
        if (void* imp = bir_objc_lookup_imp(message, "type")) {
            mtype = reinterpret_cast<int64_t (*)(void*, const char*)>(imp)(message, "type");
        } else {
            mtype = static_cast<const BirWsMessageObj*>(message)->type;
        }
    }

    if (mtype == 1) {
        work->opcode = 0x1u;
        std::string s;
        if (message) {
            if (void* imp = bir_objc_lookup_imp(message, "string")) {
                void* ns = reinterpret_cast<void* (*)(void*, const char*)>(imp)(message, "string");
                if (ns) s = nsstring_to_cstr(ns);
            } else {
                s = static_cast<const BirWsMessageObj*>(message)->str_val;
            }
        }
        work->payload.assign(reinterpret_cast<const uint8_t*>(s.data()),
                             reinterpret_cast<const uint8_t*>(s.data()) + s.size());
    } else {
        work->opcode = 0x2u;
        if (message) {
            if (void* imp = bir_objc_lookup_imp(message, "data")) {
                void* nd = reinterpret_cast<void* (*)(void*, const char*)>(imp)(message, "data");
                (void)extract_nsdata_bytes(nd, work->payload);
            } else {
                work->payload = static_cast<const BirWsMessageObj*>(message)->data_val;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(st->mu);
        work->seq = st->next_send_seq++;
    }

    pthread_t th{};
    if (pthread_create(&th, nullptr, ws_send_worker, work) == 0) {
        pthread_detach(th);
    } else {
        ws_send_worker(work);
    }
}

void imp_WsTask_receiveMessage(void* self, const char*, void* completion_handler) {
    if (!self) return;
    auto* task = static_cast<BirWsTaskObj*>(self);
    WsConnState* st = task->state;
    if (!st) return;

    auto* work = new WsRecvWork();
    work->st = retain_ws_state(st);
    work->completion_block = copy_apple_block(completion_handler);

    {
        std::lock_guard<std::mutex> lk(st->mu);
        work->seq = st->next_recv_seq++;
    }

    pthread_t th{};
    if (pthread_create(&th, nullptr, ws_recv_worker, work) == 0) {
        pthread_detach(th);
    } else {
        ws_recv_worker(work);
    }
}

void imp_WsTask_cancelWithCloseCode(void* self, const char*, int64_t close_code, void* ns_reason) {
    if (!self) return;
    auto* task = static_cast<BirWsTaskObj*>(self);
    WsConnState* st = task->state;
    if (!st) return;

    std::vector<uint8_t> reason_bytes;
    if (ns_reason) {
        (void)extract_nsdata_bytes(ns_reason, reason_bytes);
    }

    int fd = -1;
    void* ssl = nullptr;
    const DynamicOpenSsl* tls = nullptr;
    bool should_send_close = false;

    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->close_code = close_code;
        st->close_reason = reason_bytes;
        if (st->phase == WsConnPhase::Open && st->fd >= 0) {
            fd = st->fd;
            ssl = st->ssl;
            tls = st->tls;
            if (!st->close_sent) {
                st->close_sent = true;
                should_send_close = true;
            }
            st->active_io++;
        }
        st->phase = WsConnPhase::Cancelled;
    }

    if (fd >= 0) {
        if (should_send_close) {
            std::vector<uint8_t> close_payload;
            if (close_code > 0 && close_code <= 65535) {
                close_payload.push_back(static_cast<uint8_t>((close_code >> 8) & 0xFF));
                close_payload.push_back(static_cast<uint8_t>(close_code & 0xFF));
                // RFC 6455 §5.5: control frame payload must not exceed 125 bytes
                size_t rlen = std::min<size_t>(reason_bytes.size(), 123u);
                if (rlen > 0) {
                    close_payload.insert(close_payload.end(),
                                         reason_bytes.begin(),
                                         reason_bytes.begin() + static_cast<ptrdiff_t>(rlen));
                }
            }
            (void)ws_send_frame_locked_write(st, fd, ssl, tls, 0x8u,
                                             close_payload.data(), close_payload.size());
        }

        // Unblock any peer or concurrent recv() cleanly
        (void)shutdown(fd, SHUT_RDWR);

        std::lock_guard<std::mutex> lk(st->mu);
        st->active_io--;
        if (st->active_io == 0) {
            destroy_transport_locked(st);
        }
    }

    st->cv.notify_all();
}

void imp_WsTask_cancel(void* self, const char*) {
    imp_WsTask_cancelWithCloseCode(self, "cancelWithCloseCode:reason:", 1000, nullptr);
}

int64_t imp_WsTask_closeCode(void* self, const char*) {
    if (!self) return 0;
    WsConnState* st = static_cast<BirWsTaskObj*>(self)->state;
    if (!st) return 0;
    std::lock_guard<std::mutex> lk(st->mu);
    return st->close_code;
}

void* imp_WsTask_closeReason(void* self, const char*) {
    if (!self) return nullptr;
    WsConnState* st = static_cast<BirWsTaskObj*>(self)->state;
    if (!st) return nullptr;
    std::lock_guard<std::mutex> lk(st->mu);
    if (st->close_reason.empty()) return nullptr;
    return make_nsdata(st->close_reason.data(), st->close_reason.size());
}

// NSURLSessionTaskState: Running=0, Suspended=1, Canceling=2, Completed=3
int64_t imp_WsTask_state(void* self, const char*) {
    if (!self) return 3;
    WsConnState* st = static_cast<BirWsTaskObj*>(self)->state;
    if (!st) return 3;
    std::lock_guard<std::mutex> lk(st->mu);
    switch (st->phase) {
        case WsConnPhase::Suspended:  return 1;
        case WsConnPhase::Connecting: return 0;
        case WsConnPhase::Open:       return 0;
        case WsConnPhase::Cancelled:  return 2;
        case WsConnPhase::Closed:     return 3;
        case WsConnPhase::Failed:     return 3;
    }
    return 3;
}

// ---- NSURLSession WebSocket Factory Attachment ----
void* create_ws_task_for_url(void* url, const std::vector<std::string>& protocols) {
    auto* t = new BirWsTaskObj();
    t->hdr.isa = g_ws_task_cls;
    t->hdr.refcount = 1;
    auto* st = new WsConnState();
    st->url = parse_url_string(url_obj_to_string(url));
    st->protocols = protocols;
    t->state = st;
    return t;
}

void* imp_Sess_webSocketTaskWithURL(void*, const char*, void* url) {
    return create_ws_task_for_url(url, {});
}

void* imp_Sess_webSocketTaskWithURLProtocols(void*, const char*, void* url, void* ns_protocols) {
    std::vector<std::string> protos;
    if (ns_protocols) {
        auto cnt_imp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(ns_protocols, "count"));
        auto at_imp = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(ns_protocols, "objectAtIndex:"));
        if (cnt_imp && at_imp) {
            uint64_t cnt = cnt_imp(ns_protocols, "count");
            for (uint64_t i = 0; i < cnt; ++i) {
                void* item = at_imp(ns_protocols, "objectAtIndex:", i);
                if (item) {
                    std::string p = nsstring_to_cstr(item);
                    if (!p.empty()) protos.push_back(std::move(p));
                }
            }
        }
    }
    return create_ws_task_for_url(url, protos);
}

void* imp_Sess_webSocketTaskWithRequest(void*, const char*, void* req) {
    void* url = nullptr;
    if (req) {
        if (void* imp = bir_objc_lookup_imp(req, "URL")) {
            url = reinterpret_cast<void* (*)(void*, const char*)>(imp)(req, "URL");
        }
    }
    return create_ws_task_for_url(url, {});
}

// ============================================================================
// Part 2: CFNetwork Core C APIs
// ============================================================================

bool parse_proxy_env(const char* env_val, std::string& out_host, int32_t& out_port) {
    if (!env_val || env_val[0] == '\0') return false;
    std::string raw = trim_ows(env_val);
    if (raw.empty()) return false;
    if (raw.find("://") == std::string::npos) {
        raw = "http://" + raw;
    }
    ParsedUrl u = parse_url_string(raw);
    if (u.host.empty()) return false;
    out_host = u.host;
    out_port = static_cast<int32_t>(u.port);
    return true;
}

void* cfnet_CFNetworkCopySystemProxySettings() {
    auto* dict_cls = static_cast<ObjcClass*>(get_cls("NSMutableDictionary"));
    if (!dict_cls) dict_cls = static_cast<ObjcClass*>(get_cls("NSDictionary"));

    auto* d = new BirDictObj();
    d->hdr.isa = dict_cls;
    d->hdr.refcount = 1;
    d->hdr.kind = 5;

    std::string http_host;
    int32_t http_port = 0;
    const char* hp = std::getenv("http_proxy");
    if (!hp || !hp[0]) hp = std::getenv("HTTP_PROXY");
    if (parse_proxy_env(hp, http_host, http_port)) {
        d->kv["HTTPEnable"] = make_nsnumber_int(1);
        d->kv["HTTPProxy"]  = make_nsstr(http_host);
        d->kv["HTTPPort"]   = make_nsnumber_int(http_port);
    } else {
        d->kv["HTTPEnable"] = make_nsnumber_int(0);
    }

    std::string https_host;
    int32_t https_port = 0;
    const char* hsp = std::getenv("https_proxy");
    if (!hsp || !hsp[0]) hsp = std::getenv("HTTPS_PROXY");
    if (parse_proxy_env(hsp, https_host, https_port)) {
        d->kv["HTTPSEnable"] = make_nsnumber_int(1);
        d->kv["HTTPSProxy"]  = make_nsstr(https_host);
        d->kv["HTTPSPort"]   = make_nsnumber_int(https_port);
    } else {
        d->kv["HTTPSEnable"] = make_nsnumber_int(0);
    }

    return d;
}

void* cfnet_CFHTTPMessageCreateRequest(void* /*alloc*/,
                                       const void* request_method,
                                       const void* url,
                                       const void* http_version) {
    auto* msg = new BirCFHTTPMessageObj();
    msg->hdr.isa = static_cast<ObjcClass*>(get_cls("NSObject"));
    msg->hdr.refcount = 1;
    msg->is_request = true;

    const char* m = request_method ? nsstring_to_cstr(request_method) : "";
    msg->method = (m && m[0] != '\0') ? std::string(m) : std::string("GET");

    const char* ver = http_version ? nsstring_to_cstr(http_version) : "";
    msg->http_version = (ver && ver[0] != '\0') ? std::string(ver) : std::string("HTTP/1.1");

    ParsedUrl pu = parse_url_string(url_obj_to_string(url));
    msg->url_raw = std::move(pu.raw);
    msg->scheme  = std::move(pu.scheme);
    msg->host    = std::move(pu.host);
    msg->port    = pu.port;
    msg->path    = pu.path.empty() ? std::string("/") : std::move(pu.path);

    return msg;
}

void cfnet_CFHTTPMessageSetHeaderFieldValue(void* message,
                                            const void* header_field,
                                            const void* value) {
    if (!message || !header_field) return;
    std::string field = nsstring_to_cstr(header_field);
    if (field.empty()) return;

    auto* msg = static_cast<BirCFHTTPMessageObj*>(message);
    const std::string field_lo = ascii_lower(field);

    if (!value) {
        msg->headers.erase(
            std::remove_if(msg->headers.begin(), msg->headers.end(),
                           [&](const std::pair<std::string, std::string>& kv) {
                               return ascii_lower(kv.first) == field_lo;
                           }),
            msg->headers.end());
        return;
    }

    std::string val = nsstring_to_cstr(value);
    for (auto& kv : msg->headers) {
        if (ascii_lower(kv.first) == field_lo) {
            kv.first = std::move(field);
            kv.second = std::move(val);
            return;
        }
    }
    msg->headers.emplace_back(std::move(field), std::move(val));
}

void cfnet_CFHTTPMessageSetBody(void* message, const void* body_data) {
    if (!message) return;
    auto* msg = static_cast<BirCFHTTPMessageObj*>(message);
    if (!body_data) {
        msg->body.clear();
        return;
    }
    (void)extract_nsdata_bytes(const_cast<void*>(body_data), msg->body);
}

void* cfnet_CFHTTPMessageCopyBody(const void* message) {
    if (!message) return nullptr;
    const auto* msg = static_cast<const BirCFHTTPMessageObj*>(message);
    return make_nsdata(msg->body.data(), msg->body.size());
}

void* cfnet_CFHTTPMessageCopyHeaderFieldValue(const void* message, const void* header_field) {
    if (!message || !header_field) return nullptr;
    const auto* msg = static_cast<const BirCFHTTPMessageObj*>(message);
    const std::string field_lo = ascii_lower(nsstring_to_cstr(header_field));
    for (const auto& kv : msg->headers) {
        if (ascii_lower(kv.first) == field_lo) {
            return make_nsstr(kv.second);
        }
    }
    return nullptr;
}

void* cfnet_CFHTTPMessageCopyAllHeaderFields(const void* message) {
    if (!message) return nullptr;
    const auto* msg = static_cast<const BirCFHTTPMessageObj*>(message);
    auto* dict_cls = static_cast<ObjcClass*>(get_cls("NSDictionary"));
    auto* d = new BirDictObj();
    d->hdr.isa = dict_cls;
    d->hdr.refcount = 1;
    d->hdr.kind = 5;
    for (const auto& kv : msg->headers) {
        d->kv[kv.first] = make_nsstr(kv.second);
    }
    return d;
}

void* cfnet_CFHTTPMessageCopySerializedMessage(const void* message) {
    if (!message) return nullptr;
    const auto* msg = static_cast<const BirCFHTTPMessageObj*>(message);

    std::string wire;
    wire.reserve(128u + msg->headers.size() * 48u + msg->body.size());

    const std::string& method = msg->method.empty() ? std::string("GET") : msg->method;
    const std::string& target = msg->path.empty() ? std::string("/") : msg->path;
    const std::string& ver    = msg->http_version.empty() ? std::string("HTTP/1.1") : msg->http_version;

    wire += method;
    wire += ' ';
    wire += target;
    wire += ' ';
    wire += ver;
    wire += "\r\n";

    for (const auto& kv : msg->headers) {
        wire += kv.first;
        wire += ": ";
        wire += kv.second;
        wire += "\r\n";
    }

    wire += "\r\n";

    if (!msg->body.empty()) {
        wire.append(reinterpret_cast<const char*>(msg->body.data()), msg->body.size());
    }

    return make_nsdata(reinterpret_cast<const uint8_t*>(wire.data()), wire.size());
}

} // namespace

void register_websocket_and_cfnet_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_ws_msg_cls = objc_register_builtin_class("NSURLSessionWebSocketMessage", nsObj);
    objc_add_class_method(g_ws_msg_cls, "alloc", reinterpret_cast<void*>(imp_WsMsg_alloc));
    objc_add_instance_method(g_ws_msg_cls, "initWithString:",
                             reinterpret_cast<void*>(imp_WsMsg_initWithString));
    objc_add_instance_method(g_ws_msg_cls, "initWithData:",
                             reinterpret_cast<void*>(imp_WsMsg_initWithData));
    objc_add_instance_method(g_ws_msg_cls, "type",
                             reinterpret_cast<void*>(imp_WsMsg_type));
    objc_add_instance_method(g_ws_msg_cls, "string",
                             reinterpret_cast<void*>(imp_WsMsg_string));
    objc_add_instance_method(g_ws_msg_cls, "data",
                             reinterpret_cast<void*>(imp_WsMsg_data));

    g_ws_task_cls = objc_register_builtin_class("NSURLSessionWebSocketTask", nsObj);
    objc_add_instance_method(g_ws_task_cls, "resume",
                             reinterpret_cast<void*>(imp_WsTask_resume));
    objc_add_instance_method(g_ws_task_cls, "sendMessage:completionHandler:",
                             reinterpret_cast<void*>(imp_WsTask_sendMessage));
    objc_add_instance_method(g_ws_task_cls, "receiveMessageWithCompletionHandler:",
                             reinterpret_cast<void*>(imp_WsTask_receiveMessage));
    objc_add_instance_method(g_ws_task_cls, "cancelWithCloseCode:reason:",
                             reinterpret_cast<void*>(imp_WsTask_cancelWithCloseCode));
    objc_add_instance_method(g_ws_task_cls, "cancel",
                             reinterpret_cast<void*>(imp_WsTask_cancel));
    objc_add_instance_method(g_ws_task_cls, "closeCode",
                             reinterpret_cast<void*>(imp_WsTask_closeCode));
    objc_add_instance_method(g_ws_task_cls, "closeReason",
                             reinterpret_cast<void*>(imp_WsTask_closeReason));
    objc_add_instance_method(g_ws_task_cls, "state",
                             reinterpret_cast<void*>(imp_WsTask_state));

    // Attach -webSocketTaskWithURL: onto the existing NSURLSession class
    auto* sess_cls = static_cast<ObjcClass*>(get_cls("NSURLSession"));
    if (!sess_cls) {
        sess_cls = objc_register_builtin_class("NSURLSession", nsObj);
    }
    objc_add_instance_method(sess_cls, "webSocketTaskWithURL:",
                             reinterpret_cast<void*>(imp_Sess_webSocketTaskWithURL));
    objc_add_instance_method(sess_cls, "webSocketTaskWithURL:protocols:",
                             reinterpret_cast<void*>(imp_Sess_webSocketTaskWithURLProtocols));
    objc_add_instance_method(sess_cls, "webSocketTaskWithRequest:",
                             reinterpret_cast<void*>(imp_Sess_webSocketTaskWithRequest));

    ensure_cfnet_const_isa();
}

} // namespace bir

extern "C" void* bir_resolve_cfnet_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    if (std::strcmp(s, "CFNetworkCopySystemProxySettings") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFNetworkCopySystemProxySettings);
    if (std::strcmp(s, "CFHTTPMessageCreateRequest") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageCreateRequest);
    if (std::strcmp(s, "CFHTTPMessageSetHeaderFieldValue") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageSetHeaderFieldValue);
    if (std::strcmp(s, "CFHTTPMessageCopySerializedMessage") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageCopySerializedMessage);

    if (std::strcmp(s, "CFHTTPMessageSetBody") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageSetBody);
    if (std::strcmp(s, "CFHTTPMessageCopyBody") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageCopyBody);
    if (std::strcmp(s, "CFHTTPMessageCopyHeaderFieldValue") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageCopyHeaderFieldValue);
    if (std::strcmp(s, "CFHTTPMessageCopyAllHeaderFields") == 0)
        return reinterpret_cast<void*>(bir::cfnet_CFHTTPMessageCopyAllHeaderFields);

    if (std::strcmp(s, "kCFHTTPVersion1_0") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_http_ver_1_0_ref;
    }
    if (std::strcmp(s, "kCFHTTPVersion1_1") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_http_ver_1_1_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPEnable") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_http_enable_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPProxy") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_http_host_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPPort") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_http_port_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPSEnable") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_https_enable_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPSProxy") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_https_host_ref;
    }
    if (std::strcmp(s, "kCFNetworkProxiesHTTPSPort") == 0) {
        bir::ensure_cfnet_const_isa();
        return &bir::g_proxy_https_port_ref;
    }

    return nullptr;
}
