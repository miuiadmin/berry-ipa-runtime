// 洁净室 Swift 5/6 ARM64 运行时 ABI 垫片（libswiftCore.dylib 核心入口）：
// 覆盖 Swift 对象堆分配、强/弱引用 ARC、swift_once、独占访问检查、Error 与 ObjC 互操作桥接。
#include "bir/diag.h"
#include "bir/asm_sym.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"

#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" uint64_t bir_swift_isa_mask_value = ~7ull;

namespace bir {
namespace {

// 标准 Swift HeapObject 头部布局（16 字节：metadata 指针 + 64 位内联引用计数）
struct SwiftHeapObject {
    const void* metadata;
    std::atomic<int64_t> refcount;
};

struct SwiftWeakReference {
    std::atomic<SwiftHeapObject*> ptr;
};

std::atomic<int> g_trace_active{0};
static inline bool trace_on() { return g_trace_active.load(std::memory_order_relaxed) != 0; }
static inline void trace_log(const char* what, const void* a, const void* b, void* ra) {
    if (!trace_on()) return;
    bir_diag_log(BIR_DIAG_INFO, "trace", "%s a=%p b=%p ra=%p", what, a, b, ra);
}

SwiftHeapObject* rt_swift_allocObject(const void* metadata, size_t required_size, size_t required_align_mask) {
    size_t sz = (required_size < sizeof(SwiftHeapObject)) ? sizeof(SwiftHeapObject) : required_size;
    size_t align = required_align_mask + 1u;
    if (align < 16u) align = 16u;
    void* mem = nullptr;
    mem = bir::low_alloc(sz, align);
    if (!mem) return nullptr;
    memset(mem, 0, sz);
    auto* obj = static_cast<SwiftHeapObject*>(mem);
    obj->metadata = metadata;
    obj->refcount.store(1, std::memory_order_relaxed);
    if (!metadata || (required_size >= 900u && required_size <= 1100u)) {
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "allocodd obj=%p meta=%p size=%zu ra=%p",
                     obj, metadata, required_size, __builtin_return_address(0));
    }
    if (required_size == 40u) {
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "alloc40 obj=%p meta=%p ra=%p",
                     obj, metadata, __builtin_return_address(0));
    }
    if (required_size == 48u) {
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "alloc48 obj=%p meta=%p ra=%p",
                     obj, metadata,
                     __builtin_return_address(0));
    }
    if (metadata && !bir::low_contains(metadata)) {
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "allocnl obj=%p meta=%p size=%zu ra=%p",
                     obj, metadata, required_size, __builtin_return_address(0));
    }
    if (metadata && bir::low_contains(metadata)) {
        const void* desc = nullptr;
        memcpy(&desc, static_cast<const uint8_t*>(metadata) + 8u, sizeof(desc));
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                     "alloclow obj=%p meta=%p size=%zu desc=%p ra=%p",
                     obj, metadata, required_size, desc,
                     __builtin_return_address(0));
    }
    // trace flood intentionally disabled for stable startup logs.
    if (required_size == 0x88u && metadata) {
        const void* slot50 = nullptr;
        uint64_t off60 = 0u;
        memcpy(&slot50, static_cast<const uint8_t*>(metadata) + 0x50, sizeof(slot50));
        memcpy(&off60, static_cast<const uint8_t*>(metadata) + 0x60, sizeof(off60));
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "alloc88 obj=%p meta=%p slot50=%p off60=%llu",
                     obj, metadata, slot50, (unsigned long long)off60);
    }
    return obj;
}

bool is_low_swift_object(const SwiftHeapObject* obj) {
    if (!obj) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & 0x7u) != 0u) return false;
    return bir::low_contains(obj);
}

void rt_swift_deallocObject(SwiftHeapObject* obj, size_t, size_t) {
    if (is_low_swift_object(obj)) bir::low_free(obj);
}

extern "C" int bir_objc_guest_retain(void* obj);
extern "C" int bir_objc_guest_release(void* obj);

SwiftHeapObject* rt_swift_retain(SwiftHeapObject* obj) {
    uintptr_t b20 = 0, a20 = 0;
    b20 = bir_asm_read_x20();
    trace_log("retain", obj, nullptr, __builtin_return_address(0));
    if (is_low_swift_object(obj)) {
        obj->refcount.fetch_add(1, std::memory_order_relaxed);
    } else if (obj) {
        bir_objc_guest_retain(const_cast<void*>(reinterpret_cast<const void*>(obj)));
    }
    a20 = bir_asm_read_x20();
    if (b20 != a20) {
        bir_diag_log(BIR_DIAG_WARN, "abi", "retain clobber x20 %p -> %p obj=%p",
                     reinterpret_cast<void*>(b20), reinterpret_cast<void*>(a20), obj);
    }
    return obj;
}

SwiftHeapObject* rt_swift_retain_n(SwiftHeapObject* obj, uint32_t n) {
    if (!n || !obj) return obj;
    if (is_low_swift_object(obj)) {
        obj->refcount.fetch_add((int64_t)n, std::memory_order_relaxed);
    } else {
        for (uint32_t i = 0; i < n; ++i)
            bir_objc_guest_retain(const_cast<void*>(reinterpret_cast<const void*>(obj)));
    }
    return obj;
}

void rt_swift_release(SwiftHeapObject* obj) {
    trace_log("release", obj, nullptr, __builtin_return_address(0));
    if (!obj) return;
    if (is_low_swift_object(obj)) {
        if (obj->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            bir::low_free(obj);
        }
    } else {
        bir_objc_guest_release(const_cast<void*>(reinterpret_cast<const void*>(obj)));
    }
}

void rt_swift_release_n(SwiftHeapObject* obj, uint32_t n) {
    if (!n || !obj) return;
    if (is_low_swift_object(obj)) {
        if (obj->refcount.fetch_sub((int64_t)n, std::memory_order_acq_rel) <= (int64_t)n) {
            bir::low_free(obj);
        }
    } else {
        for (uint32_t i = 0; i < n; ++i)
            bir_objc_guest_release(const_cast<void*>(reinterpret_cast<const void*>(obj)));
    }
}

// Tagged pointer / ObjC-Swift 桥接对象引用计数（最高位或低位标记直接透传）
void* rt_swift_bridgeObjectRetain(void* obj) {
    trace_log("bridgeRetain", obj, nullptr, __builtin_return_address(0));
    uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (!bits || (bits & (1ull << 63)) || (bits & 0x7u)) return obj;
    return rt_swift_retain(reinterpret_cast<SwiftHeapObject*>(obj));
}

void rt_swift_bridgeObjectRelease(void* obj) {
    trace_log("bridgeRelease", obj, nullptr, __builtin_return_address(0));
    uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (!bits || (bits & (1ull << 63)) || (bits & 0x7u)) return;
    rt_swift_release(reinterpret_cast<SwiftHeapObject*>(obj));
}

extern "C" void bir_bridge_retain_probe_impl(void* obj, uintptr_t c8, uintptr_t c24,
                                              uintptr_t caller_ra) {
    rt_swift_bridgeObjectRetain(obj);
    if (obj == reinterpret_cast<void*>(2)) {
        bir_diag_log(BIR_DIAG_INFO, "brel2",
                     "ra=%p r8=%p r24=%p", (void*)caller_ra, (void*)c8, (void*)c24);
        if (c8 >= 0x10000u && bir::low_contains(reinterpret_cast<void*>(c8))) {
            const uint64_t* w = reinterpret_cast<const uint64_t*>(c8);
            bir_diag_log(BIR_DIAG_INFO, "brel2",
                         "src: %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx",
                         (unsigned long long)w[0], (unsigned long long)w[1],
                         (unsigned long long)w[2], (unsigned long long)w[3],
                         (unsigned long long)w[4], (unsigned long long)w[5],
                         (unsigned long long)w[6], (unsigned long long)w[7],
                         (unsigned long long)w[8], (unsigned long long)w[9]);
        }
        if (c24 >= 0x10000u && bir::low_contains(reinterpret_cast<void*>(c24))) {
            const uint64_t* w = reinterpret_cast<const uint64_t*>(c24);
            bir_diag_log(BIR_DIAG_INFO, "brel2",
                         "self70: %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx",
                         (unsigned long long)w[14], (unsigned long long)w[15],
                         (unsigned long long)w[16], (unsigned long long)w[17],
                         (unsigned long long)w[18], (unsigned long long)w[19],
                         (unsigned long long)w[20], (unsigned long long)w[21],
                         (unsigned long long)w[22], (unsigned long long)w[23]);
        }
    }
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_bridge_retain_probe_naked() {
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n\t"
        "mov x29, sp\n\t"
        "mov x2, x24\n\t"
        "mov x1, x8\n\t"
        "ldr x3, [sp, #8]\n\t"
        "bl " BIR_ASM_SYM("bir_bridge_retain_probe_impl") "\n\t"
        "ldp x29, x30, [sp], #16\n\t"
        "ret\n\t");
}
#else
extern "C" void* bir_bridge_retain_probe_naked(void* obj) {
    return rt_swift_bridgeObjectRetain(obj);
}
#endif

extern "C" void bir_brel_impl(void* obj, uintptr_t gx29) {
    const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if ((ra & 0xfffull) == 0x960ull && gx29) {
        const uint64_t* a = reinterpret_cast<const uint64_t*>(gx29 - 0xa8u);
        bir_diag_log(BIR_DIAG_INFO, "dbgslot", "brel ra=%p gx29=%p s-a8=%llx s-a0=%llx s-98=%llx",
                     (void*)ra, (void*)gx29,
                     (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2]);
    }
    rt_swift_bridgeObjectRelease(obj);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_brel_naked() {
    __asm__ volatile("mov x1, x29\n\tb " BIR_ASM_SYM("bir_brel_impl") "\n\t");
}
#else
extern "C" void bir_brel_naked(void* obj) {
    rt_swift_bridgeObjectRelease(obj);
}
#endif

SwiftWeakReference* rt_swift_weakInit(SwiftWeakReference* ref, SwiftHeapObject* val) {
    trace_log("weakInit", ref, val, __builtin_return_address(0));
    if (ref) ref->ptr.store(val, std::memory_order_release);
    return ref;
}

SwiftHeapObject* rt_swift_weakLoadStrong(SwiftWeakReference* ref) {
    if (!ref) return nullptr;
    uintptr_t ifp = 0;
    ifp = bir_asm_read_x29();
    uintptr_t gfp = ifp ? *reinterpret_cast<uintptr_t*>(ifp) : 0;
    uintptr_t grt = (gfp && (gfp & 7u) == 0u) ? *reinterpret_cast<uintptr_t*>(gfp + 8u) : 0;
    bir_diag_log(BIR_DIAG_INFO, "trace", "weakLoadStrong ref=%p ret=%p gfp=%p", ref, (void*)grt, (void*)gfp);
    SwiftHeapObject* p = ref->ptr.load(std::memory_order_acquire);
    return rt_swift_retain(p);
}

void rt_swift_weakDestroy(SwiftWeakReference* ref) {
    trace_log("weakDestroy", ref, nullptr, __builtin_return_address(0));
    if (ref) ref->ptr.store(nullptr, std::memory_order_release);
}

void rt_swift_once(int64_t* predicate, void (*fn)(void*), void* ctx) {
    if (!predicate || !fn) return;
    auto* a = reinterpret_cast<std::atomic<int64_t>*>(predicate);
    int64_t expected = 0;
    if (a->compare_exchange_strong(expected, -1)) fn(ctx);
}

struct BirAccessRec { uintptr_t addr, lr, x1; };
static thread_local BirAccessRec g_access_ring[32] = {};
static thread_local uint32_t g_access_ring_n = 0;
void rt_swift_beginAccess(void* addr, void* x1, uintptr_t, void*) {
    void* ra_ = __builtin_return_address(0);
    trace_log("beginAccess", addr, x1, ra_);
    if ((reinterpret_cast<uintptr_t>(ra_) & 0xfffull) == 0x1d8ull && x1) {
        uintptr_t base = reinterpret_cast<uintptr_t>(x1);
        uint64_t v22 = *reinterpret_cast<const uint64_t*>(base + 0x68u);
        uint64_t v19 = *reinterpret_cast<const uint64_t*>(base + 0x80u);
        uint64_t v29 = *reinterpret_cast<const uint64_t*>(base + 0x88u);
        bir_diag_log(BIR_DIAG_INFO, "dbgslot", "x1=%p v22=%llx v19=%llx v29=%llx",
                     x1, (unsigned long long)v22, (unsigned long long)v19, (unsigned long long)v29);
    }
    const uint32_t i = (g_access_ring_n++) & 31u;
    g_access_ring[i] = {reinterpret_cast<uintptr_t>(addr),
                        reinterpret_cast<uintptr_t>(__builtin_return_address(0)),
                        reinterpret_cast<uintptr_t>(x1)};
}
extern "C" uint32_t bir_access_ring_n() { return g_access_ring_n; }
extern "C" int bir_trace_active() { return g_trace_active.load(std::memory_order_relaxed); }
extern "C" void bir_access_ring_get(uint32_t back, uintptr_t* addr, uintptr_t* lr, uintptr_t* x1) {
    if (back >= 32u || back >= g_access_ring_n) { *addr = *lr = *x1 = 0; return; }
    const uint32_t i = (g_access_ring_n - 1u - back) & 31u;
    *addr = g_access_ring[i].addr; *lr = g_access_ring[i].lr; *x1 = g_access_ring[i].x1;
}
void rt_swift_endAccess(void* p) { trace_log("endAccess", p, nullptr, __builtin_return_address(0)); }
void rt_swift_willThrow(void*) {}

void* rt_swift_getInitializedObjCClass(void* cls) { return cls; }
void* rt_swift_getObjCClassMetadata(void* cls) { return bir::objc_swift_metadata_for_isa(cls); }

} // namespace
extern "C" SwiftHeapObject* bir_weakload_impl(SwiftWeakReference* ref, uintptr_t gfp) {
    if (gfp && (gfp & 7u) == 0u) {
        const uintptr_t saved_fp = *reinterpret_cast<const uintptr_t*>(gfp);
        const uintptr_t ret = *reinterpret_cast<const uintptr_t*>(gfp + 8u);
        bir_diag_log(BIR_DIAG_INFO, "trace", "weakNaked ref=%p gfp=%p savedfp=%p ret=%p",
                     ref, (void*)gfp, (void*)saved_fp, (void*)ret);
    }
    return rt_swift_weakLoadStrong(ref);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) SwiftHeapObject* bir_weakload_naked() {
    __asm__ volatile("mov x1, x29\n\tb " BIR_ASM_SYM("bir_weakload_impl") "\n\t");
}
#else
extern "C" SwiftHeapObject* bir_weakload_naked(SwiftWeakReference* ref) {
    return rt_swift_weakLoadStrong(ref);
}
#endif

extern "C" void bir_swift_low_retain(void* obj) {
    rt_swift_retain(static_cast<SwiftHeapObject*>(obj));
}
extern "C" void bir_swift_low_release(void* obj) {
    rt_swift_release(static_cast<SwiftHeapObject*>(obj));
}

} // namespace bir

extern "C" void* bir_resolve_swift_symbol(const char* s) {
    if (strcmp(s, "swift_allocObject") == 0) return reinterpret_cast<void*>(bir::rt_swift_allocObject);
    if (strcmp(s, "swift_deallocObject") == 0 || strcmp(s, "swift_deallocClassInstance") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deallocObject);
    if (strcmp(s, "swift_retain") == 0 || strcmp(s, "swift_unknownObjectRetain") == 0 ||
        strcmp(s, "swift_errorRetain") == 0) return reinterpret_cast<void*>(bir::rt_swift_retain);
    if (strcmp(s, "swift_retain_n") == 0) return reinterpret_cast<void*>(bir::rt_swift_retain_n);
    if (strcmp(s, "swift_release") == 0 || strcmp(s, "swift_unknownObjectRelease") == 0 ||
        strcmp(s, "swift_errorRelease") == 0) return reinterpret_cast<void*>(bir::rt_swift_release);
    if (strcmp(s, "swift_release_n") == 0) return reinterpret_cast<void*>(bir::rt_swift_release_n);
    if (strcmp(s, "swift_bridgeObjectRetain") == 0) return reinterpret_cast<void*>(bir::bir_bridge_retain_probe_naked);
    if (strcmp(s, "swift_bridgeObjectRelease") == 0) return reinterpret_cast<void*>(reinterpret_cast<void*>(&bir::bir_brel_naked));
    if (strcmp(s, "swift_weakInit") == 0) return reinterpret_cast<void*>(bir::rt_swift_weakInit);
    if (strcmp(s, "swift_weakLoadStrong") == 0) return reinterpret_cast<void*>(reinterpret_cast<void*>(&bir::bir_weakload_naked));
    if (strcmp(s, "swift_weakDestroy") == 0) return reinterpret_cast<void*>(bir::rt_swift_weakDestroy);
    if (strcmp(s, "swift_once") == 0) return reinterpret_cast<void*>(bir::rt_swift_once);
    if (strcmp(s, "swift_beginAccess") == 0) return reinterpret_cast<void*>(bir::rt_swift_beginAccess);
    if (strcmp(s, "swift_endAccess") == 0) return reinterpret_cast<void*>(bir::rt_swift_endAccess);
    if (strcmp(s, "swift_willThrow") == 0) return reinterpret_cast<void*>(bir::rt_swift_willThrow);
    if (strcmp(s, "swift_getInitializedObjCClass") == 0) return reinterpret_cast<void*>(bir::rt_swift_getInitializedObjCClass);
    if (strcmp(s, "swift_getObjCClassMetadata") == 0) return reinterpret_cast<void*>(bir::rt_swift_getObjCClassMetadata);
    if (strcmp(s, "swift_isaMask") == 0 || strcmp(s, "_swift_isaMask") == 0)
        return reinterpret_cast<void*>(&bir_swift_isa_mask_value);
    return nullptr;
}
