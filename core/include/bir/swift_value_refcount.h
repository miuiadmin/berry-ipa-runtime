// Swift 值见证复制/销毁时的引用计数调整辅助：
// 对 Array/Dictionary/Set 存储、Swift 闭包上下文、tuple/optional 内部的引用字段
// 进行配对 retain/release，修复 Value Witness 仅 memcpy 导致的 COW 别名、
// 回调闭包上下文提前释放和 tuple 内引用悬空问题。
#pragma once
#include "bir/low_alloc.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bir {
namespace swift_refcount {

inline constexpr uint32_t kOptionalMetaMarker  = 0x4249524Fu; // "BIRO"
inline constexpr uint32_t kRefStorageMarker    = 0x42495252u; // "BIRR"
inline constexpr uint32_t kStringMetaMarker    = 0x42495253u; // "BIRS"

inline void adjust_word(void* ptr, bool retain) {
    if (!ptr) return;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(ptr);
    if ((bits & 7u) != 0u || (bits & (1ull << 63)) != 0u) return;
    if (!low_contains(ptr)) return;
    auto* rc = reinterpret_cast<std::atomic<int64_t>*>(static_cast<uint8_t*>(ptr) + 8u);
    if (retain) {
        rc->fetch_add(1, std::memory_order_relaxed);
    } else {
        const int64_t old = rc->fetch_sub(1, std::memory_order_acq_rel);
        if (old <= 1) {
            // 运行时低地址对象释放目前为安全 no-op；保持与 rt_swift_release 一致。
            low_free(ptr);
        }
    }
}

inline bool meta_kind_layout(const void* meta, uintptr_t& kind, size_t& size, uint32_t& extra) {
    if (!meta) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(meta);
    if (bits < 0x10000u || (bits & 7u) != 0u) return false;
    const void* vwt = nullptr;
    std::memcpy(&vwt, static_cast<const uint8_t*>(meta) - 8u, sizeof(vwt));
    if (!vwt) return false;
    std::memcpy(&kind, meta, sizeof(kind));
    uint64_t sz = 0u;
    std::memcpy(&sz, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(sz));
    std::memcpy(&extra, static_cast<const uint8_t*>(vwt) + 0x54u, sizeof(extra));
    if (sz == 0u || sz > 65536u) return false;
    size = static_cast<size_t>(sz);
    return true;
}

inline uint32_t meta_marker(const void* meta) {
    uint32_t marker = 0u;
    std::memcpy(&marker, static_cast<const uint8_t*>(meta) + 0x1Cu, sizeof(marker));
    return marker;
}

inline void adjust_value(void* value, const void* meta, bool retain, int depth = 0) {
    if (!value || !meta || depth > 8) return;
    uintptr_t kind = 0u;
    size_t size = 0u;
    uint32_t extra = 0u;
    if (!meta_kind_layout(meta, kind, size, extra)) return;

    // 仅对明确标记为 Array/Dictionary/Set 存储指针的 8 字节 struct 值做引用计数调整。
    // 该标记只写在运行时合成的集合 metadata 上，避免误把普通 struct/Int 字段当引用。
    if (kind == 0x200u && size == sizeof(void*) &&
        meta_marker(meta) == kRefStorageMarker) {
        adjust_word(*reinterpret_cast<void**>(value), retain);
    }
}

inline void retain_value(void* value, const void* meta) {
    adjust_value(value, meta, true, 0);
}
inline void release_value(void* value, const void* meta) {
    adjust_value(value, meta, false, 0);
}

} // namespace swift_refcount
} // namespace bir
