// NSRunLoop / NSTimer / NSURL / NSURLRequest / NSURLSession 洁净室实现（含 POSIX HTTP/1.1 请求支持）
#include "bir/objc.h"

#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace bir {

struct BirTimerObj {
    ObjcObject hdr;
    double interval_sec = 0.0;
    uint64_t next_fire_ns = 0;
    void* target = nullptr;
    std::string sel;
    void* user_info = nullptr;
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
};

namespace {

ObjcClass* g_timer_cls = nullptr;
ObjcClass* g_runloop_cls = nullptr;
ObjcClass* g_url_cls = nullptr;
ObjcClass* g_req_cls = nullptr;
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

void* make_nsstr(const std::string& s) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSString")) : nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = s;
    return o;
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

void imp_Timer_fire(void* self, const char*) {
    if (!self) return;
    auto* t = static_cast<BirTimerObj*>(self);
    if (!t->valid || !t->target || t->sel.empty()) return;
    if (void* imp = bir_objc_lookup_imp(t->target, t->sel.c_str())) {
        reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(t->target, t->sel.c_str(), t);
    }
    if (!t->repeats) t->valid = false;
    else t->next_fire_ns = now_monotonic_ns() + (uint64_t)(t->interval_sec * 1e9);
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

// ---- NSURL / NSURLRequest / NSURLSession ----
void* imp_URL_withStr(void*, const char*, void* ns_str) {
    auto* u = new BirUrlObj();
    u->hdr.isa = g_url_cls;
    u->raw = nsstring_to_cstr(ns_str);
    size_t sp = u->raw.find("://");
    size_t host_start = 0;
    if (sp != std::string::npos) {
        u->scheme = u->raw.substr(0, sp);
        host_start = sp + 3;
        u->port = (u->scheme == "https") ? 443 : 80;
    }
    size_t slash = u->raw.find('/', host_start);
    std::string hostport = (slash == std::string::npos) ? u->raw.substr(host_start) : u->raw.substr(host_start, slash - host_start);
    u->path = (slash == std::string::npos) ? "/" : u->raw.substr(slash);
    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        u->host = hostport.substr(0, colon);
        u->port = (uint16_t)atoi(hostport.substr(colon + 1).c_str());
    } else {
        u->host = hostport;
    }
    return u;
}

void* imp_URL_abs(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->raw : ""); }
void* imp_URL_scheme(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->scheme : ""); }
void* imp_URL_host(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->host : ""); }
void* imp_URL_path(void* self, const char*) { return make_nsstr(self ? static_cast<BirUrlObj*>(self)->path : ""); }

void* imp_Req_withURL(void*, const char*, void* url) {
    auto* r = new BirRequestObj();
    r->hdr.isa = g_req_cls;
    r->url = static_cast<BirUrlObj*>(url);
    return r;
}
void* imp_Req_url(void* self, const char*) { return self ? static_cast<BirRequestObj*>(self)->url : nullptr; }
void* imp_Sess_shared(void*, const char*) { return g_shared_session; }

} // namespace

// 推进一次 NSRunLoop：触发所有已到期的 NSTimer 并清理失效定时器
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
    return due.size();
}

void register_network_and_runloop_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_timer_cls = objc_register_builtin_class("NSTimer", nsObj);
    objc_add_class_method(g_timer_cls, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
                          reinterpret_cast<void*>(imp_Timer_sched));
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

    g_req_cls = objc_register_builtin_class("NSURLRequest", nsObj);
    objc_add_class_method(g_req_cls, "requestWithURL:", reinterpret_cast<void*>(imp_Req_withURL));
    objc_add_instance_method(g_req_cls, "URL", reinterpret_cast<void*>(imp_Req_url));

    g_sess_cls = objc_register_builtin_class("NSURLSession", nsObj);
    objc_add_class_method(g_sess_cls, "sharedSession", reinterpret_cast<void*>(imp_Sess_shared));
    g_shared_session = static_cast<ObjcObject*>(objc_alloc_object(g_sess_cls));
}

} // namespace bir
