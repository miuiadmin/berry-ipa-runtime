// NSRunLoop / NSTimer / NSURL / NSURLRequest / NSMutableURLRequest / NSHTTPURLResponse /
// NSURLSessionDataTask（真 POSIX HTTP/1.1 + Chunked RFC 9112 + 动态 OpenSSL TLS + Apple Block 回调）
#include "bir/objc.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {
extern "C" void bir_block_invoke_with_arg(void*, void*);

struct BirDataObj { ObjcObject hdr; std::vector<uint8_t> bytes; };
struct BirDictObj { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };

struct BirTimerObj {
    ObjcObject hdr;
    double interval_sec = 0.0;
    uint64_t next_fire_ns = 0;
    void* target = nullptr;
    std::string sel;
    void* user_info = nullptr;
    void* block = nullptr;
    bool repeats = false;
    bool valid = true;
};

struct BirUrlObj {
    ObjcObject hdr;
    std::string raw;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path;
};

struct BirRequestObj {
    ObjcObject hdr;
    BirUrlObj* url = nullptr;
    std::string method = "GET";
    BirDataObj* body = nullptr;
    std::vector<std::pair<std::string, std::string>> headers;
};

struct BirHttpResponseObj {
    ObjcObject hdr;
    int64_t status_code = 0;
    BirUrlObj* url = nullptr;
    std::unordered_map<std::string, std::string> headers;
};

struct BirDataTaskObj {
    ObjcObject hdr;
    BirRequestObj* req = nullptr;
    void* completion_block = nullptr;
};

namespace {

constexpr size_t kMaxHttpResponseBytes     = 8u << 20;
constexpr int    kSslCtrlSetTlsextHostname = 55;
constexpr long   kTlsextNametypeHostName   = 0;

ObjcClass* g_timer_cls = nullptr;
ObjcClass* g_runloop_cls = nullptr;
ObjcClass* g_url_cls = nullptr;
ObjcClass* g_req_cls = nullptr;
ObjcClass* g_mut_req_cls = nullptr;
ObjcClass* g_resp_cls = nullptr;
ObjcClass* g_task_cls = nullptr;
ObjcClass* g_sess_cls = nullptr;

ObjcObject* g_main_runloop = nullptr;
ObjcObject* g_shared_session = nullptr;
std::mutex g_rl_mu;
std::vector<BirTimerObj*> g_timers;

uint64_t now_monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? fn(name) : nullptr;
}

void* make_nsstr(const std::string& s) {
    auto* cls = static_cast<ObjcClass*>(get_cls("NSString"));
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = s;
    return o;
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

void invoke_completion_block(void* blk, void* data, void* resp, void* err) {
    if (!blk) return;
    struct RawBlock { void* isa; int32_t flags, res; void (*invoke)(void*, void*, void*, void*); };
    auto* b = static_cast<RawBlock*>(blk);
    if (b->invoke) b->invoke(b, data, resp, err);
}

// ---- Dynamic OpenSSL TLS Bridge (zero OpenSSL compile-time headers) ----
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

DynamicOpenSsl g_openssl;
std::once_flag g_openssl_once;

void init_dynamic_openssl() {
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
        g_openssl = api;
        return;
    }
    g_openssl.loaded = false;
}

const DynamicOpenSsl& get_openssl() {
    std::call_once(g_openssl_once, init_dynamic_openssl);
    return g_openssl;
}

bool is_ip_literal(const std::string& host) {
    in_addr v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) return true;
    in6_addr v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) return true;
    return false;
}

// ---- HTTP/1.1 Framing, Header Parsing & RFC 9112 Chunked Decoder ----
bool find_header_end(const std::string& raw, size_t start, size_t& hdr_end, size_t& delim_len) {
    size_t p_crlf = raw.find("\r\n\r\n", start);
    size_t p_lf = raw.find("\n\n", start);
    if (p_crlf != std::string::npos && (p_lf == std::string::npos || p_crlf <= p_lf)) {
        hdr_end = p_crlf;
        delim_len = 4;
        return true;
    }
    if (p_lf != std::string::npos) {
        hdr_end = p_lf;
        delim_len = 2;
        return true;
    }
    return false;
}

int parse_status_code_at(const std::string& raw, size_t start, size_t hdr_end) {
    if (hdr_end <= start) return 0;
    if (raw.compare(start, 5, "HTTP/") != 0) return 0;
    size_t sp = raw.find(' ', start);
    if (sp == std::string::npos || sp >= hdr_end) return 0;
    while (sp < hdr_end && raw[sp] == ' ') ++sp;
    if (sp >= hdr_end) return 0;
    return atoi(raw.c_str() + sp);
}

bool find_final_response_head(const std::string& raw,
                              size_t& resp_start,
                              size_t& hdr_end,
                              size_t& delim_len,
                              int& status_code) {
    size_t off = 0;
    while (off < raw.size()) {
        size_t hend = 0;
        size_t dlen = 0;
        if (!find_header_end(raw, off, hend, dlen)) {
            return false;
        }
        int code = parse_status_code_at(raw, off, hend);
        if (code >= 100 && code < 200 && code != 101) {
            off = hend + dlen;
            continue;
        }
        resp_start = off;
        hdr_end = hend;
        delim_len = dlen;
        status_code = code;
        return true;
    }
    return false;
}

void parse_response_headers(const std::string& raw,
                            size_t resp_start,
                            size_t hdr_end,
                            std::unordered_map<std::string, std::string>& out_headers) {
    out_headers.clear();
    size_t nl = raw.find('\n', resp_start);
    if (nl == std::string::npos || nl >= hdr_end) return;
    size_t pos = nl + 1;
    while (pos < hdr_end) {
        size_t next_nl = raw.find('\n', pos);
        size_t line_end = (next_nl == std::string::npos || next_nl > hdr_end) ? hdr_end : next_nl;
        size_t len = line_end - pos;
        if (len > 0 && raw[pos + len - 1] == '\r') --len;
        if (len > 0) {
            std::string line(raw.data() + pos, len);
            size_t colon = line.find(':');
            if (colon != std::string::npos && colon > 0) {
                std::string key = ascii_lower(trim_ows(line.substr(0, colon)));
                std::string val = trim_ows(line.substr(colon + 1));
                if (!key.empty()) {
                    auto it = out_headers.find(key);
                    if (it != out_headers.end()) {
                        it->second += ", ";
                        it->second += val;
                    } else {
                        out_headers.emplace(std::move(key), std::move(val));
                    }
                }
            }
        }
        if (next_nl == std::string::npos || next_nl >= hdr_end) break;
        pos = next_nl + 1;
    }
}

bool header_has_chunked_encoding(const std::unordered_map<std::string, std::string>& headers) {
    auto it = headers.find("transfer-encoding");
    if (it == headers.end()) return false;
    const std::string& te = it->second;
    size_t pos = 0;
    while (pos < te.size()) {
        size_t comma = te.find(',', pos);
        std::string tok = (comma == std::string::npos) ? te.substr(pos) : te.substr(pos, comma - pos);
        if (ascii_lower(trim_ows(tok)) == "chunked") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool parse_content_length_header(const std::unordered_map<std::string, std::string>& headers,
                                 size_t& out_len) {
    auto it = headers.find("content-length");
    if (it == headers.end() || it->second.empty()) return false;
    const std::string& s = it->second;
    size_t val = 0;
    bool saw_digit = false;
    for (char c : s) {
        if (c == ',' || c == ' ' || c == '\t') {
            if (saw_digit) break;
            continue;
        }
        if (c < '0' || c > '9') return false;
        saw_digit = true;
        if (val > (kMaxHttpResponseBytes / 10u)) return false;
        val = val * 10u + static_cast<size_t>(c - '0');
    }
    if (!saw_digit) return false;
    out_len = val;
    return true;
}

// RFC 9112 §7.1 chunked transfer coding decoder
bool decode_chunked_body(const uint8_t* data,
                         size_t len,
                         std::vector<uint8_t>& out,
                         bool require_trailer_end = false) {
    out.clear();
    size_t pos = 0;

    while (pos < len) {
        size_t line_end = pos;
        while (line_end < len && data[line_end] != '\n') ++line_end;
        if (line_end >= len) return false;

        size_t line_len = line_end - pos;
        if (line_len > 0 && data[pos + line_len - 1] == '\r') --line_len;

        size_t p = pos;
        size_t stop = pos + line_len;
        while (p < stop && (data[p] == ' ' || data[p] == '\t')) ++p;

        size_t chunk_size = 0;
        bool saw_hex = false;
        while (p < stop) {
            uint8_t ch = data[p];
            uint8_t digit = 0;
            if (ch >= '0' && ch <= '9') digit = static_cast<uint8_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') digit = static_cast<uint8_t>(10u + (ch - 'a'));
            else if (ch >= 'A' && ch <= 'F') digit = static_cast<uint8_t>(10u + (ch - 'A'));
            else break;
            saw_hex = true;
            if (chunk_size > (kMaxHttpResponseBytes >> 4)) return false;
            chunk_size = (chunk_size << 4) | digit;
            ++p;
        }
        if (!saw_hex) return false;

        while (p < stop && (data[p] == ' ' || data[p] == '\t')) ++p;
        if (p < stop && data[p] != ';') return false;

        pos = line_end + 1;

        if (chunk_size == 0) {
            if (!require_trailer_end) return true;
            while (pos < len) {
                size_t tr_end = pos;
                while (tr_end < len && data[tr_end] != '\n') ++tr_end;
                if (tr_end >= len) return false;
                size_t tr_len = tr_end - pos;
                if (tr_len > 0 && data[pos + tr_len - 1] == '\r') --tr_len;
                pos = tr_end + 1;
                if (tr_len == 0) return true;
            }
            return false;
        }

        if (chunk_size > len - pos) return false;
        if (out.size() + chunk_size > kMaxHttpResponseBytes) return false;

        out.insert(out.end(), data + pos, data + pos + chunk_size);
        pos += chunk_size;

        if (pos < len && data[pos] == '\r') ++pos;
        if (pos < len && data[pos] == '\n') ++pos;
        else return false;
    }
    return false;
}
// ---- NSTimer ----
void* imp_Timer_sched(void*, const char*, double sec, void* target, const char* sel, void* info, int repeats) {
    auto* t = new BirTimerObj();
    t->hdr.isa = g_timer_cls;
    t->interval_sec = sec > 0.0 ? sec : 0.001;
    t->next_fire_ns = now_monotonic_ns() + (uint64_t)(t->interval_sec * 1e9);
    t->target = target;
    t->sel = sel ? sel : "";
    t->user_info = info;
    t->repeats = repeats != 0;
    t->valid = true;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_timers.push_back(t);
    return t;
}

void* imp_Timer_sched_block(void* cls, const char* sel, double sec, int repeats, void* block) {
    (void)cls; (void)sel;
    if (!block) return nullptr;
    auto* t = new BirTimerObj();
    t->hdr.isa = g_timer_cls;
    t->interval_sec = sec > 0.0 ? sec : 0.001;
    t->next_fire_ns = now_monotonic_ns() + (uint64_t)(t->interval_sec * 1e9);
    auto copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    t->block = copy ? copy(block) : block;
    t->repeats = repeats != 0;
    t->valid = true;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_timers.push_back(t);
    return t;
}

void imp_Timer_fire(void* self, const char*) {
    if (!self) return;
    auto* t = static_cast<BirTimerObj*>(self);
    if (!t->valid) return;
    if (t->block) {
        bir_block_invoke_with_arg(t->block, t);
    } else {
        if (!t->target || t->sel.empty()) return;
        if (void* imp = bir_objc_lookup_imp(t->target, t->sel.c_str())) {
            reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(t->target, t->sel.c_str(), t);
        }
    }
    if (!t->repeats) {
        t->valid = false;
        if (t->block) {
            auto rel = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
            if (rel) rel(t->block);
            t->block = nullptr;
        }
    } else {
        t->next_fire_ns = now_monotonic_ns() + (uint64_t)(t->interval_sec * 1e9);
    }
}

void imp_Timer_invalidate(void* self, const char*) {
    if (self) static_cast<BirTimerObj*>(self)->valid = false;
}
int imp_Timer_isValid(void* self, const char*) {
    return (self && static_cast<BirTimerObj*>(self)->valid) ? 1 : 0;
}

// ---- NSRunLoop ----
void* imp_RL_main(void*, const char*) { return g_main_runloop; }
void  imp_RL_addTimer(void*, const char*, void* timer, void*) {
    if (!timer) return;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    auto* t = static_cast<BirTimerObj*>(timer);
    if (std::find(g_timers.begin(), g_timers.end(), t) == g_timers.end()) g_timers.push_back(t);
}

// ---- NSURL / NSURLRequest / NSMutableURLRequest ----
void* imp_URL_withStr(void*, const char*, void* ns_str) {
    auto* u = new BirUrlObj();
    u->hdr.isa = g_url_cls;
    u->raw = nsstring_to_cstr(ns_str);
    size_t sp = u->raw.find("://");
    size_t host_start = 0;
    if (sp != std::string::npos) {
        u->scheme = u->raw.substr(0, sp);
        host_start = sp + 3;
        u->port = (ascii_lower(u->scheme) == "https") ? 443 : 80;
    }
    size_t path_delim = u->raw.find_first_of("/?", host_start);
    std::string hostport = (path_delim == std::string::npos)
                               ? u->raw.substr(host_start)
                               : u->raw.substr(host_start, path_delim - host_start);
    if (path_delim == std::string::npos) {
        u->path = "/";
    } else if (u->raw[path_delim] == '?') {
        u->path = "/" + u->raw.substr(path_delim);
    } else {
        u->path = u->raw.substr(path_delim);
    }
    if (!hostport.empty() && hostport[0] == '[') {
        size_t rb = hostport.find(']');
        if (rb != std::string::npos) {
            u->host = hostport.substr(1, rb - 1);
            if (rb + 1 < hostport.size() && hostport[rb + 1] == ':') {
                u->port = static_cast<uint16_t>(atoi(hostport.substr(rb + 2).c_str()));
            }
        } else {
            u->host = hostport;
        }
    } else {
        size_t colon = hostport.find(':');
        if (colon != std::string::npos) {
            u->host = hostport.substr(0, colon);
            u->port = static_cast<uint16_t>(atoi(hostport.substr(colon + 1).c_str()));
        } else {
            u->host = hostport;
        }
    }
    return u;
}

void* imp_URL_abs(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->raw : ""); }
void* imp_URL_scheme(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->scheme : ""); }
void* imp_URL_host(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->host : ""); }
void* imp_URL_path(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->path : ""); }
void* imp_URL_fileWithPath(void* cls, const char*, void* ns_path) {
    const std::string p = ns_path ? nsstring_to_cstr(ns_path) : "";
    auto* u = new BirUrlObj();
    u->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_url_cls;
    u->scheme = "file";
    u->path = p;
    u->raw = p.empty() ? "file:///" : ("file://" + p);
    u->host.clear();
    u->port = 0;
    return u;
}
void* imp_URL_appendPath(void* self, const char*, void* comp) {
    if (!self || !comp) return self;
    auto* u = static_cast<BirUrlObj*>(self);
    auto* n = new BirUrlObj(*u);
    std::string c = nsstring_to_cstr(comp);
    if (!c.empty() && c[0] == '/') c.erase(0, 1);
    if (!n->path.empty() && n->path.back() != '/') n->path.push_back('/');
    n->path += c;
    n->raw = "file://" + n->path;
    return n;
}
int imp_URL_checkReachable(void* self, const char*, void**) {
    if (!self) return 0;
    const std::string& p = static_cast<BirUrlObj*>(self)->path;
    return access(p.c_str(), F_OK) == 0 ? 1 : 0;
}
void* imp_URL_self(void* self, const char*) { return self; }
void* imp_URL_pathExtension(void* self, const char*) {
    if (!self) return make_nsstr("");
    const std::string& p = static_cast<BirUrlObj*>(self)->path;
    size_t slash = p.find_last_of('/');
    size_t dot = p.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return make_nsstr("");
    return make_nsstr(p.substr(dot + 1));
}
void* imp_URL_deletingPathExtension(void* self, const char*) {
    if (!self) return self;
    auto* u = static_cast<BirUrlObj*>(self);
    auto* n = new BirUrlObj(*u);
    size_t slash = n->path.find_last_of('/');
    size_t dot = n->path.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) n->path.erase(dot);
    n->raw = "file://" + n->path;
    return n;
}
void* imp_URL_lastPathComponent(void* self, const char*) {
    if (!self) return make_nsstr("");
    const std::string& p = static_cast<BirUrlObj*>(self)->path;
    size_t slash = p.find_last_of('/');
    return make_nsstr(slash == std::string::npos ? p : p.substr(slash + 1));
}
void* imp_URL_URLByDeletingLastPathComponent(void* self, const char*) {
    if (!self) return self;
    auto* u = static_cast<BirUrlObj*>(self);
    auto* n = new BirUrlObj(*u);
    size_t slash = n->path.find_last_of('/');
    if (slash == 0) n->path = "/";
    else if (slash != std::string::npos) n->path.erase(slash);
    n->raw = "file://" + n->path;
    return n;
}

void* imp_Req_alloc(void* cls, const char*) {
    auto* r = new BirRequestObj();
    r->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_req_cls;
    return r;
}

void* imp_Req_initWithURL(void* self, const char*, void* url) {
    if (!self) return nullptr;
    static_cast<BirRequestObj*>(self)->url = static_cast<BirUrlObj*>(url);
    return self;
}

void* imp_Req_withURL(void* cls, const char*, void* url) {
    auto* r = new BirRequestObj();
    r->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_req_cls;
    r->url = static_cast<BirUrlObj*>(url);
    return r;
}

void* imp_MutReq_withURL(void* cls, const char*, void* url) {
    auto* r = new BirRequestObj();
    r->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_mut_req_cls;
    r->url = static_cast<BirUrlObj*>(url);
    return r;
}

void* imp_Req_url(void* self, const char*) { return self ? static_cast<BirRequestObj*>(self)->url : nullptr; }

void* imp_Req_HTTPMethod(void* self, const char*) {
    if (!self) return make_nsstr("GET");
    const auto* r = static_cast<BirRequestObj*>(self);
    return make_nsstr(r->method.empty() ? "GET" : r->method);
}

void imp_MutReq_setHTTPMethod(void* self, const char*, void* ns_method) {
    if (!self) return;
    auto* r = static_cast<BirRequestObj*>(self);
    const char* m = ns_method ? nsstring_to_cstr(ns_method) : "";
    r->method = (m && m[0] != '\0') ? std::string(m) : std::string("GET");
}

void* imp_Req_HTTPBody(void* self, const char*) {
    return self ? static_cast<BirRequestObj*>(self)->body : nullptr;
}

void imp_MutReq_setHTTPBody(void* self, const char*, void* ns_data) {
    if (!self) return;
    auto* r = static_cast<BirRequestObj*>(self);
    if (!ns_data) {
        r->body = nullptr;
        return;
    }
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    auto bytes_imp = reinterpret_cast<const void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(ns_data, "bytes"));
    auto len_imp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
        bir_objc_lookup_imp(ns_data, "length"));
    if (bytes_imp && len_imp) {
        len = static_cast<size_t>(len_imp(ns_data, "length"));
        ptr = static_cast<const uint8_t*>(bytes_imp(ns_data, "bytes"));
    } else {
        const auto* bd = static_cast<const BirDataObj*>(ns_data);
        ptr = bd->bytes.data();
        len = bd->bytes.size();
    }
    auto* body_copy = new BirDataObj();
    body_copy->hdr.isa = static_cast<ObjcClass*>(get_cls("NSData"));
    if (ptr && len > 0) {
        body_copy->bytes.assign(ptr, ptr + len);
    }
    r->body = body_copy;
}

void imp_MutReq_setValueForHeader(void* self, const char*, void* ns_value, void* ns_field) {
    if (!self || !ns_field) return;
    std::string field = nsstring_to_cstr(ns_field);
    if (field.empty()) return;
    std::string field_lo = ascii_lower(field);
    auto* r = static_cast<BirRequestObj*>(self);
    if (!ns_value) {
        r->headers.erase(
            std::remove_if(r->headers.begin(), r->headers.end(),
                           [&](const std::pair<std::string, std::string>& kv) {
                               return ascii_lower(kv.first) == field_lo;
                           }),
            r->headers.end());
        return;
    }
    std::string val = nsstring_to_cstr(ns_value);
    for (auto& kv : r->headers) {
        if (ascii_lower(kv.first) == field_lo) {
            kv.first = std::move(field);
            kv.second = std::move(val);
            return;
        }
    }
    r->headers.emplace_back(std::move(field), std::move(val));
}

void imp_MutReq_addValueForHeader(void* self, const char*, void* ns_value, void* ns_field) {
    if (!self || !ns_value || !ns_field) return;
    std::string field = nsstring_to_cstr(ns_field);
    if (field.empty()) return;
    std::string val = nsstring_to_cstr(ns_value);
    std::string field_lo = ascii_lower(field);
    auto* r = static_cast<BirRequestObj*>(self);
    for (auto& kv : r->headers) {
        if (ascii_lower(kv.first) == field_lo) {
            if (!kv.second.empty()) kv.second += ", ";
            kv.second += val;
            return;
        }
    }
    r->headers.emplace_back(std::move(field), std::move(val));
}

void* imp_Req_valueForHeader(void* self, const char*, void* ns_field) {
    if (!self || !ns_field) return nullptr;
    std::string field_lo = ascii_lower(nsstring_to_cstr(ns_field));
    const auto* r = static_cast<BirRequestObj*>(self);
    for (const auto& kv : r->headers) {
        if (ascii_lower(kv.first) == field_lo) {
            return make_nsstr(kv.second);
        }
    }
    return nullptr;
}

void* imp_Req_allHTTPHeaderFields(void* self, const char*) {
    auto* d = new BirDictObj();
    d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSDictionary"));
    d->hdr.kind = 5;
    if (self) {
        const auto* r = static_cast<BirRequestObj*>(self);
        for (const auto& kv : r->headers) {
            d->kv[kv.first] = make_nsstr(kv.second);
        }
    }
    return d;
}

// ---- NSHTTPURLResponse / NSURLSessionDataTask (真实 POSIX TCP HTTP/1.1 异步请求) ----
int64_t imp_Resp_statusCode(void* self, const char*) {
    return self ? static_cast<BirHttpResponseObj*>(self)->status_code : 0;
}

void* imp_Resp_url(void* self, const char*) {
    return self ? static_cast<BirHttpResponseObj*>(self)->url : nullptr;
}

void* imp_Resp_allHeaderFields(void* self, const char*) {
    auto* d = new BirDictObj();
    d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSDictionary"));
    d->hdr.kind = 5;
    if (self) {
        const auto* r = static_cast<BirHttpResponseObj*>(self);
        for (const auto& kv : r->headers) {
            d->kv[kv.first] = make_nsstr(kv.second);
        }
    }
    return d;
}

struct HttpWorkerContext {
    BirUrlObj* url_obj = nullptr;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path;
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
    void* completion_block = nullptr;
};

std::string build_http_wire_request(const HttpWorkerContext& ctx, bool is_https) {
    std::string req_target = ctx.path.empty() ? std::string("/") : ctx.path;
    size_t frag = req_target.find('#');
    if (frag != std::string::npos) {
        req_target.resize(frag);
        if (req_target.empty()) req_target = "/";
    }

    const std::string method = ctx.method.empty() ? std::string("GET") : ctx.method;
    std::string wire = method + " " + req_target + " HTTP/1.1\r\n";

    bool has_host = false;
    bool has_connection = false;
    bool has_user_agent = false;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    for (const auto& kv : ctx.headers) {
        std::string lo = ascii_lower(kv.first);
        if (lo == "host") has_host = true;
        else if (lo == "connection") has_connection = true;
        else if (lo == "user-agent") has_user_agent = true;
        else if (lo == "content-length") has_content_length = true;
        else if (lo == "transfer-encoding") has_transfer_encoding = true;
    }

    if (!has_host) {
        bool default_port = (is_https && ctx.port == 443) || (!is_https && ctx.port == 80);
        wire += "Host: ";
        wire += ctx.host;
        if (!default_port && ctx.port != 0) {
            char pbuf[16];
            snprintf(pbuf, sizeof(pbuf), ":%u", static_cast<unsigned>(ctx.port));
            wire += pbuf;
        }
        wire += "\r\n";
    }
    if (!has_connection) {
        wire += "Connection: close\r\n";
    }
    if (!has_user_agent) {
        wire += "User-Agent: BerryIOSWine/0.1\r\n";
    }

    for (const auto& kv : ctx.headers) {
        wire += kv.first;
        wire += ": ";
        wire += kv.second;
        wire += "\r\n";
    }

    std::string method_lo = ascii_lower(method);
    bool body_method = (method_lo == "post" || method_lo == "put" || method_lo == "patch");
    if (!has_content_length && !has_transfer_encoding && (!ctx.body.empty() || body_method)) {
        char clbuf[48];
        snprintf(clbuf, sizeof(clbuf), "Content-Length: %zu\r\n", ctx.body.size());
        wire += clbuf;
    }

    wire += "\r\n";
    if (!ctx.body.empty()) {
        wire.append(reinterpret_cast<const char*>(ctx.body.data()), ctx.body.size());
    }
    return wire;
}

bool transport_send_all(int fd, void* ssl, const DynamicOpenSsl* tls, const char* data, size_t len) {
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

ssize_t transport_recv_some(int fd, void* ssl, const DynamicOpenSsl* tls, char* buf, size_t cap) {
    if (ssl && tls) {
        int n = tls->SSL_read(ssl, buf, static_cast<int>(cap));
        return static_cast<ssize_t>(n);
    }
    while (true) {
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

void* http_worker_thread(void* arg) {
    auto* ctx = static_cast<HttpWorkerContext*>(arg);
    void* out_data = nullptr;
    void* out_resp = nullptr;
    void* out_err = nullptr;

    if (ctx && !ctx->host.empty()) {
        const bool is_https = (ascii_lower(ctx->scheme) == "https");
        const DynamicOpenSsl* tls = nullptr;
        bool tls_ready = true;
        if (is_https) {
            tls = &get_openssl();
            if (!tls->loaded) {
                tls_ready = false;
                out_err = make_nserror("NSURLErrorDomain", -1200);
            }
        }

        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned>(ctx->port));

        if (tls_ready && getaddrinfo(ctx->host.c_str(), port_str, &hints, &res) == 0 && res) {
            int fd = -1;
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

            if (fd >= 0) {
                void* ssl_ctx = nullptr;
                void* ssl = nullptr;
                bool conn_ok = true;

                if (is_https) {
                    const void* method = tls->TLS_client_method();
                    ssl_ctx = method ? tls->SSL_CTX_new(method) : nullptr;
                    ssl = ssl_ctx ? tls->SSL_new(ssl_ctx) : nullptr;
                    if (!ssl || tls->SSL_set_fd(ssl, fd) != 1) {
                        conn_ok = false;
                    } else {
                        if (!is_ip_literal(ctx->host)) {
                            (void)tls->SSL_ctrl(ssl,
                                                kSslCtrlSetTlsextHostname,
                                                kTlsextNametypeHostName,
                                                const_cast<char*>(ctx->host.c_str()));
                        }
                        if (tls->SSL_connect(ssl) != 1) {
                            conn_ok = false;
                        }
                    }
                    if (!conn_ok) {
                        out_err = make_nserror("NSURLErrorDomain", -1200);
                    }
                }

                if (conn_ok) {
                    std::string wire = build_http_wire_request(*ctx, is_https);
                    if (transport_send_all(fd, ssl, tls, wire.data(), wire.size())) {
                        std::string raw;
                        char buf[4096];
                        bool head_parsed = false;
                        size_t resp_start = 0;
                        size_t hdr_end = 0;
                        size_t delim_len = 0;
                        int code = 0;
                        std::unordered_map<std::string, std::string> resp_headers;
                        bool is_chunked = false;
                        bool has_cl = false;
                        size_t content_len = 0;
                        const bool is_head_req = (ascii_lower(ctx->method) == "head");

                        while (raw.size() < kMaxHttpResponseBytes) {
                            ssize_t n = transport_recv_some(fd, ssl, tls, buf, sizeof(buf));
                            if (n <= 0) break;
                            raw.append(buf, static_cast<size_t>(n));

                            if (!head_parsed &&
                                find_final_response_head(raw, resp_start, hdr_end, delim_len, code)) {
                                head_parsed = true;
                                parse_response_headers(raw, resp_start, hdr_end, resp_headers);
                                is_chunked = header_has_chunked_encoding(resp_headers);
                                has_cl = (!is_chunked) && parse_content_length_header(resp_headers, content_len);
                            }

                            if (head_parsed) {
                                size_t body_start = hdr_end + delim_len;
                                if (is_head_req || code == 204 || code == 304) {
                                    break;
                                }
                                if (has_cl && raw.size() >= body_start + content_len) {
                                    break;
                                }
                                if (is_chunked && raw.size() > body_start) {
                                    std::vector<uint8_t> probe;
                                    if (decode_chunked_body(
                                            reinterpret_cast<const uint8_t*>(raw.data() + body_start),
                                            raw.size() - body_start,
                                            probe,
                                            true)) {
                                        break;
                                    }
                                }
                            }
                        }

                        if (!head_parsed && !raw.empty()) {
                            (void)find_final_response_head(raw, resp_start, hdr_end, delim_len, code);
                            if (hdr_end > 0) {
                                head_parsed = true;
                                parse_response_headers(raw, resp_start, hdr_end, resp_headers);
                                is_chunked = header_has_chunked_encoding(resp_headers);
                                has_cl = (!is_chunked) && parse_content_length_header(resp_headers, content_len);
                            } else if (raw.rfind("HTTP/", 0) == 0) {
                                size_t sp = raw.find(' ');
                                if (sp != std::string::npos) code = atoi(raw.c_str() + sp + 1);
                            }
                        }

                        auto* resp = new BirHttpResponseObj();
                        resp->hdr.isa = g_resp_cls;
                        resp->status_code = code;
                        resp->url = ctx->url_obj;
                        resp->headers = std::move(resp_headers);
                        out_resp = resp;

                        auto* d = new BirDataObj();
                        d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSData"));
                        if (head_parsed && !is_head_req && code != 204 && code != 304) {
                            size_t body_start = hdr_end + delim_len;
                            const auto* body_ptr = reinterpret_cast<const uint8_t*>(raw.data() + body_start);
                            size_t body_len = (raw.size() > body_start) ? (raw.size() - body_start) : 0;
                            if (is_chunked) {
                                std::vector<uint8_t> decoded;
                                if (decode_chunked_body(body_ptr, body_len, decoded, false)) {
                                    d->bytes = std::move(decoded);
                                } else {
                                    d->bytes.assign(body_ptr, body_ptr + body_len);
                                }
                            } else {
                                if (has_cl && body_len > content_len) {
                                    body_len = content_len;
                                }
                                d->bytes.assign(body_ptr, body_ptr + body_len);
                            }
                        }
                        out_data = d;
                    } else {
                        out_err = make_nserror("NSURLErrorDomain", -1005);
                    }
                }

                if (ssl && tls) {
                    if (tls->SSL_shutdown) (void)tls->SSL_shutdown(ssl);
                    tls->SSL_free(ssl);
                }
                if (ssl_ctx && tls) {
                    tls->SSL_CTX_free(ssl_ctx);
                }
                close(fd);
            } else {
                out_err = make_nserror("NSURLErrorDomain", -1004);
            }
        } else if (tls_ready) {
            out_err = make_nserror("NSURLErrorDomain", -1003);
        }
    }

    if (ctx && ctx->completion_block) {
        invoke_completion_block(ctx->completion_block, out_data, out_resp, out_err);
        auto brel = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
        if (brel) brel(ctx->completion_block);
    }
    delete ctx;
    return nullptr;
}

void imp_Task_resume(void* self, const char*) {
    if (!self) return;
    auto* task = static_cast<BirDataTaskObj*>(self);
    auto* ctx = new HttpWorkerContext();
    if (task->req) {
        ctx->method = task->req->method.empty() ? std::string("GET") : task->req->method;
        ctx->headers = task->req->headers;
        if (task->req->body) {
            ctx->body = task->req->body->bytes;
        }
        if (task->req->url) {
            ctx->url_obj = task->req->url;
            ctx->scheme = task->req->url->scheme;
            ctx->host = task->req->url->host;
            ctx->port = task->req->url->port;
            ctx->path = task->req->url->path;
        }
    }
    ctx->completion_block = task->completion_block;
    task->completion_block = nullptr;

    pthread_t th{};
    if (pthread_create(&th, nullptr, http_worker_thread, ctx) == 0) pthread_detach(th);
    else http_worker_thread(ctx);
}

void* imp_Sess_shared(void*, const char*) { return g_shared_session; }

void* imp_Sess_dataTaskWithReq(void*, const char*, void* req, void* blk) {
    auto* t = new BirDataTaskObj();
    t->hdr.isa = g_task_cls;
    t->req = static_cast<BirRequestObj*>(req);
    auto blk_copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    t->completion_block = (blk && blk_copy) ? blk_copy(blk) : blk;
    return t;
}

void* imp_Sess_dataTaskWithURL(void* self, const char*, void* url, void* blk) {
    void* req = imp_Req_withURL(g_req_cls, "requestWithURL:", url);
    return imp_Sess_dataTaskWithReq(self, "dataTaskWithRequest:completionHandler:", req, blk);
}
void* imp_Sess_downloadTaskWithURL(void* self, const char*, void* url, void*) {
    (void)url;
    auto* t = new BirDataTaskObj();
    t->hdr.isa = g_task_cls;
    t->req = nullptr;
    t->completion_block = nullptr;
    return t;
}
void* imp_Sess_sessionWithCfg(void*, const char*, void*, void*, void*) {
    return g_shared_session;
}

} // namespace

extern "C" void bir_dispatch_drain_main_queue();
size_t runloop_pump_once() {
    uint64_t now = now_monotonic_ns();
    std::vector<BirTimerObj*> due;
    {
        std::lock_guard<std::mutex> lk(g_rl_mu);
        for (auto* t : g_timers) {
            if (t->valid && t->next_fire_ns <= now) due.push_back(t);
        }
    }
    for (auto* t : due) imp_Timer_fire(t, "fire");
    {
        std::lock_guard<std::mutex> lk(g_rl_mu);
        g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(),
                                      [](BirTimerObj* t) { return !t->valid; }),
                       g_timers.end());
    }
    bir_dispatch_drain_main_queue();
    return due.size();
}

void bir_schedule_block_after(double delay_sec, void* block) {
    if (!block) return;
    auto* t = new BirTimerObj();
    t->hdr.isa = g_timer_cls;
    t->interval_sec = delay_sec > 0.0 ? delay_sec : 0.001;
    t->next_fire_ns = now_monotonic_ns() + (uint64_t)(t->interval_sec * 1e9);
    auto copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    t->block = copy ? copy(block) : block;
    t->repeats = false;
    t->valid = true;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_timers.push_back(t);
}

void* bir_schedule_timer_block(double first_delay_sec, double interval_sec, void* block) {
    if (!block) return nullptr;
    auto* t = new BirTimerObj();
    t->hdr.isa = g_timer_cls;
    t->interval_sec = interval_sec > 0.0 ? interval_sec :
                      (first_delay_sec > 0.0 ? first_delay_sec : 0.001);
    t->next_fire_ns = now_monotonic_ns() +
                      (uint64_t)((first_delay_sec > 0.0 ? first_delay_sec : 0.001) * 1e9);
    auto copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    t->block = copy ? copy(block) : block;
    t->repeats = interval_sec > 0.0;
    t->valid = true;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_timers.push_back(t);
    return t;
}

void bir_cancel_timer_block(void* handle) {
    if (!handle) return;
    std::lock_guard<std::mutex> lk(g_rl_mu);
    auto* t = static_cast<BirTimerObj*>(handle);
    t->valid = false;
}

void register_network_and_runloop_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_timer_cls = objc_register_builtin_class("NSTimer", nsObj);
    objc_add_class_method(g_timer_cls, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
                          reinterpret_cast<void*>(imp_Timer_sched));
    objc_add_class_method(g_timer_cls, "scheduledTimerWithTimeInterval:repeats:block:",
                          reinterpret_cast<void*>(imp_Timer_sched_block));
    objc_add_instance_method(g_timer_cls, "fire", reinterpret_cast<void*>(imp_Timer_fire));
    objc_add_instance_method(g_timer_cls, "invalidate", reinterpret_cast<void*>(imp_Timer_invalidate));
    objc_add_instance_method(g_timer_cls, "isValid", reinterpret_cast<void*>(imp_Timer_isValid));

    g_runloop_cls = objc_register_builtin_class("NSRunLoop", nsObj);
    objc_add_class_method(g_runloop_cls, "mainRunLoop", reinterpret_cast<void*>(imp_RL_main));
    objc_add_class_method(g_runloop_cls, "currentRunLoop", reinterpret_cast<void*>(imp_RL_main));
    objc_add_instance_method(g_runloop_cls, "addTimer:forMode:", reinterpret_cast<void*>(imp_RL_addTimer));
    g_main_runloop = static_cast<ObjcObject*>(objc_alloc_object(g_runloop_cls));

    g_url_cls = objc_register_builtin_class("NSURL", nsObj);
    objc_add_class_method(g_url_cls, "URLWithString:", reinterpret_cast<void*>(imp_URL_withStr));
    objc_add_instance_method(g_url_cls, "absoluteString", reinterpret_cast<void*>(imp_URL_abs));
    objc_add_instance_method(g_url_cls, "scheme", reinterpret_cast<void*>(imp_URL_scheme));
    objc_add_instance_method(g_url_cls, "host", reinterpret_cast<void*>(imp_URL_host));
    objc_add_instance_method(g_url_cls, "path", reinterpret_cast<void*>(imp_URL_path));
    objc_add_class_method(g_url_cls, "fileURLWithPath:", reinterpret_cast<void*>(imp_URL_fileWithPath));
    objc_add_instance_method(g_url_cls, "URLByAppendingPathComponent:", reinterpret_cast<void*>(imp_URL_appendPath));
    objc_add_instance_method(g_url_cls, "checkResourceIsReachableAndReturnError:", reinterpret_cast<void*>(imp_URL_checkReachable));
    objc_add_instance_method(g_url_cls, "standardizedFileURL", reinterpret_cast<void*>(imp_URL_self));
    objc_add_instance_method(g_url_cls, "fileURL", reinterpret_cast<void*>(imp_URL_self));
    objc_add_instance_method(g_url_cls, "isFileURL", reinterpret_cast<void*>(imp_URL_self));
    objc_add_instance_method(g_url_cls, "pathExtension", reinterpret_cast<void*>(imp_URL_pathExtension));
    objc_add_instance_method(g_url_cls, "URLByDeletingPathExtension", reinterpret_cast<void*>(imp_URL_deletingPathExtension));
    objc_add_instance_method(g_url_cls, "lastPathComponent", reinterpret_cast<void*>(imp_URL_lastPathComponent));
    objc_add_instance_method(g_url_cls, "URLByDeletingLastPathComponent", reinterpret_cast<void*>(imp_URL_URLByDeletingLastPathComponent));

    g_req_cls = objc_register_builtin_class("NSURLRequest", nsObj);
    objc_add_class_method(g_req_cls, "alloc", reinterpret_cast<void*>(imp_Req_alloc));
    objc_add_class_method(g_req_cls, "requestWithURL:", reinterpret_cast<void*>(imp_Req_withURL));
    objc_add_instance_method(g_req_cls, "initWithURL:", reinterpret_cast<void*>(imp_Req_initWithURL));
    objc_add_instance_method(g_req_cls, "URL", reinterpret_cast<void*>(imp_Req_url));
    objc_add_instance_method(g_req_cls, "HTTPMethod", reinterpret_cast<void*>(imp_Req_HTTPMethod));
    objc_add_instance_method(g_req_cls, "HTTPBody", reinterpret_cast<void*>(imp_Req_HTTPBody));
    objc_add_instance_method(g_req_cls, "allHTTPHeaderFields",
                             reinterpret_cast<void*>(imp_Req_allHTTPHeaderFields));
    objc_add_instance_method(g_req_cls, "valueForHTTPHeaderField:",
                             reinterpret_cast<void*>(imp_Req_valueForHeader));

    g_mut_req_cls = objc_register_builtin_class("NSMutableURLRequest", g_req_cls);
    objc_add_class_method(g_mut_req_cls, "alloc", reinterpret_cast<void*>(imp_Req_alloc));
    objc_add_class_method(g_mut_req_cls, "requestWithURL:", reinterpret_cast<void*>(imp_MutReq_withURL));
    objc_add_instance_method(g_mut_req_cls, "setHTTPMethod:",
                             reinterpret_cast<void*>(imp_MutReq_setHTTPMethod));
    objc_add_instance_method(g_mut_req_cls, "HTTPMethod", reinterpret_cast<void*>(imp_Req_HTTPMethod));
    objc_add_instance_method(g_mut_req_cls, "setHTTPBody:",
                             reinterpret_cast<void*>(imp_MutReq_setHTTPBody));
    objc_add_instance_method(g_mut_req_cls, "HTTPBody", reinterpret_cast<void*>(imp_Req_HTTPBody));
    objc_add_instance_method(g_mut_req_cls, "setValue:forHTTPHeaderField:",
                             reinterpret_cast<void*>(imp_MutReq_setValueForHeader));
    objc_add_instance_method(g_mut_req_cls, "addValue:forHTTPHeaderField:",
                             reinterpret_cast<void*>(imp_MutReq_addValueForHeader));
    objc_add_instance_method(g_mut_req_cls, "allHTTPHeaderFields",
                             reinterpret_cast<void*>(imp_Req_allHTTPHeaderFields));

    g_resp_cls = objc_register_builtin_class("NSHTTPURLResponse", nsObj);
    objc_add_instance_method(g_resp_cls, "statusCode", reinterpret_cast<void*>(imp_Resp_statusCode));
    objc_add_instance_method(g_resp_cls, "allHeaderFields", reinterpret_cast<void*>(imp_Resp_allHeaderFields));
    objc_add_instance_method(g_resp_cls, "URL", reinterpret_cast<void*>(imp_Resp_url));

    g_task_cls = objc_register_builtin_class("NSURLSessionDataTask", nsObj);
    objc_add_instance_method(g_task_cls, "resume", reinterpret_cast<void*>(imp_Task_resume));

    g_sess_cls = objc_register_builtin_class("NSURLSession", nsObj);
    objc_add_class_method(g_sess_cls, "sharedSession", reinterpret_cast<void*>(imp_Sess_shared));
    objc_add_class_method(g_sess_cls, "sessionWithConfiguration:delegate:delegateQueue:", reinterpret_cast<void*>(imp_Sess_sessionWithCfg));
    objc_add_instance_method(g_sess_cls, "downloadTaskWithURL:completionHandler:", reinterpret_cast<void*>(imp_Sess_downloadTaskWithURL));
    objc_add_instance_method(g_sess_cls, "dataTaskWithURL:completionHandler:",
                             reinterpret_cast<void*>(imp_Sess_dataTaskWithURL));
    objc_add_instance_method(g_sess_cls, "dataTaskWithRequest:completionHandler:",
                             reinterpret_cast<void*>(imp_Sess_dataTaskWithReq));
    g_shared_session = static_cast<ObjcObject*>(objc_alloc_object(g_sess_cls));
}

} // namespace bir
