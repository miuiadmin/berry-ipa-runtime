#include "bir/diag.h"
// Objective-C 2.0 异常 ABI、@synchronized 每对象递归互斥锁表、NSException 与 NSArray 快速枚举
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace bir {

// 与 core/frameworks/foundation.cc 及 foundation_ext.cc 中 BirArrayObj 内存布局完全一致
struct BirArrayObj {
    ObjcObject         hdr;
    std::vector<void*> items;
};

// Apple <Foundation/NSEnumerator.h> NSFastEnumerationState ABI 精确布局
struct NSFastEnumerationState {
    unsigned long  state;
    void**         itemsPtr;
    unsigned long* mutationsPtr;
    unsigned long  extra[5];
};

static_assert(std::is_standard_layout_v<NSFastEnumerationState>,
              "NSFastEnumerationState must be standard-layout");
static_assert(offsetof(NSFastEnumerationState, state) == 0,
              "NSFastEnumerationState::state must be at offset 0");

namespace {

// ============================================================================
// 公共辅助：堆对象校验、安全 ARC 转发、NSString 构造
// ============================================================================

constexpr uintptr_t kTaggedPointerTopBit = static_cast<uintptr_t>(1) << 63;

inline bool is_heap_objc_object(const void* obj) {
    if (!obj) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    // Android bionic/scudo 堆指针带顶字节 0xB4 标签（bit63=1），属于真实堆对象；
    // 仅以低位标记判定 tagged pointer。
    (void)kTaggedPointerTopBit;
    if ((bits & 0x7u) != 0u) {
        return false;
    }
    return bits >= 0x10000u;
}

inline bool is_constant_string_obj(const void* obj) {
    if (!is_heap_objc_object(obj)) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    ObjcClass* c = objc_class_from_pointer(h->isa);
    return c && c->name == "NSConstantString";
}

inline void* rt_retain(void* obj) {
    if (!is_heap_objc_object(obj) || is_constant_string_obj(obj)) return obj;
    using RetainFn = void* (*)(void*);
    auto fn = reinterpret_cast<RetainFn>(bir_resolve_objc_symbol("objc_retain"));
    return fn ? fn(obj) : obj;
}

inline void rt_release(void* obj) {
    if (!is_heap_objc_object(obj) || is_constant_string_obj(obj)) return;
    using ReleaseFn = void (*)(void*);
    auto fn = reinterpret_cast<ReleaseFn>(bir_resolve_objc_symbol("objc_release"));
    if (fn) fn(obj);
}

inline ObjcClass* rt_get_class(const char* name) {
    if (!name) return nullptr;
    using GetClassFn = void* (*)(const char*);
    auto fn = reinterpret_cast<GetClassFn>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = rt_get_class("NSString");
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

// ============================================================================
// 第一部分：@synchronized(obj) 每对象线程安全递归互斥锁表
// ============================================================================

constexpr int kObjcSyncSuccess               = 0;
constexpr int kObjcSyncNotOwningThreadError  = -1;

struct SyncSlot {
    std::recursive_mutex mutex;
    std::thread::id      owner{};
    size_t               lock_count   = 0; // 由本槽 mutex 保护
    size_t               active_users = 0; // 由 g_sync_table_mu 保护
};

std::mutex                                               g_sync_table_mu;
std::unordered_map<const void*, std::shared_ptr<SyncSlot>> g_sync_table;

int rt_objc_sync_enter(void* obj) {
    if (!obj) return kObjcSyncSuccess;

    std::shared_ptr<SyncSlot> slot;
    {
        std::lock_guard<std::mutex> lk(g_sync_table_mu);
        auto it = g_sync_table.find(obj);
        if (it == g_sync_table.end()) {
            slot = std::make_shared<SyncSlot>();
            g_sync_table.emplace(obj, slot);
        } else {
            slot = it->second;
        }
        slot->active_users++;
    }

    // 严禁在持有 g_sync_table_mu 时阻塞等待对象锁，杜绝锁序反转死锁
    slot->mutex.lock();
    slot->owner = std::this_thread::get_id();
    slot->lock_count++;
    return kObjcSyncSuccess;
}

int rt_objc_sync_exit(void* obj) {
    if (!obj) return kObjcSyncSuccess;

    std::shared_ptr<SyncSlot> slot;
    {
        std::lock_guard<std::mutex> lk(g_sync_table_mu);
        auto it = g_sync_table.find(obj);
        if (it == g_sync_table.end()) {
            return kObjcSyncNotOwningThreadError;
        }
        slot = it->second;
    }

    // 若其他线程持有该对象锁，try_lock 立刻返回 false，安全报告非持有线程错误
    if (!slot->mutex.try_lock()) {
        return kObjcSyncNotOwningThreadError;
    }

    const std::thread::id self_tid = std::this_thread::get_id();
    if (slot->lock_count == 0 || slot->owner != self_tid) {
        slot->mutex.unlock();
        return kObjcSyncNotOwningThreadError;
    }

    slot->lock_count--;
    if (slot->lock_count == 0) {
        slot->owner = std::thread::id{};
    }

    // 先释放本次 try_lock，再释放配对 objc_sync_enter 持有的那一层递归锁
    slot->mutex.unlock();
    slot->mutex.unlock();

    {
        std::lock_guard<std::mutex> lk(g_sync_table_mu);
        if (slot->active_users > 0) {
            slot->active_users--;
        }
        if (slot->active_users == 0) {
            auto it = g_sync_table.find(obj);
            if (it != g_sync_table.end() && it->second.get() == slot.get()) {
                g_sync_table.erase(it);
            }
        }
    }

    return kObjcSyncSuccess;
}

// ============================================================================
// 第二部分：NSException 对象模型与 Objective-C 异常 ABI
// ============================================================================

// 采用标准布局 POD + calloc 分配，确保与 objc_runtime.cc darwin_objc_release 的 free() 完全匹配
struct BirExceptionObj {
    ObjcObject hdr;
    void*      name;
    void*      reason;
    void*      userInfo;
};

static_assert(std::is_standard_layout_v<BirExceptionObj>,
              "BirExceptionObj must be standard-layout");
static_assert(offsetof(BirExceptionObj, hdr) == 0,
              "BirExceptionObj::hdr must be at offset 0");

ObjcClass* g_nsexception_cls = nullptr;

using NSUncaughtExceptionHandlerFn    = void (*)(void*);
using ObjcEnumerationMutationHandler  = void (*)(void*);
using ObjcExceptionPreprocessorFn     = void* (*)(void*);

std::atomic<NSUncaughtExceptionHandlerFn>   g_uncaught_handler{nullptr};
std::atomic<ObjcEnumerationMutationHandler> g_enum_mutation_handler{nullptr};
std::atomic<ObjcExceptionPreprocessorFn>    g_exc_preprocessor{nullptr};

// 使用平凡 POD thread_local，避免 Android Bionic 下非平凡 TLS 析构依赖
constexpr size_t kMaxCatchDepth = 32;
struct ThreadExceptionState {
    void*  last_thrown = nullptr;
    void*  catch_stack[kMaxCatchDepth]{};
    size_t catch_depth         = 0;
    bool   in_uncaught_handler = false;
};

thread_local ThreadExceptionState g_tls_exc{};

bool is_nsexception_instance(const void* obj) {
    if (!is_heap_objc_object(obj) || !g_nsexception_cls) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    for (const ObjcClass* c = objc_class_from_pointer(h->isa); c; c = c->superclass) {
        if (c == g_nsexception_cls || c->name == "NSException") {
            return true;
        }
        if (c->superclass == c) break;
    }
    return false;
}

void log_exception_diagnostic(void* exc) {
    if (!exc) {
        fprintf(stderr, "[bir][objc_exception] thrown <nil>\n");
        fflush(stderr);
        return;
    }
    if (is_nsexception_instance(exc)) {
        const auto* ex = static_cast<const BirExceptionObj*>(exc);
        ObjcClass* exc_cls = objc_class_from_pointer(ex->hdr.isa);
        const char* cls_name = (exc_cls && !exc_cls->name.empty())
                                   ? exc_cls->name.c_str()
                                   : "NSException";
        const char* nm  = ex->name   ? nsstring_to_cstr(ex->name)   : "<nil>";
        const char* rsn = ex->reason ? nsstring_to_cstr(ex->reason) : "<nil>";
        fprintf(stderr,
                "[bir][objc_exception] %s: name='%s' reason='%s' userInfo=%p\n",
                cls_name, nm, rsn, ex->userInfo);
        fflush(stderr);
        return;
    }
    if (is_heap_objc_object(exc)) {
        const auto* h = static_cast<const ObjcObject*>(exc);
        ObjcClass* thrown_cls = objc_class_from_pointer(h->isa);
        const char* cls_name = (thrown_cls && !thrown_cls->name.empty()) ? thrown_cls->name.c_str() : "<unknown>";
        fprintf(stderr, "[bir][objc_exception] thrown object <%s: %p>\n", cls_name, exc);
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[bir][objc_exception] thrown raw pointer %p\n", exc);
    fflush(stderr);
}

void* imp_NSException_alloc(void* cls_ptr, const char*) {
    ObjcClass* cls = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : g_nsexception_cls;
    const size_t base_sz  = sizeof(BirExceptionObj);
    const size_t cls_sz   = sizeof(ObjcObject) + (cls ? cls->extra_bytes : 0u);
    const size_t alloc_sz = std::max(base_sz, cls_sz);
    auto* ex = static_cast<BirExceptionObj*>(calloc(1, alloc_sz));
    if (!ex) return nullptr;
    ex->hdr.isa      = cls;
    ex->hdr.refcount = 1;
    ex->hdr.kind     = 0;
    return ex;
}

void* imp_NSException_initWithName(void* self,
                                   const char*,
                                   void* name,
                                   void* reason,
                                   void* userInfo) {
    if (!self) return nullptr;
    auto* ex = static_cast<BirExceptionObj*>(self);
    void* old_name = ex->name;
    void* old_rsn  = ex->reason;
    void* old_info = ex->userInfo;

    ex->name     = rt_retain(name);
    ex->reason   = rt_retain(reason);
    ex->userInfo = rt_retain(userInfo);

    if (old_name) rt_release(old_name);
    if (old_rsn)  rt_release(old_rsn);
    if (old_info) rt_release(old_info);
    return self;
}

void* imp_NSException_withName(void* cls,
                               const char*,
                               void* name,
                               void* reason,
                               void* userInfo) {
    void* obj = imp_NSException_alloc(cls, "alloc");
    return imp_NSException_initWithName(
        obj, "initWithName:reason:userInfo:", name, reason, userInfo);
}

void* imp_NSException_name(void* self, const char*) {
    return self ? static_cast<BirExceptionObj*>(self)->name : nullptr;
}

void* imp_NSException_reason(void* self, const char*) {
    return self ? static_cast<BirExceptionObj*>(self)->reason : nullptr;
}

void* imp_NSException_userInfo(void* self, const char*) {
    return self ? static_cast<BirExceptionObj*>(self)->userInfo : nullptr;
}

void* imp_NSException_description(void* self, const char*) {
    if (!self) return nullptr;
    const auto* ex = static_cast<const BirExceptionObj*>(self);
    if (ex->reason) return ex->reason;
    if (ex->name)   return ex->name;
    return make_nsstring("NSException");
}

void rt_NSSetUncaughtExceptionHandler(NSUncaughtExceptionHandlerFn handler) {
    g_uncaught_handler.store(handler, std::memory_order_release);
}

NSUncaughtExceptionHandlerFn rt_NSGetUncaughtExceptionHandler() {
    return g_uncaught_handler.load(std::memory_order_acquire);
}

void rt_objc_setEnumerationMutationHandler(ObjcEnumerationMutationHandler handler) {
    g_enum_mutation_handler.store(handler, std::memory_order_release);
}

ObjcExceptionPreprocessorFn rt_objc_setExceptionPreprocessor(ObjcExceptionPreprocessorFn fn) {
    return g_exc_preprocessor.exchange(fn, std::memory_order_acq_rel);
}

void rt_objc_exception_throw(void* exc) {
    if (ObjcExceptionPreprocessorFn pre = g_exc_preprocessor.load(std::memory_order_acquire)) {
        exc = pre(exc);
    }

    g_tls_exc.last_thrown = exc;
    log_exception_diagnostic(exc);

    if (NSUncaughtExceptionHandlerFn handler = g_uncaught_handler.load(std::memory_order_acquire)) {
        if (!g_tls_exc.in_uncaught_handler) {
            g_tls_exc.in_uncaught_handler = true;
            handler(exc);
            g_tls_exc.in_uncaught_handler = false;
        }
    }
}

void imp_NSException_raise(void* self, const char*) {
    rt_objc_exception_throw(self);
}

void imp_NSException_raiseFormat(void* cls, const char*, void* name, void* format) {
    void* ex = imp_NSException_withName(
        cls, "exceptionWithName:reason:userInfo:", name, format, nullptr);
    rt_objc_exception_throw(ex);
}

void* rt_objc_begin_catch(void* exc_buf) {
    void* caught = exc_buf ? exc_buf : g_tls_exc.last_thrown;
    if (caught) {
        rt_retain(caught);
    }
    if (g_tls_exc.catch_depth < kMaxCatchDepth) {
        g_tls_exc.catch_stack[g_tls_exc.catch_depth++] = caught;
    }
    return caught;
}

void rt_objc_end_catch() {
    if (g_tls_exc.catch_depth == 0) return;
    void* caught = g_tls_exc.catch_stack[--g_tls_exc.catch_depth];
    g_tls_exc.catch_stack[g_tls_exc.catch_depth] = nullptr;
    if (caught) {
        rt_release(caught);
    }
}

void rt_objc_exception_rethrow() {
    void* active = (g_tls_exc.catch_depth > 0)
                       ? g_tls_exc.catch_stack[g_tls_exc.catch_depth - 1]
                       : g_tls_exc.last_thrown;
    rt_objc_exception_throw(active);
}

void rt_objc_enumerationMutation(void* obj) {
    if (ObjcEnumerationMutationHandler h = g_enum_mutation_handler.load(std::memory_order_acquire)) {
        h(obj);
        return;
    }

    const char* cls_name = "Collection";
    if (is_heap_objc_object(obj)) {
        const auto* hdr = static_cast<const ObjcObject*>(obj);
        ObjcClass* coll_cls = objc_class_from_pointer(hdr->isa);
        if (coll_cls && !coll_cls->name.empty()) {
            cls_name = coll_cls->name.c_str();
        }
    }

    char reason_buf[192];
    snprintf(reason_buf,
             sizeof(reason_buf),
             "Collection <%s: %p> was mutated while being enumerated.",
             cls_name,
             obj);

    if (g_nsexception_cls) {
        void* nm  = make_nsstring("NSGenericException");
        void* rsn = make_nsstring(reason_buf);
        void* ex  = imp_NSException_withName(
            g_nsexception_cls, "exceptionWithName:reason:userInfo:", nm, rsn, nullptr);
        if (nm)  rt_release(nm);
        if (rsn) rt_release(rsn);
        rt_objc_exception_throw(ex);
        return;
    }

    fprintf(stderr, "[bir][objc_exception] %s\n", reason_buf);
    fflush(stderr);
    rt_objc_exception_throw(obj);
}

int rt_objc_exception_match(void* cls, void* exc) {
    if (!cls || !is_heap_objc_object(exc)) return 0;
    const auto* target = static_cast<const ObjcClass*>(cls);
    const auto* hdr    = static_cast<const ObjcObject*>(exc);
    for (const ObjcClass* c = objc_class_from_pointer(hdr->isa); c; c = c->superclass) {
        if (c == target) return 1;
        if (c->superclass == c) break;
    }
    return 0;
}

// ============================================================================
// 第三部分：NSArray 原生快速枚举 (-countByEnumeratingWithState:objects:count:)
// ============================================================================

unsigned long imp_NSArray_countByEnumerating(void* self,
                                             const char*,
                                             NSFastEnumerationState* state,
                                             void** stackbuf,
                                             unsigned long len) {
    if (!self || !state) return 0ul;

    auto* arr          = static_cast<BirArrayObj*>(self);
    const size_t total = arr->items.size();
    for (size_t i = 0; i < total; ++i) {
        void* item = arr->items[i];
        const uintptr_t ftop = reinterpret_cast<uintptr_t>(item) >> 48;
        if (item && ftop != 0u && ftop != 0xb400u) {
            ObjcClass* oc = objc_class_from_pointer(static_cast<ObjcObject*>(self)->isa);
            bir_diag_log(BIR_DIAG_WARN, "arr", "enum-susp self=%p cls=%s count=%zu idx=%zu item=%p top=%llx",
                         self, oc ? oc->name.c_str() : "?", total, i, item,
                         (unsigned long long)ftop);
            break;
        }
    }

    // mutationsPtr 指向调用方栈上 state->extra[0]：无全局共享状态、多线程安全，
    // 且若批次间数组长度发生变化会自然触发 Xcode 生成循环里的 objc_enumerationMutation 检查。
    state->extra[0]     = static_cast<unsigned long>(total);
    state->mutationsPtr = &state->extra[0];

    const size_t offset = static_cast<size_t>(state->state);
    if (offset >= total || len == 0ul) {
        state->itemsPtr = stackbuf;
        return 0ul;
    }

    const size_t remaining = total - offset;
    const size_t batch     = std::min(remaining, static_cast<size_t>(len));

    if (stackbuf) {
        for (size_t i = 0; i < batch; ++i) {
            stackbuf[i] = arr->items[offset + i];
        }
        state->itemsPtr = stackbuf;
    } else {
        state->itemsPtr = arr->items.data() + offset;
    }

    state->state = static_cast<unsigned long>(offset + batch);
    return static_cast<unsigned long>(batch);
}

} // namespace

void register_objc_exceptions_and_fast_enum() {
    ObjcClass* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // 1. 注册 NSException（NSObject 子类）
    constexpr size_t kExcExtra = sizeof(BirExceptionObj) - sizeof(ObjcObject);
    g_nsexception_cls = objc_register_builtin_class("NSException", nsObj, kExcExtra);
    objc_add_class_method(
        g_nsexception_cls, "alloc", reinterpret_cast<void*>(imp_NSException_alloc));
    objc_add_class_method(g_nsexception_cls,
                          "exceptionWithName:reason:userInfo:",
                          reinterpret_cast<void*>(imp_NSException_withName));
    objc_add_class_method(
        g_nsexception_cls, "raise:format:", reinterpret_cast<void*>(imp_NSException_raiseFormat));
    objc_add_instance_method(g_nsexception_cls,
                             "initWithName:reason:userInfo:",
                             reinterpret_cast<void*>(imp_NSException_initWithName));
    objc_add_instance_method(
        g_nsexception_cls, "name", reinterpret_cast<void*>(imp_NSException_name));
    objc_add_instance_method(
        g_nsexception_cls, "reason", reinterpret_cast<void*>(imp_NSException_reason));
    objc_add_instance_method(
        g_nsexception_cls, "userInfo", reinterpret_cast<void*>(imp_NSException_userInfo));
    objc_add_instance_method(
        g_nsexception_cls, "description", reinterpret_cast<void*>(imp_NSException_description));
    objc_add_instance_method(
        g_nsexception_cls, "raise", reinterpret_cast<void*>(imp_NSException_raise));

    // 2. 为 NSArray 挂接真实 NSFastEnumeration 方法（NSMutableArray 自动继承）
    ObjcClass* nsArr = objc_register_builtin_class("NSArray", nsObj);
    objc_add_instance_method(nsArr,
                             "countByEnumeratingWithState:objects:count:",
                             reinterpret_cast<void*>(imp_NSArray_countByEnumerating));
}

} // namespace bir

extern "C" void* bir_resolve_objc_exc_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // @synchronized(obj) 每对象递归互斥锁
    if (strcmp(s, "objc_sync_enter") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_sync_enter);
    if (strcmp(s, "objc_sync_exit") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_sync_exit);

    // Objective-C 异常 ABI 与未捕获异常处理
    if (strcmp(s, "objc_exception_throw") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_exception_throw);
    if (strcmp(s, "objc_begin_catch") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_begin_catch);
    if (strcmp(s, "objc_end_catch") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_end_catch);
    if (strcmp(s, "objc_exception_rethrow") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_exception_rethrow);
    if (strcmp(s, "objc_enumerationMutation") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_enumerationMutation);
    if (strcmp(s, "NSSetUncaughtExceptionHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_NSSetUncaughtExceptionHandler);
    if (strcmp(s, "NSGetUncaughtExceptionHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_NSGetUncaughtExceptionHandler);

    // 辅助 ObjC 异常 ABI 钩子
    if (strcmp(s, "objc_setEnumerationMutationHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_setEnumerationMutationHandler);
    if (strcmp(s, "objc_setExceptionPreprocessor") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_setExceptionPreprocessor);
    if (strcmp(s, "objc_exception_match") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_exception_match);

    return nullptr;
}
