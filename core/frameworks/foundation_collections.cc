#include "bir/diag.h"
// Foundation Collections, Synchronization, Threading, CharacterSet & Rich NSString 洁净室实现：
// - NSSet / NSMutableSet（NSString 按值去重，其余对象按指针去重，allObjects 返回 NSArray*）
// - NSCache（线程安全 LRU 缓存，支持 countLimit / totalCostLimit 淘汰）
// - NSLock / NSRecursiveLock / NSCondition（基于 C++20 互斥锁与 POSIX 条件变量）
// - NSThread（+isMainThread / +currentThread / +sleepForTimeInterval: / +detachNewThreadSelector:toTarget:withObject:）
// - NSCharacterSet（空白、空白与换行、十进制数字、字母数字及自定义字符集）
// - NSString 高频实例方法（前缀/后缀/包含/分割/裁剪/子串/大小写/替换/数值解析/编码转 NSData）
#include "bir/objc.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <cmath>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {

// 与 foundation.cc / foundation_ext.cc 保持严格一致的对象内存布局
struct BirArrayObj { ObjcObject hdr; std::vector<void*> items; };
struct BirDataObj  { ObjcObject hdr; std::vector<uint8_t> bytes; };
struct BirDateObj  { ObjcObject hdr; double unix_sec = 0.0; };

extern ObjcClass g_cf_constant_string_class;

namespace {

// 本模块内部对象 kind 标识（避免与 foundation.cc / foundation_archiver.cc 冲突）
constexpr uint32_t kKindBirSet           = 20u;
constexpr uint32_t kKindBirCache         = 21u;
constexpr uint32_t kKindBirLock          = 22u;
constexpr uint32_t kKindBirRecursiveLock = 23u;
constexpr uint32_t kKindBirCondition     = 24u;
constexpr uint32_t kKindBirThread        = 25u;
constexpr uint32_t kKindBirCharacterSet  = 26u;

struct BirSetObj {
    ObjcObject hdr;
    std::vector<void*> items;
    std::unordered_map<std::string, size_t> str_index;
    std::unordered_map<void*, size_t> ptr_index;
};

struct BirCacheEntry {
    void* obj = nullptr;
    uint64_t cost = 0u;
    std::list<std::string>::iterator lru_it;
};

struct BirCacheObj {
    ObjcObject hdr;
    std::mutex mu;
    std::unordered_map<std::string, BirCacheEntry> entries;
    std::list<std::string> lru_order; // front = MRU, back = LRU
    uint64_t count_limit = 0u;        // 0 表示无数量上限
    uint64_t total_cost_limit = 0u;   // 0 表示无开销上限
    uint64_t total_cost = 0u;
    std::string name;
    void* delegate = nullptr;
};

struct BirLockObj {
    ObjcObject hdr;
    std::mutex mu;
    std::string name;
};

struct BirRecursiveLockObj {
    ObjcObject hdr;
    std::recursive_mutex mu;
    std::string name;
};

struct BirConditionObj {
    ObjcObject hdr;
    pthread_mutex_t mu{};
    pthread_cond_t cv{};
    std::string name;

    BirConditionObj() {
        pthread_mutex_init(&mu, nullptr);
        pthread_cond_init(&cv, nullptr);
    }
    ~BirConditionObj() {
        pthread_cond_destroy(&cv);
        pthread_mutex_destroy(&mu);
    }
};

struct BirThreadObj {
    ObjcObject hdr;
    pthread_t tid{};
    bool is_main = false;
    bool executing = true;
    bool finished = false;
    bool cancelled = false;
    std::string name;
};

struct BirCharacterSetObj {
    ObjcObject hdr;
    uint8_t bitmap[256]{};
};

static_assert(sizeof(BirSetObj) >= sizeof(ObjcObject),
              "BirSetObj must start with ObjcObject header");
static_assert(sizeof(BirCacheObj) >= sizeof(ObjcObject),
              "BirCacheObj must start with ObjcObject header");
static_assert(sizeof(BirLockObj) >= sizeof(ObjcObject),
              "BirLockObj must start with ObjcObject header");
static_assert(sizeof(BirRecursiveLockObj) >= sizeof(ObjcObject),
              "BirRecursiveLockObj must start with ObjcObject header");
static_assert(sizeof(BirConditionObj) >= sizeof(ObjcObject),
              "BirConditionObj must start with ObjcObject header");
static_assert(sizeof(BirThreadObj) >= sizeof(ObjcObject),
              "BirThreadObj must start with ObjcObject header");
static_assert(sizeof(BirCharacterSetObj) >= sizeof(ObjcObject),
              "BirCharacterSetObj must start with ObjcObject header");

ObjcClass* g_nsset_cls = nullptr;
ObjcClass* g_nsmutset_cls = nullptr;
ObjcClass* g_nscache_cls = nullptr;
ObjcClass* g_nslock_cls = nullptr;
ObjcClass* g_nsreclock_cls = nullptr;
ObjcClass* g_nscond_cls = nullptr;
ObjcClass* g_nsthread_cls = nullptr;
ObjcClass* g_nscharset_cls = nullptr;

// 主线程标识（静态初始化阶段在主线程捕获，并在注册阶段兜底）
pthread_t g_main_pthread{};
std::atomic<bool> g_main_pthread_recorded{false};
BirThreadObj* g_main_thread_obj = nullptr;
thread_local BirThreadObj* tls_current_thread = nullptr;

struct MainThreadBootstrap {
    MainThreadBootstrap() {
        g_main_pthread = pthread_self();
        g_main_pthread_recorded.store(true, std::memory_order_release);
    }
};
MainThreadBootstrap g_main_thread_bootstrap;

// NSCharacterSet 内置只读单例
BirCharacterSetObj* g_cs_whitespace = nullptr;
BirCharacterSetObj* g_cs_whitespace_newline = nullptr;
BirCharacterSetObj* g_cs_newline = nullptr;
BirCharacterSetObj* g_cs_decimal = nullptr;
BirCharacterSetObj* g_cs_alnum = nullptr;
BirCharacterSetObj* g_cs_letter = nullptr;
BirCharacterSetObj* g_cs_uppercase = nullptr;
BirCharacterSetObj* g_cs_lowercase = nullptr;
BirCharacterSetObj* g_cs_punctuation = nullptr;

// ---- 通用 ObjC 辅助函数 ----

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

ObjcClass* resolve_or_register_cls(const char* name, ObjcClass* super_cls) {
    ObjcClass* c = get_cls(name);
    if (!c) c = objc_register_builtin_class(name, super_cls);
    return c;
}

bool is_string_object(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->isa == &g_cf_constant_string_class) return true;
    if (h->kind == 1u) return true;
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSString" || c->name == "NSConstantString" || c->name == "NSMutableString") {
            return true;
        }
    }
    return false;
}

bool is_set_object(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == kKindBirSet) return true;
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSSet" || c->name == "NSMutableSet") return true;
    }
    return false;
}

bool is_charset_object(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == kKindBirCharacterSet) return true;
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSCharacterSet" || c->name == "NSMutableCharacterSet") return true;
    }
    return false;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* cls = resolve_or_register_cls("NSString", get_cls("NSObject"));
    if (!cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = s;
    return o;
}

void* make_nsarray(std::vector<void*>&& elems) {
    ObjcClass* cls = resolve_or_register_cls("NSArray", get_cls("NSObject"));
    auto* a = new BirArrayObj();
    a->hdr.isa = cls;
    a->hdr.refcount = 1;
    a->hdr.kind = 4u;
    a->items = std::move(elems);
    for (void* p : a->items) if (p) {
        const uintptr_t top16 = reinterpret_cast<uintptr_t>(p) >> 48;
        if (top16 != 0u && top16 != 0xb400u) {
            bir_diag_log(BIR_DIAG_WARN, "arr", "susp where=make_nsarray self=%p obj=%p top=%llx ra=%p",
                         a, p, (unsigned long long)top16, __builtin_return_address(0));
        }
        objc_rt_retain(p);
    }
    return a;
}

void* make_nsdata(const void* ptr, size_t len) {
    ObjcClass* cls = resolve_or_register_cls("NSData", get_cls("NSObject"));
    auto* d = new BirDataObj();
    d->hdr.isa = cls;
    d->hdr.refcount = 1;
    if (ptr && len > 0u) {
        const auto* bytes = static_cast<const uint8_t*>(ptr);
        d->bytes.assign(bytes, bytes + len);
    }
    return d;
}

extern "C" void bir_foundation_set_main_thread_current() {
    g_main_pthread = pthread_self();
    g_main_pthread_recorded.store(true, std::memory_order_release);
    if (g_main_thread_obj) g_main_thread_obj->tid = g_main_pthread;
}

extern "C" int bir_dispatch_current_is_main_or_unspecified();
bool is_on_main_thread() {
    if (!bir_dispatch_current_is_main_or_unspecified()) return false;
    if (!g_main_pthread_recorded.load(std::memory_order_acquire)) return true;
    return pthread_equal(pthread_self(), g_main_pthread) != 0;
}

std::string make_cache_key(void* key) {
    if (is_string_object(key)) {
        const char* cstr = nsstring_to_cstr(key);
        return std::string("S:") + (cstr ? cstr : "");
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "P:%llx",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(key)));
    return std::string(buf);
}

// ============================================================================
// 1. NSSet / NSMutableSet
// ============================================================================

BirSetObj* alloc_set_obj(void* cls) {
    auto* s = new BirSetObj();
    s->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nsset_cls;
    s->hdr.refcount = 1;
    s->hdr.kind = kKindBirSet;
    return s;
}

bool set_contains(const BirSetObj* s, void* obj) {
    if (!s || !obj) return false;
    if (is_string_object(obj)) {
        const char* cstr = nsstring_to_cstr(obj);
        return s->str_index.find(cstr ? cstr : "") != s->str_index.end();
    }
    return s->ptr_index.find(obj) != s->ptr_index.end();
}

void* set_member(const BirSetObj* s, void* obj) {
    if (!s || !obj) return nullptr;
    if (is_string_object(obj)) {
        const char* cstr = nsstring_to_cstr(obj);
        auto it = s->str_index.find(cstr ? cstr : "");
        if (it != s->str_index.end() && it->second < s->items.size()) {
            return s->items[it->second];
        }
        return nullptr;
    }
    auto it = s->ptr_index.find(obj);
    if (it != s->ptr_index.end() && it->second < s->items.size()) {
        return s->items[it->second];
    }
    return nullptr;
}

void set_add(BirSetObj* s, void* obj) {
    if (!s || !obj) return;
    if (is_string_object(obj)) {
        const char* cstr = nsstring_to_cstr(obj);
        std::string key(cstr ? cstr : "");
        if (s->str_index.find(key) != s->str_index.end()) return;
        size_t idx = s->items.size();
        objc_rt_retain(obj);
        s->items.push_back(obj);
        s->str_index.emplace(std::move(key), idx);
        return;
    }
    if (s->ptr_index.find(obj) != s->ptr_index.end()) return;
    size_t idx = s->items.size();
    objc_rt_retain(obj);
    s->items.push_back(obj);
    s->ptr_index.emplace(obj, idx);
}

void set_erase_at(BirSetObj* s, size_t idx) {
    if (!s || idx >= s->items.size()) return;
    size_t last = s->items.size() - 1u;
    if (idx != last) {
        void* moved = s->items[last];
        s->items[idx] = moved;
        if (is_string_object(moved)) {
            const char* cstr = nsstring_to_cstr(moved);
            s->str_index[cstr ? cstr : ""] = idx;
        } else {
            s->ptr_index[moved] = idx;
        }
    }
    s->items.pop_back();
}

void set_remove(BirSetObj* s, void* obj) {
    if (!s || !obj) return;
    if (is_string_object(obj)) {
        const char* cstr = nsstring_to_cstr(obj);
        auto it = s->str_index.find(cstr ? cstr : "");
        if (it == s->str_index.end()) return;
        size_t idx = it->second;
        void* removed = (idx < s->items.size()) ? s->items[idx] : nullptr;
        s->str_index.erase(it);
        set_erase_at(s, idx);
        if (removed) objc_rt_release(removed);
        return;
    }
    auto it = s->ptr_index.find(obj);
    if (it == s->ptr_index.end()) return;
    size_t idx = it->second;
    void* removed = (idx < s->items.size()) ? s->items[idx] : nullptr;
    s->ptr_index.erase(it);
    set_erase_at(s, idx);
    if (removed) objc_rt_release(removed);
}

void* imp_NSSet_alloc(void* cls, const char*) {
    return alloc_set_obj(cls);
}

void* imp_NSSet_set(void* cls, const char*) {
    return alloc_set_obj(cls);
}

void* imp_NSSet_setWithCapacity(void* cls, const char*, uint64_t cap) {
    BirSetObj* s = alloc_set_obj(cls);
    if (cap > 0u && cap <= 65536u) {
        s->items.reserve(static_cast<size_t>(cap));
    }
    return s;
}

void* imp_NSSet_setWithObject(void* cls, const char*, void* obj) {
    BirSetObj* s = alloc_set_obj(cls);
    set_add(s, obj);
    return s;
}

void* imp_NSSet_setWithArray(void* cls, const char*, void* ns_arr) {
    BirSetObj* s = alloc_set_obj(cls);
    if (ns_arr) {
        const auto* arr = static_cast<const BirArrayObj*>(ns_arr);
        for (void* elem : arr->items) {
            set_add(s, elem);
        }
    }
    return s;
}

void* imp_NSSet_setWithSet(void* cls, const char*, void* other_set) {
    BirSetObj* s = alloc_set_obj(cls);
    if (is_set_object(other_set)) {
        const auto* other = static_cast<const BirSetObj*>(other_set);
        for (void* elem : other->items) {
            set_add(s, elem);
        }
    }
    return s;
}

void* imp_NSSet_init(void* self, const char*) {
    return self;
}

void* imp_NSSet_initWithCapacity(void* self, const char*, uint64_t cap) {
    if (self && cap > 0u && cap <= 65536u) {
        static_cast<BirSetObj*>(self)->items.reserve(static_cast<size_t>(cap));
    }
    return self;
}

void* imp_NSSet_initWithArray(void* self, const char*, void* ns_arr) {
    if (!self) return nullptr;
    auto* s = static_cast<BirSetObj*>(self);
    if (ns_arr) {
        const auto* arr = static_cast<const BirArrayObj*>(ns_arr);
        for (void* elem : arr->items) {
            set_add(s, elem);
        }
    }
    return s;
}

void* imp_NSSet_initWithSet(void* self, const char*, void* other_set) {
    if (!self) return nullptr;
    auto* s = static_cast<BirSetObj*>(self);
    if (is_set_object(other_set)) {
        const auto* other = static_cast<const BirSetObj*>(other_set);
        for (void* elem : other->items) {
            set_add(s, elem);
        }
    }
    return s;
}

uint64_t imp_NSSet_count(void* self, const char*) {
    return self ? static_cast<uint64_t>(static_cast<BirSetObj*>(self)->items.size()) : 0u;
}

int imp_NSSet_containsObject(void* self, const char*, void* obj) {
    return set_contains(static_cast<const BirSetObj*>(self), obj) ? 1 : 0;
}

void* imp_NSSet_member(void* self, const char*, void* obj) {
    return set_member(static_cast<const BirSetObj*>(self), obj);
}

void* imp_NSSet_anyObject(void* self, const char*) {
    if (!self) return nullptr;
    const auto& items = static_cast<const BirSetObj*>(self)->items;
    return items.empty() ? nullptr : items.front();
}

void* imp_NSSet_allObjects(void* self, const char*) {
    std::vector<void*> copy;
    if (self) {
        copy = static_cast<const BirSetObj*>(self)->items;
    }
    return make_nsarray(std::move(copy));
}

int imp_NSSet_isEqualToSet(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !is_set_object(other)) return 0;
    const auto* a = static_cast<const BirSetObj*>(self);
    const auto* b = static_cast<const BirSetObj*>(other);
    if (a->items.size() != b->items.size()) return 0;
    for (void* elem : a->items) {
        if (!set_contains(b, elem)) return 0;
    }
    return 1;
}

int imp_NSSet_isSubsetOfSet(void* self, const char*, void* other) {
    if (!self) return 0;
    if (!is_set_object(other)) return 0;
    const auto* a = static_cast<const BirSetObj*>(self);
    const auto* b = static_cast<const BirSetObj*>(other);
    if (a->items.size() > b->items.size()) return 0;
    for (void* elem : a->items) {
        if (!set_contains(b, elem)) return 0;
    }
    return 1;
}

int imp_NSSet_intersectsSet(void* self, const char*, void* other) {
    if (!self || !is_set_object(other)) return 0;
    const auto* a = static_cast<const BirSetObj*>(self);
    const auto* b = static_cast<const BirSetObj*>(other);
    for (void* elem : a->items) {
        if (set_contains(b, elem)) return 1;
    }
    return 0;
}

void* imp_NSSet_setByAddingObject(void* self, const char*, void* obj) {
    BirSetObj* s = alloc_set_obj(g_nsset_cls);
    if (self && is_set_object(self)) {
        const auto* src = static_cast<const BirSetObj*>(self);
        for (void* elem : src->items) set_add(s, elem);
    }
    if (obj) set_add(s, obj);
    return s;
}
void* imp_NSSet_setByAddingObjectsFromArray(void* self, const char*, void* ns_arr) {
    BirSetObj* s = alloc_set_obj(g_nsset_cls);
    if (self && is_set_object(self)) {
        const auto* src = static_cast<const BirSetObj*>(self);
        for (void* elem : src->items) set_add(s, elem);
    }
    if (ns_arr) {
        const auto* arr = static_cast<const BirArrayObj*>(ns_arr);
        for (void* elem : arr->items) set_add(s, elem);
    }
    return s;
}

void imp_NSMutableSet_addObject(void* self, const char*, void* obj) {
    set_add(static_cast<BirSetObj*>(self), obj);
}

void imp_NSMutableSet_removeObject(void* self, const char*, void* obj) {
    set_remove(static_cast<BirSetObj*>(self), obj);
}

void imp_NSMutableSet_removeAllObjects(void* self, const char*) {
    if (!self) return;
    auto* s = static_cast<BirSetObj*>(self);
    std::vector<void*> old;
    old.swap(s->items);
    s->str_index.clear();
    s->ptr_index.clear();
    for (void* p : old) if (p) objc_rt_release(p);
}

void imp_NSMutableSet_addObjectsFromArray(void* self, const char*, void* ns_arr) {
    if (!self || !ns_arr) return;
    auto* s = static_cast<BirSetObj*>(self);
    const auto* arr = static_cast<const BirArrayObj*>(ns_arr);
    for (void* elem : arr->items) {
        set_add(s, elem);
    }
}

void imp_NSMutableSet_unionSet(void* self, const char*, void* other_set) {
    if (!self || !is_set_object(other_set)) return;
    auto* s = static_cast<BirSetObj*>(self);
    const auto* other = static_cast<const BirSetObj*>(other_set);
    for (void* elem : other->items) {
        set_add(s, elem);
    }
}

void imp_NSMutableSet_minusSet(void* self, const char*, void* other_set) {
    if (!self || !is_set_object(other_set)) return;
    auto* s = static_cast<BirSetObj*>(self);
    const auto* other = static_cast<const BirSetObj*>(other_set);
    if (s == other) {
        imp_NSMutableSet_removeAllObjects(self, "removeAllObjects");
        return;
    }
    for (void* elem : other->items) {
        set_remove(s, elem);
    }
}

void imp_NSMutableSet_intersectSet(void* self, const char*, void* other_set) {
    if (!self) return;
    if (!is_set_object(other_set)) {
        imp_NSMutableSet_removeAllObjects(self, "removeAllObjects");
        return;
    }
    auto* s = static_cast<BirSetObj*>(self);
    const auto* other = static_cast<const BirSetObj*>(other_set);
    if (s == other) return;
    std::vector<void*> to_remove;
    for (void* elem : s->items) {
        if (!set_contains(other, elem)) {
            to_remove.push_back(elem);
        }
    }
    for (void* elem : to_remove) {
        set_remove(s, elem);
    }
}

// ============================================================================
// 2. NSCache（线程安全 LRU 缓存）
// ============================================================================

void cache_evict_locked(BirCacheObj* c) {
    while (c->count_limit > 0u && c->entries.size() > c->count_limit && !c->lru_order.empty()) {
        std::string victim = c->lru_order.back();
        c->lru_order.pop_back();
        auto it = c->entries.find(victim);
        if (it != c->entries.end()) {
            if (c->total_cost >= it->second.cost) {
                c->total_cost -= it->second.cost;
            } else {
                c->total_cost = 0u;
            }
            c->entries.erase(it);
        }
    }
    while (c->total_cost_limit > 0u && c->total_cost > c->total_cost_limit && !c->lru_order.empty()) {
        std::string victim = c->lru_order.back();
        c->lru_order.pop_back();
        auto it = c->entries.find(victim);
        if (it != c->entries.end()) {
            if (c->total_cost >= it->second.cost) {
                c->total_cost -= it->second.cost;
            } else {
                c->total_cost = 0u;
            }
            c->entries.erase(it);
        }
    }
}

void cache_set_object(BirCacheObj* c, void* obj, void* key, uint64_t cost) {
    if (!c || !key) return;
    std::string k = make_cache_key(key);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!obj) {
        auto it = c->entries.find(k);
        if (it != c->entries.end()) {
            if (c->total_cost >= it->second.cost) {
                c->total_cost -= it->second.cost;
            } else {
                c->total_cost = 0u;
            }
            c->lru_order.erase(it->second.lru_it);
            c->entries.erase(it);
        }
        return;
    }

    auto it = c->entries.find(k);
    if (it != c->entries.end()) {
        if (c->total_cost >= it->second.cost) {
            c->total_cost -= it->second.cost;
        } else {
            c->total_cost = 0u;
        }
        it->second.obj = obj;
        it->second.cost = cost;
        c->total_cost += cost;
        c->lru_order.splice(c->lru_order.begin(), c->lru_order, it->second.lru_it);
    } else {
        c->lru_order.push_front(k);
        c->entries.emplace(std::move(k), BirCacheEntry{obj, cost, c->lru_order.begin()});
        c->total_cost += cost;
    }
    cache_evict_locked(c);
}

void* imp_NSCache_alloc(void* cls, const char*) {
    auto* c = new BirCacheObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nscache_cls;
    c->hdr.refcount = 1;
    c->hdr.kind = kKindBirCache;
    return c;
}

void* imp_NSCache_init(void* self, const char*) {
    return self;
}

void imp_NSCache_setObjectForKey(void* self, const char*, void* obj, void* key) {
    cache_set_object(static_cast<BirCacheObj*>(self), obj, key, 0u);
}

void imp_NSCache_setObjectForKeyCost(void* self, const char*, void* obj, void* key, uint64_t cost) {
    cache_set_object(static_cast<BirCacheObj*>(self), obj, key, cost);
}

void* imp_NSCache_objectForKey(void* self, const char*, void* key) {
    if (!self || !key) return nullptr;
    auto* c = static_cast<BirCacheObj*>(self);
    std::string k = make_cache_key(key);
    std::lock_guard<std::mutex> lk(c->mu);
    auto it = c->entries.find(k);
    if (it == c->entries.end()) return nullptr;
    c->lru_order.splice(c->lru_order.begin(), c->lru_order, it->second.lru_it);
    return it->second.obj;
}

void imp_NSCache_removeObjectForKey(void* self, const char*, void* key) {
    if (!self || !key) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::string k = make_cache_key(key);
    std::lock_guard<std::mutex> lk(c->mu);
    auto it = c->entries.find(k);
    if (it == c->entries.end()) return;
    if (c->total_cost >= it->second.cost) {
        c->total_cost -= it->second.cost;
    } else {
        c->total_cost = 0u;
    }
    c->lru_order.erase(it->second.lru_it);
    c->entries.erase(it);
}

void imp_NSCache_removeAllObjects(void* self, const char*) {
    if (!self) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    c->entries.clear();
    c->lru_order.clear();
    c->total_cost = 0u;
}

void imp_NSCache_setCountLimit(void* self, const char*, uint64_t limit) {
    if (!self) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    c->count_limit = limit;
    cache_evict_locked(c);
}

uint64_t imp_NSCache_countLimit(void* self, const char*) {
    if (!self) return 0u;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    return c->count_limit;
}

void imp_NSCache_setTotalCostLimit(void* self, const char*, uint64_t limit) {
    if (!self) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    c->total_cost_limit = limit;
    cache_evict_locked(c);
}

uint64_t imp_NSCache_totalCostLimit(void* self, const char*) {
    if (!self) return 0u;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    return c->total_cost_limit;
}

void imp_NSCache_setName(void* self, const char*, void* ns_name) {
    if (!self) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    c->name = ns_name ? nsstring_to_cstr(ns_name) : "";
}

void* imp_NSCache_name(void* self, const char*) {
    if (!self) return make_nsstring("");
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    return make_nsstring(c->name);
}

void imp_NSCache_setDelegate(void* self, const char*, void* delegate) {
    if (!self) return;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    c->delegate = delegate;
}

void* imp_NSCache_delegate(void* self, const char*) {
    if (!self) return nullptr;
    auto* c = static_cast<BirCacheObj*>(self);
    std::lock_guard<std::mutex> lk(c->mu);
    return c->delegate;
}

// ============================================================================
// 3. NSLock / NSRecursiveLock / NSCondition
// ============================================================================

void* imp_NSLock_alloc(void* cls, const char*) {
    auto* l = new BirLockObj();
    l->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nslock_cls;
    l->hdr.refcount = 1;
    l->hdr.kind = kKindBirLock;
    return l;
}

void* imp_NSLock_init(void* self, const char*) { return self; }

void imp_NSLock_lock(void* self, const char*) {
    if (self) static_cast<BirLockObj*>(self)->mu.lock();
}

void imp_NSLock_unlock(void* self, const char*) {
    if (self) static_cast<BirLockObj*>(self)->mu.unlock();
}

int imp_NSLock_tryLock(void* self, const char*) {
    if (!self) return 0;
    return static_cast<BirLockObj*>(self)->mu.try_lock() ? 1 : 0;
}

void imp_NSLock_setName(void* self, const char*, void* ns_name) {
    if (self) static_cast<BirLockObj*>(self)->name = ns_name ? nsstring_to_cstr(ns_name) : "";
}

void* imp_NSLock_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirLockObj*>(self)->name : "");
}

void* imp_NSRecursiveLock_alloc(void* cls, const char*) {
    auto* l = new BirRecursiveLockObj();
    l->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nsreclock_cls;
    l->hdr.refcount = 1;
    l->hdr.kind = kKindBirRecursiveLock;
    return l;
}

void* imp_NSRecursiveLock_init(void* self, const char*) { return self; }

void imp_NSRecursiveLock_lock(void* self, const char*) {
    if (self) static_cast<BirRecursiveLockObj*>(self)->mu.lock();
}

void imp_NSRecursiveLock_unlock(void* self, const char*) {
    if (self) static_cast<BirRecursiveLockObj*>(self)->mu.unlock();
}

int imp_NSRecursiveLock_tryLock(void* self, const char*) {
    if (!self) return 0;
    return static_cast<BirRecursiveLockObj*>(self)->mu.try_lock() ? 1 : 0;
}

void imp_NSRecursiveLock_setName(void* self, const char*, void* ns_name) {
    if (self) static_cast<BirRecursiveLockObj*>(self)->name = ns_name ? nsstring_to_cstr(ns_name) : "";
}

void* imp_NSRecursiveLock_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirRecursiveLockObj*>(self)->name : "");
}

void* imp_NSCondition_alloc(void* cls, const char*) {
    auto* c = new BirConditionObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nscond_cls;
    c->hdr.refcount = 1;
    c->hdr.kind = kKindBirCondition;
    return c;
}

void* imp_NSCondition_init(void* self, const char*) { return self; }

void imp_NSCondition_lock(void* self, const char*) {
    if (self) pthread_mutex_lock(&static_cast<BirConditionObj*>(self)->mu);
}

void imp_NSCondition_unlock(void* self, const char*) {
    if (self) pthread_mutex_unlock(&static_cast<BirConditionObj*>(self)->mu);
}

int imp_NSCondition_tryLock(void* self, const char*) {
    if (!self) return 0;
    return pthread_mutex_trylock(&static_cast<BirConditionObj*>(self)->mu) == 0 ? 1 : 0;
}

void imp_NSCondition_wait(void* self, const char*) {
    if (!self) return;
    auto* c = static_cast<BirConditionObj*>(self);
    pthread_cond_wait(&c->cv, &c->mu);
}

int imp_NSCondition_waitUntilDate(void* self, const char*, void* ns_date) {
    if (!self) return 0;
    auto* c = static_cast<BirConditionObj*>(self);
    if (!ns_date) {
        pthread_cond_wait(&c->cv, &c->mu);
        return 1;
    }
    double unix_sec = static_cast<const BirDateObj*>(ns_date)->unix_sec;
    if (!std::isfinite(unix_sec) || unix_sec < 0.0) unix_sec = 0.0;
    double secs = std::floor(unix_sec);
    double frac = unix_sec - secs;
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(secs);
    ts.tv_nsec = static_cast<long>(frac * 1e9);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    if (ts.tv_nsec < 0L) ts.tv_nsec = 0L;
    return pthread_cond_timedwait(&c->cv, &c->mu, &ts) == 0 ? 1 : 0;
}

void imp_NSCondition_signal(void* self, const char*) {
    if (self) pthread_cond_signal(&static_cast<BirConditionObj*>(self)->cv);
}

void imp_NSCondition_broadcast(void* self, const char*) {
    if (self) pthread_cond_broadcast(&static_cast<BirConditionObj*>(self)->cv);
}

void imp_NSCondition_setName(void* self, const char*, void* ns_name) {
    if (self) static_cast<BirConditionObj*>(self)->name = ns_name ? nsstring_to_cstr(ns_name) : "";
}

void* imp_NSCondition_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirConditionObj*>(self)->name : "");
}

// ============================================================================
// 4. NSThread
// ============================================================================

struct DetachedThreadTask {
    void* target = nullptr;
    std::string sel;
    void* arg = nullptr;
};

void* detached_thread_entry(void* raw) {
    auto* task = static_cast<DetachedThreadTask*>(raw);
    if (task && task->target && !task->sel.empty()) {
        if (void* imp = bir_objc_lookup_imp(task->target, task->sel.c_str())) {
            reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(
                task->target, task->sel.c_str(), task->arg);
        }
    }
    delete task;
    return nullptr;
}

void* imp_NSThread_alloc(void* cls, const char*) {
    auto* t = new BirThreadObj();
    t->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nsthread_cls;
    t->hdr.refcount = 1;
    t->hdr.kind = kKindBirThread;
    t->tid = pthread_self();
    t->is_main = false;
    t->executing = false;
    t->finished = false;
    return t;
}

void* imp_NSThread_init(void* self, const char*) { return self; }

int imp_NSThread_classIsMainThread(void*, const char*) {
    return is_on_main_thread() ? 1 : 0;
}

int imp_NSThread_instIsMainThread(void* self, const char*) {
    return (self && static_cast<const BirThreadObj*>(self)->is_main) ? 1 : 0;
}

void* imp_NSThread_mainThread(void*, const char*) {
    return g_main_thread_obj;
}

void* imp_NSThread_currentThread(void*, const char*) {
    if (is_on_main_thread() && g_main_thread_obj) {
        tls_current_thread = g_main_thread_obj;
        return g_main_thread_obj;
    }
    if (!tls_current_thread) {
        auto* t = new BirThreadObj();
        t->hdr.isa = g_nsthread_cls ? g_nsthread_cls : get_cls("NSThread");
        t->hdr.refcount = 1000000;
        t->hdr.kind = kKindBirThread;
        t->tid = pthread_self();
        t->is_main = is_on_main_thread();
        t->executing = true;
        tls_current_thread = t;
    }
    return tls_current_thread;
}

void imp_NSThread_sleepForTimeInterval(void*, const char*, double ti) {
    if (!std::isfinite(ti) || ti <= 0.0) return;
    double secs = std::floor(ti);
    double frac = ti - secs;
    struct timespec req{};
    struct timespec rem{};
    req.tv_sec = static_cast<time_t>(secs);
    req.tv_nsec = static_cast<long>(frac * 1e9);
    if (req.tv_nsec >= 1000000000L) {
        req.tv_sec += 1;
        req.tv_nsec -= 1000000000L;
    }
    if (req.tv_nsec < 0L) req.tv_nsec = 0L;
    while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
        req = rem;
    }
}

void imp_NSThread_detachNewThreadSelector(void*, const char*,
                                          const char* sel, void* target, void* arg) {
    if (!sel || !target) return;
    auto* task = new DetachedThreadTask{target, sel, arg};
    pthread_t th{};
    if (pthread_create(&th, nullptr, detached_thread_entry, task) == 0) {
        pthread_detach(th);
    } else {
        detached_thread_entry(task);
    }
}

void imp_NSThread_setName(void* self, const char*, void* ns_name) {
    if (self) static_cast<BirThreadObj*>(self)->name = ns_name ? nsstring_to_cstr(ns_name) : "";
}

void* imp_NSThread_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<const BirThreadObj*>(self)->name : "");
}

int imp_NSThread_isExecuting(void* self, const char*) {
    return (self && static_cast<const BirThreadObj*>(self)->executing) ? 1 : 0;
}

int imp_NSThread_isFinished(void* self, const char*) {
    return (self && static_cast<const BirThreadObj*>(self)->finished) ? 1 : 0;
}

int imp_NSThread_isCancelled(void* self, const char*) {
    return (self && static_cast<const BirThreadObj*>(self)->cancelled) ? 1 : 0;
}

void imp_NSThread_cancel(void* self, const char*) {
    if (self) static_cast<BirThreadObj*>(self)->cancelled = true;
}

// ============================================================================
// 5. NSCharacterSet
// ============================================================================

BirCharacterSetObj* make_charset_obj(ObjcClass* cls, int32_t refcount) {
    auto* cs = new BirCharacterSetObj();
    cs->hdr.isa = cls ? cls : g_nscharset_cls;
    cs->hdr.refcount = refcount;
    cs->hdr.kind = kKindBirCharacterSet;
    return cs;
}

void charset_mark_range(BirCharacterSetObj* cs, unsigned char lo, unsigned char hi) {
    for (unsigned int c = lo; c <= hi; ++c) {
        cs->bitmap[c] = 1u;
    }
}

void charset_mark_chars(BirCharacterSetObj* cs, const char* chars) {
    if (!cs || !chars) return;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(chars); *p != 0u; ++p) {
        cs->bitmap[*p] = 1u;
    }
}

bool charset_has_byte(const BirCharacterSetObj* cs, unsigned char b) {
    return cs && cs->bitmap[b] != 0u;
}

void* imp_NSCharacterSet_whitespace(void*, const char*) { return g_cs_whitespace; }
void* imp_NSCharacterSet_whitespaceAndNewline(void*, const char*) { return g_cs_whitespace_newline; }
void* imp_NSCharacterSet_newline(void*, const char*) { return g_cs_newline; }
void* imp_NSCharacterSet_decimalDigit(void*, const char*) { return g_cs_decimal; }
void* imp_NSCharacterSet_alphanumeric(void*, const char*) { return g_cs_alnum; }
void* imp_NSCharacterSet_letter(void*, const char*) { return g_cs_letter; }
void* imp_NSCharacterSet_uppercaseLetter(void*, const char*) { return g_cs_uppercase; }
void* imp_NSCharacterSet_lowercaseLetter(void*, const char*) { return g_cs_lowercase; }
void* imp_NSCharacterSet_punctuation(void*, const char*) { return g_cs_punctuation; }

void* imp_NSCharacterSet_withCharactersInString(void* cls, const char*, void* ns_str) {
    auto* cs = make_charset_obj(static_cast<ObjcClass*>(cls), 1);
    if (ns_str) {
        charset_mark_chars(cs, nsstring_to_cstr(ns_str));
    }
    return cs;
}

int imp_NSCharacterSet_characterIsMember(void* self, const char*, uint16_t ch) {
    if (!is_charset_object(self) || ch >= 256u) return 0;
    return static_cast<const BirCharacterSetObj*>(self)->bitmap[ch] != 0u ? 1 : 0;
}

void* imp_NSCharacterSet_invertedSet(void* self, const char*) {
    auto* out = make_charset_obj(g_nscharset_cls, 1);
    if (is_charset_object(self)) {
        const auto* src = static_cast<const BirCharacterSetObj*>(self);
        for (size_t i = 0u; i < 256u; ++i) {
            out->bitmap[i] = (src->bitmap[i] == 0u) ? 1u : 0u;
        }
    } else {
        memset(out->bitmap, 1, sizeof(out->bitmap));
    }
    return out;
}

// ============================================================================
// 6. Rich NSString Methods（附加到已有 NSString 类）
// ============================================================================

const char* safe_cstr(const void* ns_str) {
    if (!ns_str) return "";
    const char* s = nsstring_to_cstr(ns_str);
    return s ? s : "";
}

int imp_NSString_hasPrefix(void* self, const char*, void* ns_prefix) {
    if (!self || !ns_prefix) return 0;
    const char* s = safe_cstr(self);
    const char* p = safe_cstr(ns_prefix);
    size_t plen = strlen(p);
    if (plen == 0u) return 0; // 对齐 Apple Foundation：空前缀返回 NO
    size_t slen = strlen(s);
    return (slen >= plen && memcmp(s, p, plen) == 0) ? 1 : 0;
}

int imp_NSString_hasSuffix(void* self, const char*, void* ns_suffix) {
    if (!self || !ns_suffix) return 0;
    const char* s = safe_cstr(self);
    const char* suf = safe_cstr(ns_suffix);
    size_t suflen = strlen(suf);
    if (suflen == 0u) return 0; // 对齐 Apple Foundation：空后缀返回 NO
    size_t slen = strlen(s);
    return (slen >= suflen && memcmp(s + (slen - suflen), suf, suflen) == 0) ? 1 : 0;
}

int imp_NSString_containsString(void* self, const char*, void* ns_sub) {
    if (!self || !ns_sub) return 0;
    const char* s = safe_cstr(self);
    const char* sub = safe_cstr(ns_sub);
    if (sub[0] == '\0') return 0; // 对齐 Apple Foundation：空子串返回 NO
    return strstr(s, sub) != nullptr ? 1 : 0;
}

void* imp_NSString_componentsSeparatedByString(void* self, const char*, void* ns_sep) {
    std::string str(safe_cstr(self));
    std::string sep(ns_sep ? safe_cstr(ns_sep) : "");
    std::vector<void*> parts;
    if (sep.empty()) {
        parts.push_back(make_nsstring(str));
        return make_nsarray(std::move(parts));
    }
    size_t start = 0u;
    for (;;) {
        size_t pos = str.find(sep, start);
        if (pos == std::string::npos) {
            parts.push_back(make_nsstring(str.substr(start)));
            break;
        }
        parts.push_back(make_nsstring(str.substr(start, pos - start)));
        start = pos + sep.size();
    }
    return make_nsarray(std::move(parts));
}

void* imp_NSString_componentsSeparatedByCharactersInSet(void* self, const char*, void* ns_set) {
    std::string str(safe_cstr(self));
    std::vector<void*> parts;
    if (!is_charset_object(ns_set)) {
        parts.push_back(make_nsstring(str));
        return make_nsarray(std::move(parts));
    }
    const auto* cs = static_cast<const BirCharacterSetObj*>(ns_set);
    size_t start = 0u;
    for (size_t i = 0u; i < str.size(); ++i) {
        if (charset_has_byte(cs, static_cast<unsigned char>(str[i]))) {
            parts.push_back(make_nsstring(str.substr(start, i - start)));
            start = i + 1u;
        }
    }
    parts.push_back(make_nsstring(str.substr(start)));
    return make_nsarray(std::move(parts));
}

void* imp_NSString_stringByTrimmingCharactersInSet(void* self, const char*, void* ns_set) {
    std::string str(safe_cstr(self));
    if (!is_charset_object(ns_set) || str.empty()) {
        return make_nsstring(str);
    }
    const auto* cs = static_cast<const BirCharacterSetObj*>(ns_set);
    size_t begin = 0u;
    size_t end = str.size();
    while (begin < end && charset_has_byte(cs, static_cast<unsigned char>(str[begin]))) {
        ++begin;
    }
    while (end > begin && charset_has_byte(cs, static_cast<unsigned char>(str[end - 1u]))) {
        --end;
    }
    return make_nsstring(str.substr(begin, end - begin));
}

void* imp_NSString_substringFromIndex(void* self, const char*, uint64_t idx) {
    std::string str(safe_cstr(self));
    if (idx >= str.size()) return make_nsstring("");
    return make_nsstring(str.substr(static_cast<size_t>(idx)));
}

void* imp_NSString_substringToIndex(void* self, const char*, uint64_t idx) {
    std::string str(safe_cstr(self));
    size_t len = (idx < str.size()) ? static_cast<size_t>(idx) : str.size();
    return make_nsstring(str.substr(0u, len));
}

void* imp_NSString_lowercaseString(void* self, const char*) {
    std::string str(safe_cstr(self));
    for (char& ch : str) {
        ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    }
    return make_nsstring(str);
}

void* imp_NSString_uppercaseString(void* self, const char*) {
    std::string str(safe_cstr(self));
    for (char& ch : str) {
        ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    }
    return make_nsstring(str);
}

void* imp_NSString_stringByReplacing(void* self, const char*,
                                     void* ns_target, void* ns_replacement) {
    std::string str(safe_cstr(self));
    std::string target(ns_target ? safe_cstr(ns_target) : "");
    std::string repl(ns_replacement ? safe_cstr(ns_replacement) : "");
    if (target.empty()) return make_nsstring(str);

    std::string out;
    out.reserve(str.size());
    size_t pos = 0u;
    for (;;) {
        size_t found = str.find(target, pos);
        if (found == std::string::npos) {
            out.append(str, pos, str.size() - pos);
            break;
        }
        out.append(str, pos, found - pos);
        out.append(repl);
        pos = found + target.size();
    }
    return make_nsstring(out);
}

int32_t imp_NSString_intValue(void* self, const char*) {
    const char* s = safe_cstr(self);
    errno = 0;
    char* endp = nullptr;
    long long v = strtoll(s, &endp, 10);
    if (!endp || endp == s) return 0;
    if (errno == ERANGE) {
        const char* p = s;
        while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
        return (*p == '-') ? INT32_MIN : INT32_MAX;
    }
    if (v > static_cast<long long>(INT32_MAX)) return INT32_MAX;
    if (v < static_cast<long long>(INT32_MIN)) return INT32_MIN;
    return static_cast<int32_t>(v);
}

int64_t imp_NSString_integerValue(void* self, const char*) {
    const char* s = safe_cstr(self);
    errno = 0;
    char* endp = nullptr;
    long long v = strtoll(s, &endp, 10);
    if (!endp || endp == s) return 0;
    if (errno == ERANGE) {
        const char* p = s;
        while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
        return (*p == '-') ? INT64_MIN : INT64_MAX;
    }
    return static_cast<int64_t>(v);
}

double imp_NSString_doubleValue(void* self, const char*) {
    const char* s = safe_cstr(self);
    const char* p = s;
    while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
    bool neg = false;
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        ++p;
    }
    // 对齐 Apple Foundation：不按 C99 十六进制浮点解析 "0x..."
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        return neg ? -0.0 : 0.0;
    }
    char* endp = nullptr;
    double v = strtod(s, &endp);
    if (!endp || endp == s) return 0.0;
    return v;
}

float imp_NSString_floatValue(void* self, const char*) {
    return static_cast<float>(imp_NSString_doubleValue(self, "doubleValue"));
}

int imp_NSString_boolValue(void* self, const char*) {
    const char* p = safe_cstr(self);
    while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p == 'Y' || *p == 'y' || *p == 'T' || *p == 't') return 1;
    if (*p == '+' || *p == '-') ++p;
    while (*p == '0') ++p;
    return (*p >= '1' && *p <= '9') ? 1 : 0;
}

void* imp_NSString_dataUsingEncoding(void* self, const char*, uint64_t) {
    const char* s = safe_cstr(self);
    return make_nsdata(s, strlen(s));
}

int imp_NSString_isEqualObj(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !is_string_object(other)) return 0;
    return strcmp(safe_cstr(self), safe_cstr(other)) == 0 ? 1 : 0;
}

uint64_t imp_NSString_hash(void* self, const char*) {
    const char* s = safe_cstr(self);
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p != 0u; ++p) {
        h ^= static_cast<uint64_t>(*p);
        h *= 1099511628211ull;
    }
    return h;
}

} // namespace

void register_foundation_collections_classes() {
    if (!g_main_pthread_recorded.load(std::memory_order_acquire)) {
        g_main_pthread = pthread_self();
        g_main_pthread_recorded.store(true, std::memory_order_release);
    }

    auto* nsObj = resolve_or_register_cls("NSObject", nullptr);

    // 1. NSSet / NSMutableSet
    g_nsset_cls = objc_register_builtin_class("NSSet", nsObj);
    objc_add_class_method(g_nsset_cls, "alloc", reinterpret_cast<void*>(imp_NSSet_alloc));
    objc_add_class_method(g_nsset_cls, "new", reinterpret_cast<void*>(imp_NSSet_alloc));
    objc_add_class_method(g_nsset_cls, "set", reinterpret_cast<void*>(imp_NSSet_set));
    objc_add_class_method(g_nsset_cls, "setWithObject:",
                          reinterpret_cast<void*>(imp_NSSet_setWithObject));
    objc_add_class_method(g_nsset_cls, "setWithArray:",
                          reinterpret_cast<void*>(imp_NSSet_setWithArray));
    objc_add_class_method(g_nsset_cls, "setWithSet:",
                          reinterpret_cast<void*>(imp_NSSet_setWithSet));
    objc_add_instance_method(g_nsset_cls, "init", reinterpret_cast<void*>(imp_NSSet_init));
    objc_add_instance_method(g_nsset_cls, "initWithArray:",
                             reinterpret_cast<void*>(imp_NSSet_initWithArray));
    objc_add_instance_method(g_nsset_cls, "initWithSet:",
                             reinterpret_cast<void*>(imp_NSSet_initWithSet));
    objc_add_instance_method(g_nsset_cls, "count", reinterpret_cast<void*>(imp_NSSet_count));
    objc_add_instance_method(g_nsset_cls, "containsObject:",
                             reinterpret_cast<void*>(imp_NSSet_containsObject));
    objc_add_instance_method(g_nsset_cls, "member:", reinterpret_cast<void*>(imp_NSSet_member));
    objc_add_instance_method(g_nsset_cls, "anyObject",
                             reinterpret_cast<void*>(imp_NSSet_anyObject));
    objc_add_instance_method(g_nsset_cls, "allObjects",
                             reinterpret_cast<void*>(imp_NSSet_allObjects));
    objc_add_instance_method(g_nsset_cls, "isEqualToSet:",
                             reinterpret_cast<void*>(imp_NSSet_isEqualToSet));
    objc_add_instance_method(g_nsset_cls, "isEqual:",
                             reinterpret_cast<void*>(imp_NSSet_isEqualToSet));
    objc_add_instance_method(g_nsset_cls, "isSubsetOfSet:",
                             reinterpret_cast<void*>(imp_NSSet_isSubsetOfSet));
    objc_add_instance_method(g_nsset_cls, "intersectsSet:",
                             reinterpret_cast<void*>(imp_NSSet_intersectsSet));
    objc_add_instance_method(g_nsset_cls, "setByAddingObject:",
                             reinterpret_cast<void*>(imp_NSSet_setByAddingObject));
    objc_add_instance_method(g_nsset_cls, "setByAddingObjectsFromArray:",
                             reinterpret_cast<void*>(imp_NSSet_setByAddingObjectsFromArray));

    g_nsmutset_cls = objc_register_builtin_class("NSMutableSet", g_nsset_cls);
    objc_add_class_method(g_nsmutset_cls, "alloc", reinterpret_cast<void*>(imp_NSSet_alloc));
    objc_add_class_method(g_nsmutset_cls, "new", reinterpret_cast<void*>(imp_NSSet_alloc));
    objc_add_class_method(g_nsmutset_cls, "set", reinterpret_cast<void*>(imp_NSSet_set));
    objc_add_class_method(g_nsmutset_cls, "setWithCapacity:",
                          reinterpret_cast<void*>(imp_NSSet_setWithCapacity));
    objc_add_instance_method(g_nsmutset_cls, "initWithCapacity:",
                             reinterpret_cast<void*>(imp_NSSet_initWithCapacity));
    objc_add_instance_method(g_nsmutset_cls, "addObject:",
                             reinterpret_cast<void*>(imp_NSMutableSet_addObject));
    objc_add_instance_method(g_nsmutset_cls, "removeObject:",
                             reinterpret_cast<void*>(imp_NSMutableSet_removeObject));
    objc_add_instance_method(g_nsmutset_cls, "removeAllObjects",
                             reinterpret_cast<void*>(imp_NSMutableSet_removeAllObjects));
    objc_add_instance_method(g_nsmutset_cls, "addObjectsFromArray:",
                             reinterpret_cast<void*>(imp_NSMutableSet_addObjectsFromArray));
    objc_add_instance_method(g_nsmutset_cls, "unionSet:",
                             reinterpret_cast<void*>(imp_NSMutableSet_unionSet));
    objc_add_instance_method(g_nsmutset_cls, "minusSet:",
                             reinterpret_cast<void*>(imp_NSMutableSet_minusSet));
    objc_add_instance_method(g_nsmutset_cls, "intersectSet:",
                             reinterpret_cast<void*>(imp_NSMutableSet_intersectSet));

    // 2. NSCache
    g_nscache_cls = objc_register_builtin_class("NSCache", nsObj);
    objc_add_class_method(g_nscache_cls, "alloc", reinterpret_cast<void*>(imp_NSCache_alloc));
    objc_add_class_method(g_nscache_cls, "new", reinterpret_cast<void*>(imp_NSCache_alloc));
    objc_add_instance_method(g_nscache_cls, "init", reinterpret_cast<void*>(imp_NSCache_init));
    objc_add_instance_method(g_nscache_cls, "setObject:forKey:",
                             reinterpret_cast<void*>(imp_NSCache_setObjectForKey));
    objc_add_instance_method(g_nscache_cls, "setObject:forKey:cost:",
                             reinterpret_cast<void*>(imp_NSCache_setObjectForKeyCost));
    objc_add_instance_method(g_nscache_cls, "objectForKey:",
                             reinterpret_cast<void*>(imp_NSCache_objectForKey));
    objc_add_instance_method(g_nscache_cls, "removeObjectForKey:",
                             reinterpret_cast<void*>(imp_NSCache_removeObjectForKey));
    objc_add_instance_method(g_nscache_cls, "removeAllObjects",
                             reinterpret_cast<void*>(imp_NSCache_removeAllObjects));
    objc_add_instance_method(g_nscache_cls, "setCountLimit:",
                             reinterpret_cast<void*>(imp_NSCache_setCountLimit));
    objc_add_instance_method(g_nscache_cls, "countLimit",
                             reinterpret_cast<void*>(imp_NSCache_countLimit));
    objc_add_instance_method(g_nscache_cls, "setTotalCostLimit:",
                             reinterpret_cast<void*>(imp_NSCache_setTotalCostLimit));
    objc_add_instance_method(g_nscache_cls, "totalCostLimit",
                             reinterpret_cast<void*>(imp_NSCache_totalCostLimit));
    objc_add_instance_method(g_nscache_cls, "setName:",
                             reinterpret_cast<void*>(imp_NSCache_setName));
    objc_add_instance_method(g_nscache_cls, "name",
                             reinterpret_cast<void*>(imp_NSCache_name));
    objc_add_instance_method(g_nscache_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_NSCache_setDelegate));
    objc_add_instance_method(g_nscache_cls, "delegate",
                             reinterpret_cast<void*>(imp_NSCache_delegate));

    // 3. NSLock / NSRecursiveLock / NSCondition
    g_nslock_cls = objc_register_builtin_class("NSLock", nsObj);
    objc_add_class_method(g_nslock_cls, "alloc", reinterpret_cast<void*>(imp_NSLock_alloc));
    objc_add_class_method(g_nslock_cls, "new", reinterpret_cast<void*>(imp_NSLock_alloc));
    objc_add_instance_method(g_nslock_cls, "init", reinterpret_cast<void*>(imp_NSLock_init));
    objc_add_instance_method(g_nslock_cls, "lock", reinterpret_cast<void*>(imp_NSLock_lock));
    objc_add_instance_method(g_nslock_cls, "unlock", reinterpret_cast<void*>(imp_NSLock_unlock));
    objc_add_instance_method(g_nslock_cls, "tryLock", reinterpret_cast<void*>(imp_NSLock_tryLock));
    objc_add_instance_method(g_nslock_cls, "setName:", reinterpret_cast<void*>(imp_NSLock_setName));
    objc_add_instance_method(g_nslock_cls, "name", reinterpret_cast<void*>(imp_NSLock_name));

    g_nsreclock_cls = objc_register_builtin_class("NSRecursiveLock", nsObj);
    objc_add_class_method(g_nsreclock_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSRecursiveLock_alloc));
    objc_add_class_method(g_nsreclock_cls, "new",
                          reinterpret_cast<void*>(imp_NSRecursiveLock_alloc));
    objc_add_instance_method(g_nsreclock_cls, "init",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_init));
    objc_add_instance_method(g_nsreclock_cls, "lock",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_lock));
    objc_add_instance_method(g_nsreclock_cls, "unlock",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_unlock));
    objc_add_instance_method(g_nsreclock_cls, "tryLock",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_tryLock));
    objc_add_instance_method(g_nsreclock_cls, "setName:",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_setName));
    objc_add_instance_method(g_nsreclock_cls, "name",
                             reinterpret_cast<void*>(imp_NSRecursiveLock_name));

    g_nscond_cls = objc_register_builtin_class("NSCondition", nsObj);
    objc_add_class_method(g_nscond_cls, "alloc", reinterpret_cast<void*>(imp_NSCondition_alloc));
    objc_add_class_method(g_nscond_cls, "new", reinterpret_cast<void*>(imp_NSCondition_alloc));
    objc_add_instance_method(g_nscond_cls, "init", reinterpret_cast<void*>(imp_NSCondition_init));
    objc_add_instance_method(g_nscond_cls, "lock", reinterpret_cast<void*>(imp_NSCondition_lock));
    objc_add_instance_method(g_nscond_cls, "unlock",
                             reinterpret_cast<void*>(imp_NSCondition_unlock));
    objc_add_instance_method(g_nscond_cls, "tryLock",
                             reinterpret_cast<void*>(imp_NSCondition_tryLock));
    objc_add_instance_method(g_nscond_cls, "wait", reinterpret_cast<void*>(imp_NSCondition_wait));
    objc_add_instance_method(g_nscond_cls, "waitUntilDate:",
                             reinterpret_cast<void*>(imp_NSCondition_waitUntilDate));
    objc_add_instance_method(g_nscond_cls, "signal",
                             reinterpret_cast<void*>(imp_NSCondition_signal));
    objc_add_instance_method(g_nscond_cls, "broadcast",
                             reinterpret_cast<void*>(imp_NSCondition_broadcast));
    objc_add_instance_method(g_nscond_cls, "setName:",
                             reinterpret_cast<void*>(imp_NSCondition_setName));
    objc_add_instance_method(g_nscond_cls, "name", reinterpret_cast<void*>(imp_NSCondition_name));

    // 4. NSThread
    g_nsthread_cls = objc_register_builtin_class("NSThread", nsObj);
    objc_add_class_method(g_nsthread_cls, "alloc", reinterpret_cast<void*>(imp_NSThread_alloc));
    objc_add_class_method(g_nsthread_cls, "new", reinterpret_cast<void*>(imp_NSThread_alloc));
    objc_add_class_method(g_nsthread_cls, "isMainThread",
                          reinterpret_cast<void*>(imp_NSThread_classIsMainThread));
    objc_add_class_method(g_nsthread_cls, "currentThread",
                          reinterpret_cast<void*>(imp_NSThread_currentThread));
    objc_add_class_method(g_nsthread_cls, "mainThread",
                          reinterpret_cast<void*>(imp_NSThread_mainThread));
    objc_add_class_method(g_nsthread_cls, "sleepForTimeInterval:",
                          reinterpret_cast<void*>(imp_NSThread_sleepForTimeInterval));
    objc_add_class_method(g_nsthread_cls, "detachNewThreadSelector:toTarget:withObject:",
                          reinterpret_cast<void*>(imp_NSThread_detachNewThreadSelector));
    objc_add_instance_method(g_nsthread_cls, "init", reinterpret_cast<void*>(imp_NSThread_init));
    objc_add_instance_method(g_nsthread_cls, "isMainThread",
                             reinterpret_cast<void*>(imp_NSThread_instIsMainThread));
    objc_add_instance_method(g_nsthread_cls, "setName:",
                             reinterpret_cast<void*>(imp_NSThread_setName));
    objc_add_instance_method(g_nsthread_cls, "name", reinterpret_cast<void*>(imp_NSThread_name));
    objc_add_instance_method(g_nsthread_cls, "isExecuting",
                             reinterpret_cast<void*>(imp_NSThread_isExecuting));
    objc_add_instance_method(g_nsthread_cls, "isFinished",
                             reinterpret_cast<void*>(imp_NSThread_isFinished));
    objc_add_instance_method(g_nsthread_cls, "isCancelled",
                             reinterpret_cast<void*>(imp_NSThread_isCancelled));
    objc_add_instance_method(g_nsthread_cls, "cancel",
                             reinterpret_cast<void*>(imp_NSThread_cancel));

    if (!g_main_thread_obj) {
        g_main_thread_obj = new BirThreadObj();
        g_main_thread_obj->hdr.isa = g_nsthread_cls;
        g_main_thread_obj->hdr.refcount = 1000000;
        g_main_thread_obj->hdr.kind = kKindBirThread;
        g_main_thread_obj->tid = g_main_pthread;
        g_main_thread_obj->is_main = true;
        g_main_thread_obj->executing = true;
        g_main_thread_obj->name = "main";
    }

    // 5. NSCharacterSet
    g_nscharset_cls = objc_register_builtin_class("NSCharacterSet", nsObj);
    objc_add_class_method(g_nscharset_cls, "whitespaceCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_whitespace));
    objc_add_class_method(g_nscharset_cls, "whitespaceAndNewlineCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_whitespaceAndNewline));
    objc_add_class_method(g_nscharset_cls, "newlineCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_newline));
    objc_add_class_method(g_nscharset_cls, "decimalDigitCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_decimalDigit));
    objc_add_class_method(g_nscharset_cls, "alphanumericCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_alphanumeric));
    objc_add_class_method(g_nscharset_cls, "letterCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_letter));
    objc_add_class_method(g_nscharset_cls, "uppercaseLetterCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_uppercaseLetter));
    objc_add_class_method(g_nscharset_cls, "lowercaseLetterCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_lowercaseLetter));
    objc_add_class_method(g_nscharset_cls, "punctuationCharacterSet",
                          reinterpret_cast<void*>(imp_NSCharacterSet_punctuation));
    objc_add_class_method(g_nscharset_cls, "characterSetWithCharactersInString:",
                          reinterpret_cast<void*>(imp_NSCharacterSet_withCharactersInString));
    objc_add_instance_method(g_nscharset_cls, "characterIsMember:",
                             reinterpret_cast<void*>(imp_NSCharacterSet_characterIsMember));
    objc_add_instance_method(g_nscharset_cls, "invertedSet",
                             reinterpret_cast<void*>(imp_NSCharacterSet_invertedSet));

    if (!g_cs_whitespace) {
        g_cs_whitespace = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_chars(g_cs_whitespace, " \t");
    }
    if (!g_cs_whitespace_newline) {
        g_cs_whitespace_newline = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_chars(g_cs_whitespace_newline, " \t\n\r\v\f");
    }
    if (!g_cs_newline) {
        g_cs_newline = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_chars(g_cs_newline, "\n\r\v\f");
    }
    if (!g_cs_decimal) {
        g_cs_decimal = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_range(g_cs_decimal, '0', '9');
    }
    if (!g_cs_alnum) {
        g_cs_alnum = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_range(g_cs_alnum, '0', '9');
        charset_mark_range(g_cs_alnum, 'A', 'Z');
        charset_mark_range(g_cs_alnum, 'a', 'z');
    }
    if (!g_cs_letter) {
        g_cs_letter = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_range(g_cs_letter, 'A', 'Z');
        charset_mark_range(g_cs_letter, 'a', 'z');
    }
    if (!g_cs_uppercase) {
        g_cs_uppercase = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_range(g_cs_uppercase, 'A', 'Z');
    }
    if (!g_cs_lowercase) {
        g_cs_lowercase = make_charset_obj(g_nscharset_cls, 1000000);
        charset_mark_range(g_cs_lowercase, 'a', 'z');
    }
    if (!g_cs_punctuation) {
        g_cs_punctuation = make_charset_obj(g_nscharset_cls, 1000000);
        for (unsigned int c = 0u; c < 128u; ++c) {
            if (ispunct(static_cast<int>(c)) != 0) {
                g_cs_punctuation->bitmap[c] = 1u;
            }
        }
    }

    // 6. 向已有 NSString 类挂载高频实例方法（通过 objc_getClass("NSString") 获取）
    ObjcClass* nsStr = get_cls("NSString");
    if (!nsStr) {
        nsStr = objc_register_builtin_class("NSString", nsObj);
    }
    objc_add_instance_method(nsStr, "hasPrefix:",
                             reinterpret_cast<void*>(imp_NSString_hasPrefix));
    objc_add_instance_method(nsStr, "hasSuffix:",
                             reinterpret_cast<void*>(imp_NSString_hasSuffix));
    objc_add_instance_method(nsStr, "containsString:",
                             reinterpret_cast<void*>(imp_NSString_containsString));
    objc_add_instance_method(nsStr, "componentsSeparatedByString:",
                             reinterpret_cast<void*>(imp_NSString_componentsSeparatedByString));
    objc_add_instance_method(
        nsStr, "componentsSeparatedByCharactersInSet:",
        reinterpret_cast<void*>(imp_NSString_componentsSeparatedByCharactersInSet));
    objc_add_instance_method(nsStr, "stringByTrimmingCharactersInSet:",
                             reinterpret_cast<void*>(imp_NSString_stringByTrimmingCharactersInSet));
    objc_add_instance_method(nsStr, "substringFromIndex:",
                             reinterpret_cast<void*>(imp_NSString_substringFromIndex));
    objc_add_instance_method(nsStr, "substringToIndex:",
                             reinterpret_cast<void*>(imp_NSString_substringToIndex));
    objc_add_instance_method(nsStr, "lowercaseString",
                             reinterpret_cast<void*>(imp_NSString_lowercaseString));
    objc_add_instance_method(nsStr, "uppercaseString",
                             reinterpret_cast<void*>(imp_NSString_uppercaseString));
    objc_add_instance_method(nsStr, "stringByReplacingOccurrencesOfString:withString:",
                             reinterpret_cast<void*>(imp_NSString_stringByReplacing));
    objc_add_instance_method(nsStr, "intValue",
                             reinterpret_cast<void*>(imp_NSString_intValue));
    objc_add_instance_method(nsStr, "integerValue",
                             reinterpret_cast<void*>(imp_NSString_integerValue));
    objc_add_instance_method(nsStr, "longLongValue",
                             reinterpret_cast<void*>(imp_NSString_integerValue));
    objc_add_instance_method(nsStr, "doubleValue",
                             reinterpret_cast<void*>(imp_NSString_doubleValue));
    objc_add_instance_method(nsStr, "floatValue",
                             reinterpret_cast<void*>(imp_NSString_floatValue));
    objc_add_instance_method(nsStr, "boolValue",
                             reinterpret_cast<void*>(imp_NSString_boolValue));
    objc_add_instance_method(nsStr, "dataUsingEncoding:",
                             reinterpret_cast<void*>(imp_NSString_dataUsingEncoding));
    objc_add_instance_method(nsStr, "isEqual:",
                             reinterpret_cast<void*>(imp_NSString_isEqualObj));
    objc_add_instance_method(nsStr, "hash",
                             reinterpret_cast<void*>(imp_NSString_hash));
}


extern "C" bool bir_collections_cleanup_container(void* obj, uint32_t kind) {
    if (!obj) return false;
    if (kind == kKindBirSet) {
        auto* s = static_cast<BirSetObj*>(obj);
        std::vector<void*> items;
        items.swap(s->items);
        s->str_index.clear();
        s->ptr_index.clear();
        for (void* p : items) if (p) objc_rt_release(p);
        delete s;
        return true;
    }
    return false;
}

} // namespace bir
