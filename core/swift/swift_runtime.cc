// 洁净室 Swift 5/6 ARM64 运行时 ABI 垫片（libswiftCore.dylib 核心入口）：
// 覆盖 Swift 对象堆分配、强/弱引用 ARC、swift_once、独占访问检查、Error 与 ObjC 互操作桥接。
#include "bir/objc.h"

#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

SwiftHeapObject* rt_swift_allocObject(const void* metadata, size_t required_size, size_t required_align_mask) {
    size_t sz = (required_size < sizeof(SwiftHeapObject)) ? sizeof(SwiftHeapObject) : required_size;
    size_t align = required_align_mask + 1u;
    if (align < 16u) align = 16u;
    void* mem = nullptr;
    if (posix_memalign(&mem, align, sz) != 0 || !mem) return nullptr;
    memset(mem, 0, sz);
    auto* obj = static_cast<SwiftHeapObject*>(mem);
    obj->metadata = metadata;
    obj->refcount.store(1, std::memory_order_relaxed);
    return obj;
}

void rt_swift_deallocObject(SwiftHeapObject* obj, size_t, size_t) {
    if (obj) free(obj);
}

SwiftHeapObject* rt_swift_retain(SwiftHeapObject* obj) {
    if (obj) obj->refcount.fetch_add(1, std::memory_order_relaxed);
    return obj;
}

SwiftHeapObject* rt_swift_retain_n(SwiftHeapObject* obj, uint32_t n) {
    if (obj && n) obj->refcount.fetch_add((int64_t)n, std::memory_order_relaxed);
    return obj;
}

void rt_swift_release(SwiftHeapObject* obj) {
    if (!obj) return;
    if (obj->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        free(obj);
    }
}

void rt_swift_release_n(SwiftHeapObject* obj, uint32_t n) {
    if (!obj || !n) return;
    if (obj->refcount.fetch_sub((int64_t)n, std::memory_order_acq_rel) <= (int64_t)n) {
        free(obj);
    }
}

// Tagged pointer / ObjC-Swift 桥接对象引用计数（最高位或低位标记直接透传）
void* rt_swift_bridgeObjectRetain(void* obj) {
    uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (!bits || (bits & (1ull << 63)) || (bits & 0x7u)) return obj;
    return rt_swift_retain(reinterpret_cast<SwiftHeapObject*>(obj));
}

void rt_swift_bridgeObjectRelease(void* obj) {
    uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (!bits || (bits & (1ull << 63)) || (bits & 0x7u)) return;
    rt_swift_release(reinterpret_cast<SwiftHeapObject*>(obj));
}

SwiftWeakReference* rt_swift_weakInit(SwiftWeakReference* ref, SwiftHeapObject* val) {
    if (ref) ref->ptr.store(val, std::memory_order_release);
    return ref;
}

SwiftHeapObject* rt_swift_weakLoadStrong(SwiftWeakReference* ref) {
    if (!ref) return nullptr;
    SwiftHeapObject* p = ref->ptr.load(std::memory_order_acquire);
    return rt_swift_retain(p);
}

void rt_swift_weakDestroy(SwiftWeakReference* ref) {
    if (ref) ref->ptr.store(nullptr, std::memory_order_release);
}

void rt_swift_once(int64_t* predicate, void (*fn)(void*), void* ctx) {
    if (!predicate || !fn) return;
    auto* a = reinterpret_cast<std::atomic<int64_t>*>(predicate);
    int64_t expected = 0;
    if (a->compare_exchange_strong(expected, -1)) fn(ctx);
}

void rt_swift_beginAccess(void*, void*, uintptr_t, void*) {}
void rt_swift_endAccess(void*) {}
void rt_swift_willThrow(void*) {}

void* rt_swift_getInitializedObjCClass(void* cls) { return cls; }
void* rt_swift_getObjCClassMetadata(void* cls) { return cls; }

} // namespace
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
    if (strcmp(s, "swift_bridgeObjectRetain") == 0) return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRetain);
    if (strcmp(s, "swift_bridgeObjectRelease") == 0) return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRelease);
    if (strcmp(s, "swift_weakInit") == 0) return reinterpret_cast<void*>(bir::rt_swift_weakInit);
    if (strcmp(s, "swift_weakLoadStrong") == 0) return reinterpret_cast<void*>(bir::rt_swift_weakLoadStrong);
    if (strcmp(s, "swift_weakDestroy") == 0) return reinterpret_cast<void*>(bir::rt_swift_weakDestroy);
    if (strcmp(s, "swift_once") == 0) return reinterpret_cast<void*>(bir::rt_swift_once);
    if (strcmp(s, "swift_beginAccess") == 0) return reinterpret_cast<void*>(bir::rt_swift_beginAccess);
    if (strcmp(s, "swift_endAccess") == 0) return reinterpret_cast<void*>(bir::rt_swift_endAccess);
    if (strcmp(s, "swift_willThrow") == 0) return reinterpret_cast<void*>(bir::rt_swift_willThrow);
    if (strcmp(s, "swift_getInitializedObjCClass") == 0) return reinterpret_cast<void*>(bir::rt_swift_getInitializedObjCClass);
    if (strcmp(s, "swift_getObjCClassMetadata") == 0) return reinterpret_cast<void*>(bir::rt_swift_getObjCClassMetadata);
    return nullptr;
}
