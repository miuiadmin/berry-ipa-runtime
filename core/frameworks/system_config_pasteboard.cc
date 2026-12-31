// SystemConfiguration (SCNetworkReachability) + UIPasteboard + NSProcessInfo +
// NSOperationQueue + UIApplication URL 打开扩展洁净室实现
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>

namespace bir {

void invoke_block_void(void* blk);

namespace {

constexpr uint32_t kSCNetworkReachabilityFlagsReachable = 2u;
constexpr uint64_t kDefaultPhysicalMemoryBytes = 6ULL << 30;
constexpr const char* kDefaultOsVersionString = "Version 18.0 (Build 22A3354)";
constexpr const char* kDefaultProcessName = "BerryIOSApp";

// ---- ObjC / Apple Block 运行时辅助 ----

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

ObjcObject* alloc_singleton(ObjcClass* cls) {
    auto* obj = static_cast<ObjcObject*>(objc_alloc_object(cls));
    if (obj) obj->refcount = 1000000;
    return obj;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = get_cls("NSString");
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

void invoke_block_bool(void* blk, int success) {
    if (!blk) return;
    struct RawBoolBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, int);
    };
    auto* raw_blk = static_cast<RawBoolBlock*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, success);
    }
}

// ---- SystemConfiguration.framework: SCNetworkReachability ----

struct BirReachabilityObj {
    ObjcObject hdr;
    char nodename[256];
    uint8_t has_addr;
    uint8_t scheduled;
    void* callback;
    void* context_ptr;
    void* runloop;
    void* runloop_mode;
};

static_assert(sizeof(BirReachabilityObj) >= sizeof(ObjcObject),
              "BirReachabilityObj must start with ObjcObject header");
static_assert(std::is_trivially_destructible_v<BirReachabilityObj>,
              "BirReachabilityObj must be trivially destructible for CFRelease");

ObjcClass* g_reachability_cls = nullptr;

BirReachabilityObj* alloc_reachability() {
    auto* obj = static_cast<BirReachabilityObj*>(calloc(1, sizeof(BirReachabilityObj)));
    if (!obj) return nullptr;
    obj->hdr.isa = g_reachability_cls;
    obj->hdr.refcount = 1;
    obj->hdr.kind = 0;
    return obj;
}

void* sc_ReachabilityCreateWithName(void*, const char* nodename) {
    BirReachabilityObj* obj = alloc_reachability();
    if (!obj) return nullptr;
    if (nodename) {
        size_t len = strlen(nodename);
        if (len >= sizeof(obj->nodename)) len = sizeof(obj->nodename) - 1u;
        memcpy(obj->nodename, nodename, len);
        obj->nodename[len] = '\0';
    }
    return obj;
}

void* sc_ReachabilityCreateWithAddress(void*, const void* addr) {
    BirReachabilityObj* obj = alloc_reachability();
    if (!obj) return nullptr;
    obj->has_addr = addr ? 1u : 0u;
    return obj;
}

void* sc_ReachabilityCreateWithAddressPair(void*, const void* local_addr, const void* remote_addr) {
    BirReachabilityObj* obj = alloc_reachability();
    if (!obj) return nullptr;
    obj->has_addr = (local_addr || remote_addr) ? 1u : 0u;
    return obj;
}

int sc_ReachabilityGetFlags(void* target, uint32_t* flags) {
    if (!target || !flags) return 0;
    *flags = kSCNetworkReachabilityFlagsReachable;
    return 1;
}

int sc_ReachabilitySetCallback(void* target, void* callout, void* context) {
    if (!target) return 0;
    auto* obj = static_cast<BirReachabilityObj*>(target);
    obj->callback = callout;
    obj->context_ptr = context;
    return 1;
}

int sc_ReachabilityScheduleWithRunLoop(void* target, void* runloop, void* runloop_mode) {
    if (!target) return 0;
    auto* obj = static_cast<BirReachabilityObj*>(target);
    obj->scheduled = 1u;
    obj->runloop = runloop;
    obj->runloop_mode = runloop_mode;
    return 1;
}

int sc_ReachabilityUnscheduleFromRunLoop(void* target, void*, void*) {
    if (!target) return 0;
    auto* obj = static_cast<BirReachabilityObj*>(target);
    obj->scheduled = 0u;
    obj->runloop = nullptr;
    obj->runloop_mode = nullptr;
    return 1;
}

int sc_ReachabilitySetDispatchQueue(void* target, void* queue) {
    if (!target) return 0;
    auto* obj = static_cast<BirReachabilityObj*>(target);
    obj->scheduled = queue ? 1u : 0u;
    return 1;
}

uint64_t sc_ReachabilityGetTypeID() {
    return 0x53435245ull;
}

// ---- UIPasteboard ----

ObjcObject* g_general_pasteboard = nullptr;
std::mutex g_pb_mu;
std::string g_pb_text;
bool g_pb_has_text = false;

void* imp_UIPasteboard_generalPasteboard(void*, const char*) {
    return g_general_pasteboard;
}

void imp_UIPasteboard_setString(void*, const char*, void* ns_str) {
    std::lock_guard<std::mutex> lk(g_pb_mu);
    if (!ns_str) {
        g_pb_text.clear();
        g_pb_has_text = false;
        return;
    }
    const char* raw = nsstring_to_cstr(ns_str);
    g_pb_text = raw ? raw : "";
    g_pb_has_text = true;
}

void* imp_UIPasteboard_string(void*, const char*) {
    std::string copy;
    {
        std::lock_guard<std::mutex> lk(g_pb_mu);
        if (!g_pb_has_text) return nullptr;
        copy = g_pb_text;
    }
    return make_nsstring(copy);
}

int imp_UIPasteboard_hasStrings(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_pb_mu);
    return g_pb_has_text ? 1 : 0;
}

// ---- NSProcessInfo ----

ObjcObject* g_process_info = nullptr;
std::mutex g_proc_mu;
std::string g_process_name = kDefaultProcessName;

void* imp_NSProcessInfo_processInfo(void*, const char*) {
    return g_process_info;
}

void* imp_NSProcessInfo_osVersionString(void*, const char*) {
    return make_nsstring(kDefaultOsVersionString);
}

uint64_t imp_NSProcessInfo_processorCount(void*, const char*) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? static_cast<uint64_t>(n) : 1ull;
}

uint64_t imp_NSProcessInfo_physicalMemory(void*, const char*) {
    return kDefaultPhysicalMemoryBytes;
}

void* imp_NSProcessInfo_processName(void*, const char*) {
    std::string name;
    {
        std::lock_guard<std::mutex> lk(g_proc_mu);
        name = g_process_name;
    }
    return make_nsstring(name);
}

void imp_NSProcessInfo_setProcessName(void*, const char*, void* ns_str) {
    if (!ns_str) return;
    const char* raw = nsstring_to_cstr(ns_str);
    if (!raw) return;
    std::lock_guard<std::mutex> lk(g_proc_mu);
    g_process_name = raw;
}

int32_t imp_NSProcessInfo_processIdentifier(void*, const char*) {
    return static_cast<int32_t>(getpid());
}

// ---- NSOperationQueue ----

struct BirOperationQueueObj {
    ObjcObject hdr;
    int64_t max_concurrent_ops;
    std::atomic<int64_t> op_count;
    std::atomic<uint8_t> cancelled;
};

static_assert(sizeof(BirOperationQueueObj) >= sizeof(ObjcObject),
              "BirOperationQueueObj must start with ObjcObject header");
static_assert(std::is_trivially_destructible_v<BirOperationQueueObj>,
              "BirOperationQueueObj must be trivially destructible");

BirOperationQueueObj* g_main_op_queue = nullptr;

BirOperationQueueObj* alloc_op_queue(ObjcClass* cls, int64_t max_concurrent, bool immortal) {
    auto* q = static_cast<BirOperationQueueObj*>(calloc(1, sizeof(BirOperationQueueObj)));
    if (!q) return nullptr;
    q->hdr.isa = cls;
    q->hdr.refcount = immortal ? 1000000 : 1;
    q->hdr.kind = 0;
    q->max_concurrent_ops = max_concurrent;
    q->op_count.store(0, std::memory_order_relaxed);
    q->cancelled.store(0, std::memory_order_relaxed);
    return q;
}

void* imp_OpQueue_mainQueue(void*, const char*) {
    return g_main_op_queue;
}

void* imp_OpQueue_alloc(void* cls, const char*) {
    return alloc_op_queue(static_cast<ObjcClass*>(cls), -1, false);
}

void* imp_OpQueue_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* q = static_cast<BirOperationQueueObj*>(self);
    if (q != g_main_op_queue) {
        q->max_concurrent_ops = -1;
    }
    q->op_count.store(0, std::memory_order_relaxed);
    q->cancelled.store(0, std::memory_order_relaxed);
    return self;
}

void imp_OpQueue_addOperationWithBlock(void* self, const char*, void* block) {
    if (!block) return;
    auto* q = static_cast<BirOperationQueueObj*>(self);
    if (q) q->op_count.fetch_add(1, std::memory_order_acq_rel);
    invoke_block_void(block);
    if (q) q->op_count.fetch_sub(1, std::memory_order_acq_rel);
}

void imp_OpQueue_setMaxConcurrent(void* self, const char*, int64_t max_ops) {
    if (!self) return;
    static_cast<BirOperationQueueObj*>(self)->max_concurrent_ops = max_ops;
}

int64_t imp_OpQueue_maxConcurrent(void* self, const char*) {
    if (!self) return -1;
    return static_cast<BirOperationQueueObj*>(self)->max_concurrent_ops;
}

void imp_OpQueue_cancelAllOperations(void* self, const char*) {
    if (!self) return;
    static_cast<BirOperationQueueObj*>(self)->cancelled.store(1, std::memory_order_release);
}

uint64_t imp_OpQueue_operationCount(void* self, const char*) {
    if (!self) return 0u;
    int64_t count = static_cast<BirOperationQueueObj*>(self)->op_count.load(std::memory_order_acquire);
    return (count > 0) ? static_cast<uint64_t>(count) : 0ull;
}

void imp_OpQueue_waitUntilFinished(void*, const char*) {}

// ---- UIApplication URL 打开扩展 ----

int imp_UIApp_canOpenURL(void*, const char*, void*) {
    return 1;
}

int imp_UIApp_openURL(void*, const char*, void*) {
    return 1;
}

void imp_UIApp_openURLOptionsCompletion(void*, const char*, void*, void*, void* completion_blk) {
    if (completion_blk) {
        invoke_block_bool(completion_blk, 1);
    }
}

} // namespace

void register_sysconfig_and_ops_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // SCNetworkReachability (CFType toll-free object class)
    g_reachability_cls = objc_register_builtin_class(
        "SCNetworkReachability", nsObj, sizeof(BirReachabilityObj) - sizeof(ObjcObject));

    // UIPasteboard
    auto* pb_cls = objc_register_builtin_class("UIPasteboard", nsObj);
    objc_add_class_method(pb_cls, "generalPasteboard",
                          reinterpret_cast<void*>(imp_UIPasteboard_generalPasteboard));
    objc_add_instance_method(pb_cls, "setString:",
                             reinterpret_cast<void*>(imp_UIPasteboard_setString));
    objc_add_instance_method(pb_cls, "string",
                             reinterpret_cast<void*>(imp_UIPasteboard_string));
    objc_add_instance_method(pb_cls, "hasStrings",
                             reinterpret_cast<void*>(imp_UIPasteboard_hasStrings));
    if (!g_general_pasteboard) g_general_pasteboard = alloc_singleton(pb_cls);

    // NSProcessInfo
    auto* pi_cls = objc_register_builtin_class("NSProcessInfo", nsObj);
    objc_add_class_method(pi_cls, "processInfo",
                          reinterpret_cast<void*>(imp_NSProcessInfo_processInfo));
    objc_add_instance_method(pi_cls, "operatingSystemVersionString",
                             reinterpret_cast<void*>(imp_NSProcessInfo_osVersionString));
    objc_add_instance_method(pi_cls, "processorCount",
                             reinterpret_cast<void*>(imp_NSProcessInfo_processorCount));
    objc_add_instance_method(pi_cls, "activeProcessorCount",
                             reinterpret_cast<void*>(imp_NSProcessInfo_processorCount));
    objc_add_instance_method(pi_cls, "physicalMemory",
                             reinterpret_cast<void*>(imp_NSProcessInfo_physicalMemory));
    objc_add_instance_method(pi_cls, "processName",
                             reinterpret_cast<void*>(imp_NSProcessInfo_processName));
    objc_add_instance_method(pi_cls, "setProcessName:",
                             reinterpret_cast<void*>(imp_NSProcessInfo_setProcessName));
    objc_add_instance_method(pi_cls, "processIdentifier",
                             reinterpret_cast<void*>(imp_NSProcessInfo_processIdentifier));
    if (!g_process_info) g_process_info = alloc_singleton(pi_cls);

    // NSOperationQueue
    auto* oq_cls = objc_register_builtin_class(
        "NSOperationQueue", nsObj, sizeof(BirOperationQueueObj) - sizeof(ObjcObject));
    objc_add_class_method(oq_cls, "mainQueue",
                          reinterpret_cast<void*>(imp_OpQueue_mainQueue));
    objc_add_class_method(oq_cls, "currentQueue",
                          reinterpret_cast<void*>(imp_OpQueue_mainQueue));
    objc_add_class_method(oq_cls, "alloc",
                          reinterpret_cast<void*>(imp_OpQueue_alloc));
    objc_add_instance_method(oq_cls, "init",
                             reinterpret_cast<void*>(imp_OpQueue_init));
    objc_add_instance_method(oq_cls, "addOperationWithBlock:",
                             reinterpret_cast<void*>(imp_OpQueue_addOperationWithBlock));
    objc_add_instance_method(oq_cls, "setMaxConcurrentOperationCount:",
                             reinterpret_cast<void*>(imp_OpQueue_setMaxConcurrent));
    objc_add_instance_method(oq_cls, "maxConcurrentOperationCount",
                             reinterpret_cast<void*>(imp_OpQueue_maxConcurrent));
    objc_add_instance_method(oq_cls, "cancelAllOperations",
                             reinterpret_cast<void*>(imp_OpQueue_cancelAllOperations));
    objc_add_instance_method(oq_cls, "operationCount",
                             reinterpret_cast<void*>(imp_OpQueue_operationCount));
    objc_add_instance_method(oq_cls, "waitUntilAllOperationsAreFinished",
                             reinterpret_cast<void*>(imp_OpQueue_waitUntilFinished));
    if (!g_main_op_queue) g_main_op_queue = alloc_op_queue(oq_cls, 1, true);

    // UIApplication URL 打开方法挂载
    ObjcClass* app_cls = get_cls("UIApplication");
    if (!app_cls) {
        auto* resp = objc_register_builtin_class("UIResponder", nsObj);
        app_cls = objc_register_builtin_class("UIApplication", resp);
    }
    objc_add_instance_method(app_cls, "canOpenURL:",
                             reinterpret_cast<void*>(imp_UIApp_canOpenURL));
    objc_add_instance_method(app_cls, "openURL:",
                             reinterpret_cast<void*>(imp_UIApp_openURL));
    objc_add_instance_method(app_cls, "openURL:options:completionHandler:",
                             reinterpret_cast<void*>(imp_UIApp_openURLOptionsCompletion));
}

} // namespace bir

extern "C" void* bir_resolve_sysconfig_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (strcmp(s, "SCNetworkReachabilityCreateWithName") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityCreateWithName);
    if (strcmp(s, "SCNetworkReachabilityCreateWithAddress") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityCreateWithAddress);
    if (strcmp(s, "SCNetworkReachabilityCreateWithAddressPair") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityCreateWithAddressPair);
    if (strcmp(s, "SCNetworkReachabilityGetFlags") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityGetFlags);
    if (strcmp(s, "SCNetworkReachabilitySetCallback") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilitySetCallback);
    if (strcmp(s, "SCNetworkReachabilityScheduleWithRunLoop") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityScheduleWithRunLoop);
    if (strcmp(s, "SCNetworkReachabilityUnscheduleFromRunLoop") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityUnscheduleFromRunLoop);
    if (strcmp(s, "SCNetworkReachabilitySetDispatchQueue") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilitySetDispatchQueue);
    if (strcmp(s, "SCNetworkReachabilityGetTypeID") == 0)
        return reinterpret_cast<void*>(bir::sc_ReachabilityGetTypeID);
    return nullptr;
}
