// Apple Blocks 运行时 ABI（libsystem_blocks.dylib）：
// 完整兼容 clang/Xcode 生成的 Block_layout、_NSConcreteStackBlock / _NSConcreteGlobalBlock /
// _NSConcreteMallocBlock、_Block_copy / _Block_release / _Block_object_assign / _Block_object_dispose。
#include "bir/objc.h"

#include <atomic>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace bir {

constexpr int32_t kBlockNeedsFree       = (1 << 24);
constexpr int32_t kBlockHasCopyDispose  = (1 << 25);
constexpr int32_t kBlockIsGlobal        = (1 << 28);
constexpr int32_t kBlockRefcountMask    = 0xFFFE;

struct BlockDescriptor1 {
    uintptr_t reserved;
    uintptr_t size;
};

struct BlockDescriptor2 {
    void (*copy)(void* dst, const void* src);
    void (*dispose)(const void* src);
};

struct BlockLayout {
    void* isa;
    volatile int32_t flags;
    int32_t reserved;
    void (*invoke)(void*, ...);
    BlockDescriptor1* descriptor;
};

// 导出给 Mach-O 绑定的三大 Apple Block isa 符号
void* g_ns_concrete_stack_block[32]{};
void* g_ns_concrete_global_block[32]{};
void* g_ns_concrete_malloc_block[32]{};

void invoke_block_void(void* blk) {
    if (!blk) return;
    auto* b = static_cast<BlockLayout*>(blk);
    if (b->invoke) {
        reinterpret_cast<void (*)(void*)>(b->invoke)(b);
    }
}

} // namespace bir

extern "C" void bir_block_invoke_with_arg(void* blk, void* arg) {
    if (!blk) return;
    auto* b = static_cast<bir::BlockLayout*>(blk);
    if (b->invoke) {
        reinterpret_cast<void (*)(void*, void*)>(b->invoke)(b, arg);
    }
}

extern "C" int bir_is_block_ptr(void* blk) {
    if (!blk) return 0;
    uintptr_t isa = *reinterpret_cast<const uintptr_t*>(blk);
    return isa == reinterpret_cast<uintptr_t>(bir::g_ns_concrete_stack_block) ||
           isa == reinterpret_cast<uintptr_t>(bir::g_ns_concrete_global_block) ||
           isa == reinterpret_cast<uintptr_t>(bir::g_ns_concrete_malloc_block);
}

namespace bir {

namespace {

void* rt_Block_copy(const void* arg) {
    if (!arg) return nullptr;
    auto* src = const_cast<BlockLayout*>(static_cast<const BlockLayout*>(arg));
    if (src->flags & kBlockIsGlobal) return src;

    if (src->flags & kBlockNeedsFree) {
        // 已是堆 Block：引用计数 +2（遵循 Apple ABI 偶步长计数）
        auto* fa = reinterpret_cast<std::atomic<int32_t>*>(const_cast<int32_t*>(&src->flags));
        fa->fetch_add(2, std::memory_order_relaxed);
        return src;
    }

    // 栈 Block 提升至堆（MallocBlock）
    size_t sz = (src->descriptor && src->descriptor->size >= sizeof(BlockLayout))
        ? src->descriptor->size : sizeof(BlockLayout);
    auto* dst = static_cast<BlockLayout*>(malloc(sz));
    if (!dst) return nullptr;
    memcpy(dst, src, sz);
    dst->isa = g_ns_concrete_malloc_block;
    dst->flags = (src->flags & ~kBlockRefcountMask) | kBlockNeedsFree | 2;
    if ((src->flags & kBlockHasCopyDispose) && src->descriptor) {
        auto* d2 = reinterpret_cast<BlockDescriptor2*>(src->descriptor + 1);
        if (d2->copy) d2->copy(dst, src);
    }
    return dst;
}

void rt_Block_release(const void* arg) {
    if (!arg) return;
    auto* b = const_cast<BlockLayout*>(static_cast<const BlockLayout*>(arg));
    if (b->flags & kBlockIsGlobal) return;
    if (!(b->flags & kBlockNeedsFree)) return;

    auto* fa = reinterpret_cast<std::atomic<int32_t>*>(const_cast<int32_t*>(&b->flags));
    int32_t old = fa->fetch_sub(2, std::memory_order_acq_rel);
    if ((old & kBlockRefcountMask) <= 2) {
        if ((b->flags & kBlockHasCopyDispose) && b->descriptor) {
            auto* d2 = reinterpret_cast<BlockDescriptor2*>(b->descriptor + 1);
            if (d2->dispose) d2->dispose(b);
        }
        free(b);
    }
}

void rt_Block_object_assign(void* destAddr, const void* obj, int flags) {
    if (!destAddr) return;
    auto** dst = static_cast<void**>(destAddr);
    if ((flags & 0x7) == 7 /* BLOCK_FIELD_IS_BLOCK */) {
        *dst = rt_Block_copy(obj);
    } else if ((flags & 0x7) == 3 /* BLOCK_FIELD_IS_OBJECT */) {
        auto ret = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
        *dst = ret ? ret(const_cast<void*>(obj)) : const_cast<void*>(obj);
    } else {
        *dst = const_cast<void*>(obj);
    }
}

void rt_Block_object_dispose(const void* obj, int flags) {
    if (!obj) return;
    if ((flags & 0x7) == 7) rt_Block_release(obj);
    else if ((flags & 0x7) == 3) {
        auto rel = reinterpret_cast<void (*)(void*)>(bir_resolve_objc_symbol("objc_release"));
        if (rel) rel(const_cast<void*>(obj));
    }
}

} // namespace
} // namespace bir

extern "C" void* bir_objc_block_copy_imp(void* blk, const char*) {
    if (!blk) return nullptr;
    return bir::rt_Block_copy(blk);
}

extern "C" void* bir_objc_block_identity_imp(void* blk, const char*) {
    return blk;
}

extern "C" void* bir_resolve_blocks_symbol(const char* s) {
    if (strcmp(s, "_NSConcreteStackBlock") == 0 || strcmp(s, "NSConcreteStackBlock") == 0)
        return bir::g_ns_concrete_stack_block;
    if (strcmp(s, "_NSConcreteGlobalBlock") == 0 || strcmp(s, "NSConcreteGlobalBlock") == 0)
        return bir::g_ns_concrete_global_block;
    if (strcmp(s, "_NSConcreteMallocBlock") == 0 || strcmp(s, "NSConcreteMallocBlock") == 0)
        return bir::g_ns_concrete_malloc_block;
    if (strcmp(s, "_Block_copy") == 0 || strcmp(s, "Block_copy") == 0 ||
        strcmp(s, "objc_retainBlock") == 0 || strcmp(s, "_objc_retainBlock") == 0)
        return reinterpret_cast<void*>(bir::rt_Block_copy);
    if (strcmp(s, "_Block_release") == 0 || strcmp(s, "Block_release") == 0)
        return reinterpret_cast<void*>(bir::rt_Block_release);
    if (strcmp(s, "_Block_object_assign") == 0 || strcmp(s, "Block_object_assign") == 0)
        return reinterpret_cast<void*>(bir::rt_Block_object_assign);
    if (strcmp(s, "_Block_object_dispose") == 0 || strcmp(s, "Block_object_dispose") == 0)
        return reinterpret_cast<void*>(bir::rt_Block_object_dispose);
    return nullptr;
}
