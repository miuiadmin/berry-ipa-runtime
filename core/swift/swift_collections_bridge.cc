#include <algorithm>
#include "bir/asm_sym.h"
// 洁净室 Swift 5/6 ARM64 stdlib 集合、字符串字面量、Foundation NSString 双向桥接与复合 Metadata ABI：
// 覆盖 16 字节 ARM64 String 表示（x0/x1）、_builtinStringLiteral 初始化、_bridgeToObjectiveC /
// _unconditionallyBridgeFromObjectiveC、Swift.print、_allocateUninitializedArray、_assertionFailure，
// 以及 Tuple / Function / Existential / Foreign Type Metadata 规范化构造器。
#include "bir/low_alloc.h"
#include "bir/swift_array_abi.h"
#include "bir/diag.h"
#include "bir/objc.h"
#include "bir/swift_value_refcount.h"
#include <cstdio>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 第一部分：Swift 5/6 ARM64 公共堆对象、String 与 Array 存储布局
// ============================================================================

// 与 swift_runtime.cc / swift_stdlib_ext.cc 严格一致的 16 字节 Swift HeapObject 头部
struct SwiftHeapObject {
    const void*          metadata;
    std::atomic<int64_t> refcount;
};

static_assert(sizeof(SwiftHeapObject) == 16u, "SwiftHeapObject must be 16 bytes");
static_assert(std::is_trivially_destructible_v<SwiftHeapObject>,
              "SwiftHeapObject must be trivially destructible for free()");

// Swift 5/6 ARM64 String 值类型 ABI（16 字节，按值在 x0/x1 寄存器对传递与返回）
struct BirSwiftString {
    uint64_t countAndFlags;
    void*    object;
};

static_assert(sizeof(BirSwiftString) == 16u, "BirSwiftString must be 16 bytes (x0, x1)");
static_assert(std::is_trivially_copyable_v<BirSwiftString>,
              "BirSwiftString must be trivially copyable for register-pair ABI");

// Swift._allocateUninitializedArray 返回值（16 字节，在 x0/x1 寄存器对返回）
struct BirSwiftArrayPair {
    void* array_object;
    void* elements_ptr;
};

static_assert(sizeof(BirSwiftArrayPair) == 16u, "BirSwiftArrayPair must be 16 bytes (x0, x1)");
static_assert(std::is_trivially_copyable_v<BirSwiftArrayPair>,
              "BirSwiftArrayPair must be trivially copyable for register-pair ABI");

// Swift 5/6 _StringObject.CountAndFlags 位布局
constexpr uint64_t kStringCountMask            = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t kStringFlagIsTailAllocated  = 1ull << 60;
constexpr uint64_t kStringFlagIsNativelyStored = 1ull << 61;
constexpr uint64_t kStringFlagIsNFC            = 1ull << 62;
constexpr uint64_t kStringFlagIsASCII          = 1ull << 63;

// Swift 5/6 _StringObject.object 高位标记（用于兼容解码外部小字符串/桥接字符串）
constexpr uint64_t kBridgeObjBitSmall    = 1ull << 61;
constexpr uint64_t kBridgeObjBitCocoa    = 1ull << 62;
constexpr uint64_t kBridgeObjBitImmortal = 1ull << 63;
constexpr uint64_t kBridgeObjPtrMask     = 0x0000FFFFFFFFFFFFull;

constexpr uint64_t kSwiftStringMagic = 0x424952535452494Eull; // "BIRSTRIN"

constexpr size_t kSwiftMinAlign        = 16u;
constexpr size_t kMaxSafeStringBytes   = 1u << 28; // 256 MiB 安全上限
constexpr size_t kMaxSafeArrayElements = 1u << 26;
constexpr size_t kMaxSafeElementStride = 1u << 20;
constexpr size_t kDefaultArrayStride   = 32u;      // 足以容纳 Swift Any（32B）与 String（16B）

// 尾分配 UTF-8 字符串存储对象（首部为 SwiftHeapObject，支持 swift_bridgeObjectRetain/Release）
struct alignas(16) SwiftStringStorage {
    SwiftHeapObject header;
    uint64_t        magic;
    uint64_t        byte_count;
    uint64_t        capacity;
    uint32_t        flags;
    uint32_t        reserved;
};

static_assert(sizeof(SwiftStringStorage) % 16u == 0u,
              "SwiftStringStorage must preserve 16-byte tail alignment");

// ============================================================================
// 第二部分：Swift 5/6 Metadata & Value Witness Table 布局与缓存
// ============================================================================

constexpr uintptr_t kMetadataKindClass       = 0x000u;
constexpr uintptr_t kMetadataKindStruct      = 0x200u;
constexpr uintptr_t kMetadataKindEnum        = 0x201u;
constexpr uintptr_t kMetadataKindTuple       = 0x301u;
constexpr uintptr_t kMetadataKindFunction    = 0x302u;
constexpr uintptr_t kMetadataKindExistential = 0x303u;
constexpr uintptr_t kMetadataKindObjCClassWrapper = 0x305u;

constexpr size_t kMetadataStateComplete = 0u;

struct SwiftMetadataResponse {
    const void* value;
    size_t      state;
};

static_assert(sizeof(SwiftMetadataResponse) == 16u,
              "SwiftMetadataResponse must be 16 bytes (x0, x1)");

struct SwiftTypeLayout {
    size_t   size;
    size_t   stride;
    uint32_t flags; // 低 8 位为 alignmentMask
    uint32_t extra_inhabitant_count;
};

struct alignas(16) SwiftValueWitnessTable {
    void*    (*initialize_buffer_with_copy)(void*, void*, const void*);
    void     (*destroy)(void*, const void*);
    void*    (*initialize_with_copy)(void*, void*, const void*);
    void*    (*assign_with_copy)(void*, void*, const void*);
    void*    (*initialize_with_take)(void*, void*, const void*);
    void*    (*assign_with_take)(void*, void*, const void*);
    uint32_t (*get_enum_tag_single_payload)(const void*, uint32_t, const void*);
    void     (*store_enum_tag_single_payload)(void*, uint32_t, uint32_t, const void*);
    SwiftTypeLayout layout;
    uint32_t (*get_enum_tag)(const void*, const void*);
    void     (*destructive_project_enum_data)(void*, const void*);
    void     (*destructive_inject_enum_tag)(void*, uint32_t, const void*);
};

struct SwiftTupleElement {
    const void* type;
    size_t      offset;
};

// Swift TupleTypeMetadata（address point 在 kind 字段，value_witnesses 位于 -8 字节）
struct alignas(16) SwiftTupleMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;
    size_t                        num_elements;
    const char*                   labels;
    // 紧随其后尾分配 num_elements 个 SwiftTupleElement，以及 owned_vwt / owned_labels
};

// Swift FunctionTypeMetadata（address point 在 kind 字段）
struct alignas(16) SwiftFunctionMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;
    size_t                        flags;
    const void*                   result_type;
    // 紧随其后尾分配 num_params 个 const void* 参数类型指针
};

// Swift ExistentialTypeMetadata（address point 在 kind 字段）
struct alignas(16) SwiftExistentialMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;
    uint32_t                      flags;
    uint32_t                      num_protocols;
    // 紧随其后按需存放 superclass 约束与 protocol descriptor 指针数组
};

// 静态内建元数据记录（用于 String / Array 存储头部以及内置 String 类型标识）
struct alignas(16) SwiftBuiltinMetadata {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;
    const char*                   type_name;
    SwiftValueWitnessTable        owned_vwt;
};

std::mutex g_stdlib_meta_mu;
std::unordered_set<const void*> g_managed_metadata;
std::unordered_map<const void*, SwiftTypeLayout> g_managed_layouts;
std::unordered_map<std::string, const void*> g_tuple_meta_cache;
std::unordered_map<std::string, const void*> g_func_meta_cache;
std::unordered_map<std::string, const void*> g_existential_meta_cache;
std::unordered_map<const void*, const void*> g_foreign_meta_cache;

size_t vwt_layout_size_of(const void* meta) {
    if (!meta) return sizeof(void*);
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    return vwt ? vwt->layout.size : sizeof(void*);
}

void vwt_destroy(void* value, const void* meta) {
    if (!value || !meta) return;
    swift_refcount::release_value(value, meta);
}

static void* vwt_copy_buffer_init(void* dest, void* src, const void* meta) {
    if (!dest || !src || !meta) return dest;
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    if (!vwt) return dest;
    if ((vwt->layout.flags & 0x20000u) != 0u) {
        void* box = *reinterpret_cast<void**>(src);
        if (box) {
            __atomic_fetch_add(reinterpret_cast<long*>(static_cast<uint8_t*>(box) + 8u), 1L, __ATOMIC_RELAXED);
        }
        *reinterpret_cast<void**>(dest) = box;
        return box ? static_cast<uint8_t*>(box) + 16u : dest;
    }
    const size_t sz = vwt->layout.size;
    if (sz > 0u) memcpy(dest, src, sz);
    swift_refcount::retain_value(dest, meta);
    return dest;
}

void* vwt_copy_init(void* dest, void* src, const void* meta) {
    if (!dest || !src) return dest;
    const size_t sz = vwt_layout_size_of(meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* vwt_copy_assign(void* dest, void* src, const void* meta) {
    if (!dest || !src || dest == src) return dest;
    const size_t sz = vwt_layout_size_of(meta);
    if (meta) swift_refcount::release_value(dest, meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* vwt_copy_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = vwt_layout_size_of(meta);
        if (sz > 0u && dest != src) memcpy(dest, src, sz);
    }
    return dest;
}

void* vwt_assign_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = vwt_layout_size_of(meta);
        if (sz > 0u && dest != src) memmove(dest, src, sz);
    }
    return dest;
}

bool query_runtime_layout_unlocked(const void* meta, SwiftTypeLayout& out);
constexpr uint32_t kOptionalMetaMarker = 0x4249524Fu;

bool meta_layout_any(const void* meta, SwiftTypeLayout& out) {
    if (!meta) return false;
    return query_runtime_layout_unlocked(meta, out);
}

// 计算 Swift 值在给定 metadata 下的额外居民索引；非额外居民值返回 -1。
int extra_inhabitant_index_value(const void* value, const void* meta, int depth) {
    if (!value || !meta || depth > 8) return -1;
    uintptr_t kind = 0u;
    memcpy(&kind, meta, sizeof(kind));
    SwiftTypeLayout lay{};
    if (!meta_layout_any(meta, lay) || lay.extra_inhabitant_count == 0u) return -1;

    if (kind == kMetadataKindClass || kind == kMetadataKindFunction ||
        kind == kMetadataKindExistential ||
        (kind == kMetadataKindStruct && lay.size == sizeof(void*))) {
        uint64_t v = 0u;
        memcpy(&v, value, sizeof(v));
        // Swift 指针类额外居民编码：0 -> 索引 0，1 -> 索引 1，...
        if (v <= 0x7FFFFFFFull) return static_cast<int>(v);
        return -1;
    }

    if (kind == kMetadataKindTuple) {
        uint64_t num_elements = 0u;
        memcpy(&num_elements, static_cast<const uint8_t*>(meta) + 8u, sizeof(num_elements));
        if (num_elements > 64u) return -1;
        const uint8_t* elems = static_cast<const uint8_t*>(meta) + 24u;
        const void* chosen_meta = nullptr;
        size_t chosen_offset = 0u;
        uint32_t chosen_extra = 0u;
        for (uint64_t i = 0u; i < num_elements; ++i) {
            const void* emeta = nullptr;
            size_t eoff = 0u;
            memcpy(&emeta, elems + i * 16u, sizeof(emeta));
            memcpy(&eoff, elems + i * 16u + 8u, sizeof(eoff));
            SwiftTypeLayout elay{};
            if (!meta_layout_any(emeta, elay)) continue;
            if (elay.extra_inhabitant_count > chosen_extra) {
                chosen_extra = elay.extra_inhabitant_count;
                chosen_meta = emeta;
                chosen_offset = eoff;
            }
        }
        if (!chosen_meta || chosen_extra == 0u) return -1;
        if (chosen_offset >= lay.size) return -1;
        return extra_inhabitant_index_value(
            static_cast<const uint8_t*>(value) + chosen_offset, chosen_meta, depth + 1);
    }

    if (kind == kMetadataKindEnum) {
        uint32_t marker = 0u;
        memcpy(&marker, static_cast<const uint8_t*>(meta) + 0x1Cu, sizeof(marker));
        if (marker == kOptionalMetaMarker) {
            const void* payload = nullptr;
            memcpy(&payload, static_cast<const uint8_t*>(meta) + 0x10u, sizeof(payload));
            if (!payload) memcpy(&payload, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(payload));
            if (!payload) return -1;
            const int inner = extra_inhabitant_index_value(value, payload, depth + 1);
            // Optional<T> 自身额外居民从 T 的额外居民索引 1 开始
            if (inner >= 1) return inner - 1;
            return -1;
        }
        uint64_t first = 0u;
        memcpy(&first, value, sizeof(first));
        if (first == 0xF000000000000007ull) return 0;
        return -1;
    }

    if (kind == kMetadataKindStruct && lay.size > sizeof(void*) && lay.size <= 64u) {
        bool all_zero = true;
        for (size_t i = 0u; i < lay.size; ++i) {
            if (static_cast<const uint8_t*>(value)[i] != 0u) { all_zero = false; break; }
        }
        if (all_zero) return 0;
    }
    return -1;
}

uint32_t vwt_get_tag_sp(const void* value, uint32_t, const void* meta) {
    if (!value || !meta) return 0u;
    const int idx = extra_inhabitant_index_value(value, meta, 0);
    if (idx >= 0) return static_cast<uint32_t>(idx) + 1u;
    SwiftTypeLayout lay{};
    if (!meta_layout_any(meta, lay)) return 0u;
    if (lay.extra_inhabitant_count == 0u && lay.size > 0u && lay.size <= 4096u) {
        // 无额外居民的负载使用末尾额外 tag 字节：非 0 表示 Optional.none
        return (static_cast<const uint8_t*>(value)[lay.size] != 0u) ? 1u : 0u;
    }
    return 0u;
}
void store_extra_inhabitant_index_value(void* value, const void* meta, uint32_t idx, int depth) {
    if (!value || !meta || depth > 8) return;
    uintptr_t kind = 0u;
    memcpy(&kind, meta, sizeof(kind));
    SwiftTypeLayout lay{};
    if (!meta_layout_any(meta, lay)) return;
    if (lay.extra_inhabitant_count == 0u) {
        if (lay.size > 0u && lay.size <= 4096u) {
            const uint8_t tag = static_cast<uint8_t>(idx + 1u);
            memcpy(static_cast<uint8_t*>(value) + lay.size, &tag, 1u);
        }
        return;
    }
    if (kind == kMetadataKindClass || kind == kMetadataKindFunction ||
        kind == kMetadataKindExistential ||
        (kind == kMetadataKindStruct && lay.size == sizeof(void*))) {
        const uint64_t v = static_cast<uint64_t>(idx);
        memcpy(value, &v, (lay.size < sizeof(v)) ? lay.size : sizeof(v));
        return;
    }
    if (kind == kMetadataKindTuple) {
        uint64_t num_elements = 0u;
        memcpy(&num_elements, static_cast<const uint8_t*>(meta) + 8u, sizeof(num_elements));
        if (num_elements > 64u) return;
        const uint8_t* elems = static_cast<const uint8_t*>(meta) + 24u;
        const void* chosen_meta = nullptr;
        size_t chosen_offset = 0u;
        uint32_t chosen_extra = 0u;
        for (uint64_t i = 0u; i < num_elements; ++i) {
            const void* emeta = nullptr;
            size_t eoff = 0u;
            memcpy(&emeta, elems + i * 16u, sizeof(emeta));
            memcpy(&eoff, elems + i * 16u + 8u, sizeof(eoff));
            SwiftTypeLayout elay{};
            if (!meta_layout_any(emeta, elay)) continue;
            if (elay.extra_inhabitant_count > chosen_extra) {
                chosen_extra = elay.extra_inhabitant_count;
                chosen_meta = emeta;
                chosen_offset = eoff;
            }
        }
        if (!chosen_meta || chosen_extra == 0u || chosen_offset >= lay.size) return;
        memset(value, 0, lay.size);
        store_extra_inhabitant_index_value(static_cast<uint8_t*>(value) + chosen_offset,
                                           chosen_meta, idx, depth + 1);
        return;
    }
    if (kind == kMetadataKindEnum) {
        uint32_t marker = 0u;
        memcpy(&marker, static_cast<const uint8_t*>(meta) + 0x1Cu, sizeof(marker));
        if (marker == kOptionalMetaMarker) {
            const void* payload = nullptr;
            memcpy(&payload, static_cast<const uint8_t*>(meta) + 0x10u, sizeof(payload));
            if (!payload) memcpy(&payload, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(payload));
            if (payload) store_extra_inhabitant_index_value(value, payload, idx + 1u, depth + 1);
            return;
        }
        if (idx == 0u) {
            const uint64_t nilpat = 0xF000000000000007ull;
            memcpy(value, &nilpat, (lay.size < sizeof(nilpat)) ? lay.size : sizeof(nilpat));
        }
        return;
    }
    if (kind == kMetadataKindStruct && idx == 0u && lay.size <= 64u) {
        memset(value, 0, lay.size);
    }
}

void vwt_store_tag_sp(void* value, uint32_t tag, uint32_t, const void* meta) {
    if (!value || !meta) return;
    SwiftTypeLayout lay{};
    if (!meta_layout_any(meta, lay)) return;
    if (tag == 0u) {
        if (lay.extra_inhabitant_count == 0u && lay.size > 0u && lay.size <= 4096u) {
            static_cast<uint8_t*>(value)[lay.size] = 0u;
        }
        return;
    }
    store_extra_inhabitant_index_value(value, meta, tag - 1u, 0);
}

uint32_t bridge_vwt_get_enum_tag(const void*, const void*) { return 0u; }
void bridge_vwt_project_enum(void*, const void*) {}
void bridge_vwt_inject_enum(void*, uint32_t, const void*) {}

void init_vwt(SwiftValueWitnessTable& vwt, size_t size, size_t stride, uint32_t align_mask) {
    vwt.initialize_buffer_with_copy   = vwt_copy_buffer_init;
    vwt.destroy                       = vwt_destroy;
    vwt.initialize_with_copy          = vwt_copy_init;
    vwt.assign_with_copy              = vwt_copy_assign;
    vwt.initialize_with_take          = vwt_copy_take;
    vwt.assign_with_take              = vwt_assign_take;
    vwt.get_enum_tag_single_payload   = vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = (align_mask & 0xFFu) | (size > 24u ? 0x20000u : 0u);
    vwt.layout.extra_inhabitant_count = 0u;
    vwt.get_enum_tag                  = bridge_vwt_get_enum_tag;
    vwt.destructive_project_enum_data = bridge_vwt_project_enum;
    vwt.destructive_inject_enum_tag   = bridge_vwt_inject_enum;
}

const void* swift_string_storage_metadata() {
    static SwiftBuiltinMetadata s_meta = []() {
        SwiftBuiltinMetadata m{};
        init_vwt(m.owned_vwt, sizeof(BirSwiftString), sizeof(BirSwiftString), 7u);
        m.value_witnesses = &m.owned_vwt;
        m.kind            = kMetadataKindClass;
        m.type_name       = "Swift.__StringStorage";
        return m;
    }();
    return &s_meta.kind;
}

const void* swift_string_value_metadata() {
    static SwiftBuiltinMetadata s_meta = []() {
        SwiftBuiltinMetadata m{};
        init_vwt(m.owned_vwt, sizeof(BirSwiftString), sizeof(BirSwiftString), 7u);
        m.value_witnesses = &m.owned_vwt;
        m.kind            = kMetadataKindStruct;
        m.type_name       = "Swift.String";
        return m;
    }();
    return &s_meta.kind;
}

const void* swift_array_storage_metadata() {
    static SwiftBuiltinMetadata s_meta = []() {
        SwiftBuiltinMetadata m{};
        init_vwt(m.owned_vwt, sizeof(void*), sizeof(void*), sizeof(void*) - 1u);
        m.value_witnesses = &m.owned_vwt;
        m.kind            = kMetadataKindClass;
        m.type_name       = "Swift._ContiguousArrayStorage";
        return m;
    }();
    return &s_meta.kind;
}

bool query_managed_layout_unlocked(const void* meta, SwiftTypeLayout& out) {
    if (!meta) return false;
    if (meta == swift_string_value_metadata() || meta == swift_string_storage_metadata()) {
        out = {sizeof(BirSwiftString), sizeof(BirSwiftString), 7u, 0u};
        return true;
    }
    if (meta == swift_array_storage_metadata()) {
        out = {sizeof(void*), sizeof(void*), static_cast<uint32_t>(sizeof(void*) - 1u), 0u};
        return true;
    }
    auto it = g_managed_layouts.find(meta);
    if (it != g_managed_layouts.end()) {
        out = it->second;
        return true;
    }
    return false;
}

bool query_runtime_layout_unlocked(const void* meta, SwiftTypeLayout& out) {
    if (query_managed_layout_unlocked(meta, out)) return true;
    if (!meta) return false;
    const uint8_t* slot = static_cast<const uint8_t*>(meta) - 8u;
    if (!bir::low_contains(slot) && !bir_diag_is_module_address(slot)) return false;
    const void* vwt = nullptr;
    memcpy(&vwt, slot, sizeof(vwt));
    if (!vwt || (!bir::low_contains(vwt) && !bir_diag_is_module_address(vwt))) return false;
    SwiftTypeLayout lay{};
    memcpy(&lay, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(lay));
    if (lay.size == 0u || lay.size > 4096u) return false;
    out = lay;
    return true;
}

void append_raw_u64(std::string& key, uint64_t val) {
    key.append(reinterpret_cast<const char*>(&val), sizeof(val));
}

void append_raw_u32(std::string& key, uint32_t val) {
    key.append(reinterpret_cast<const char*>(&val), sizeof(val));
}

// ============================================================================
// 第三部分：Swift String 与 Foundation NSString 编解码辅助函数
// ============================================================================

char* swift_string_storage_bytes(SwiftStringStorage* storage) {
    return reinterpret_cast<char*>(storage + 1);
}

const char* swift_string_storage_bytes(const SwiftStringStorage* storage) {
    return reinterpret_cast<const char*>(storage + 1);
}

bool bytes_are_ascii(const char* data, size_t len) {
    if (!data) return true;
    for (size_t i = 0u; i < len; ++i) {
        if ((static_cast<uint8_t>(data[i]) & 0x80u) != 0u) {
            return false;
        }
    }
    return true;
}

BirSwiftString make_heap_swift_string(const char* utf8, size_t byte_len, bool is_ascii) {
    if (!utf8) byte_len = 0u;
    if (byte_len > kMaxSafeStringBytes) byte_len = kMaxSafeStringBytes;

    const size_t total_bytes = sizeof(SwiftStringStorage) + byte_len + 1u;
    void* mem = nullptr;
    mem = bir::low_alloc(total_bytes, kSwiftMinAlign);
    if (!mem) {
        return {0u, nullptr};
    }
    memset(mem, 0, total_bytes);

    auto* storage = static_cast<SwiftStringStorage*>(mem);
    storage->header.metadata = swift_string_storage_metadata();
    storage->header.refcount.store(1, std::memory_order_relaxed);
    storage->magic      = kSwiftStringMagic;
    storage->byte_count = static_cast<uint64_t>(byte_len);
    storage->capacity   = static_cast<uint64_t>(byte_len);
    storage->flags      = is_ascii ? 1u : 0u;
    storage->reserved   = 0u;

    char* dst = swift_string_storage_bytes(storage);
    if (byte_len > 0u && utf8) {
        memcpy(dst, utf8, byte_len);
    }
    dst[byte_len] = '\0';

    uint64_t count_and_flags = (static_cast<uint64_t>(byte_len) & kStringCountMask) |
                               kStringFlagIsNativelyStored | kStringFlagIsTailAllocated;
    if (is_ascii) {
        count_and_flags |= (kStringFlagIsASCII | kStringFlagIsNFC);
    }
    return {count_and_flags, storage};
}

bool is_valid_user_ptr(const void* ptr) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(ptr);
    if (bits < 0x10000u || (bits & 0x7u) != 0u) return false;
    const uintptr_t top8 = bits >> 56;
    // Android bionic/scudo 堆指针可能带 0xb4 顶字节标签（TBI 忽略），允许作为真实对象指针。
    return top8 == 0u || top8 == 0xB4u;
}

bool extract_nsstring_utf8(const void* ns_obj, std::string& out) {
    if (!ns_obj) {
        out.clear();
        return false;
    }
    if (!is_valid_user_ptr(ns_obj)) {
        out.clear();
        return false;
    }
    const auto* hdr = static_cast<const ObjcObject*>(ns_obj);
    if (hdr->kind == 1u && (!hdr->isa || !bir::objc_class_from_pointer(hdr->isa) || bir::objc_class_from_pointer(hdr->isa)->name != "NSConstantString")) {
        const auto* bs = static_cast<const BirStringObj*>(ns_obj);
        out = bs->text;
        return true;
    }
    const char* cstr = nsstring_to_cstr(ns_obj);
    out = cstr ? cstr : "";
    return true;
}

bool decode_swift_string(BirSwiftString s, std::string& out) {
    const uintptr_t obj_bits = reinterpret_cast<uintptr_t>(s.object);

    // 1. Swift 5/6 小字符串内联编码（<= 15 字节：isImmortal + isSmall）
    if ((obj_bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) ==
        (kBridgeObjBitImmortal | kBridgeObjBitSmall)) {
        const size_t small_len = static_cast<size_t>((obj_bits >> 56) & 0x0Fu);
        if (small_len <= 15u) {
            char buf[16]{};
            memcpy(buf, &s.countAndFlags, 8u);
            memcpy(buf + 8, &obj_bits, 7u);
            out.assign(buf, small_len);
            return true;
        }
        out.clear();
        return false;
    }

    // 1.5 不可变大字符串字面量（isImmortal 位 + 指针低位，count 在 countAndFlags 低 48 位）
    if ((obj_bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall | kBridgeObjBitCocoa)) ==
        kBridgeObjBitImmortal) {
        const uint8_t* base = reinterpret_cast<const uint8_t*>(obj_bits & ~kBridgeObjBitImmortal);
        // 不可变字符串字面量对象头 32 字节，UTF-8 字节紧随其后。
        const char* ptr = reinterpret_cast<const char*>(base + 32u);
        const size_t count = static_cast<size_t>(s.countAndFlags & kStringCountMask);
        if (base && count <= kMaxSafeStringBytes) {
            out.assign(ptr, count);
            return true;
        }
        out.clear();
        return false;
    }

    // 2. Swift 5/6 桥接 Objective-C NSString（isCocoa 位设置且非小字符串）
    if ((obj_bits & (kBridgeObjBitCocoa | kBridgeObjBitSmall)) == kBridgeObjBitCocoa) {
        const void* ns_ptr = reinterpret_cast<const void*>(obj_bits & kBridgeObjPtrMask);
        return extract_nsstring_utf8(ns_ptr, out);
    }

    // 3. 空对象
    if (!s.object) {
        out.clear();
        return (s.countAndFlags & kStringCountMask) == 0u;
    }

    // 4. 本运行时堆分配的 SwiftStringStorage 或兼容裸 BirStringObj
    if (is_valid_user_ptr(s.object)) {
        const auto* storage = static_cast<const SwiftStringStorage*>(s.object);
        if (storage->magic == kSwiftStringMagic) {
            const size_t count = static_cast<size_t>(storage->byte_count);
            if (count <= kMaxSafeStringBytes) {
                out.assign(swift_string_storage_bytes(storage), count);
                return true;
            }
            out.clear();
            return false;
        }
        const auto* hdr = static_cast<const ObjcObject*>(s.object);
        if (hdr->kind == 1u) {
            return extract_nsstring_utf8(s.object, out);
        }
    }

    out.clear();
    return false;
}

std::string decode_static_string(const char* ptr_or_scalar, uint64_t utf8_len, uint8_t flags) {
    // Swift StaticString: flags bit 0 表示单 Unicode 标量表示而非 UTF-8 指针
    if ((flags & 0x1u) != 0u) {
        const uint32_t scalar = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr_or_scalar));
        std::string out;
        if (scalar < 0x80u) {
            out.push_back(static_cast<char>(scalar));
        } else if (scalar < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (scalar >> 6)));
            out.push_back(static_cast<char>(0x80u | (scalar & 0x3Fu)));
        } else if (scalar < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (scalar >> 12)));
            out.push_back(static_cast<char>(0x80u | ((scalar >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (scalar & 0x3Fu)));
        } else if (scalar <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (scalar >> 18)));
            out.push_back(static_cast<char>(0x80u | ((scalar >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((scalar >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (scalar & 0x3Fu)));
        }
        return out;
    }
    if (!ptr_or_scalar || reinterpret_cast<uintptr_t>(ptr_or_scalar) < 0x10000u) {
        return std::string();
    }
    const size_t safe_len =
        (utf8_len > 4096u) ? 4096u : static_cast<size_t>(utf8_len);
    return std::string(ptr_or_scalar, safe_len);
}

ObjcClass* lookup_nsstring_class() {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn("NSString")) : nullptr;
}

void* create_live_nsstring(const std::string& utf8) {
    ObjcClass* str_cls = lookup_nsstring_class();
    if (str_cls) {
        auto* obj = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
        if (obj) {
            obj->text = utf8;
            return obj;
        }
    }
    // 兜底：若在 objc_init_runtime 之前调用，仍构造有效的 BirStringObj
    auto* fallback = new BirStringObj();
    fallback->hdr.isa      = str_cls;
    fallback->hdr.refcount = 1;
    fallback->hdr.kind     = 1u;
    fallback->text         = utf8;
    return fallback;
}

// ============================================================================
// 第四部分：Swift 5/6 Stdlib 修饰名导出函数实现
// ============================================================================

// $sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC
// Swift.String.init(_builtinStringLiteral: Builtin.RawPointer,
//                   utf8CodeUnitCount: Builtin.Word,
//                   isASCII: Builtin.Int1) -> Swift.String
BirSwiftString rt_swift_string_init_builtin_literal(const char* start,
                                                    size_t      utf8_code_unit_count,
                                                    uint8_t     is_ascii_i1) {
    // ARM64 Builtin.Int1 (Bi1_) 仅保证最低有效位有效
    const bool is_ascii = (is_ascii_i1 & 1u) != 0u;
    return make_heap_swift_string(start, utf8_code_unit_count, is_ascii);
}

// $sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF
// (extension in Foundation):Swift.String._bridgeToObjectiveC() -> __C.NSString
void* rt_swift_string_bridge_to_objc(BirSwiftString self) {
    std::string utf8;
    const bool dec_ok = decode_swift_string(self, utf8);
    void* result = create_live_nsstring(utf8);
    bir_diag_log(BIR_DIAG_INFO, "bridge",
                 "StringToNSString cf=%llx obj=%p ok=%d len=%zu out=%p",
                 (unsigned long long)self.countAndFlags, self.object, dec_ok ? 1 : 0,
                 utf8.size(), result);
    return result;
}

// $sSh10FoundationE19_bridgeToObjectiveCSo5NSSetCyF
void* rt_swift_set_bridge_to_objc(void* storage, const void* elem_meta, const void* witness) {
    (void)elem_meta; (void)witness;
    auto get_cls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    void* cls = get_cls ? get_cls("NSMutableSet") : nullptr;
    if (!cls) return nullptr;
    using LookupFn = void* (*)(void*, const char*);
    auto lookup = reinterpret_cast<LookupFn>(bir_resolve_objc_symbol("objc_msgSend"));
    void* set_obj = nullptr;
    if (void* set_imp = bir_objc_lookup_imp(cls, "set")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(set_imp);
        set_obj = fn(cls, "set");
    } else if (lookup) {
        set_obj = lookup(cls, "set");
    }
    if (!set_obj) return nullptr;
    void* add_imp = bir_objc_lookup_imp(set_obj, "addObject:");
    auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
    if (!add_fn || !storage) return set_obj;
    struct SetHdrLocal {
        uint64_t metadata; uint64_t refcount; uint64_t count; uint64_t capacity_limit;
        uint32_t scale; uint32_t reserved; uint64_t seed; void* keys;
    };
    const auto* hdr = static_cast<const SetHdrLocal*>(storage);
    if (hdr->count == 0u || hdr->scale == 0u || hdr->scale > 20u || !hdr->keys) return set_obj;
    const uint64_t buckets = 1ull << hdr->scale;
    const auto* meta = reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(storage) + 0x38u);
    const auto* keys = static_cast<const uint8_t*>(hdr->keys);
    for (uint64_t i = 0; i < buckets; ++i) {
        if (!((meta[i >> 6] >> (i & 63u)) & 1u)) continue;
        BirSwiftString elem{};
        std::memcpy(&elem, keys + i * 16u, 16u);
        void* ns_obj = rt_swift_string_bridge_to_objc(elem);
        if (ns_obj) add_fn(set_obj, "addObject:", ns_obj);
    }
    return set_obj;
}

// $sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ
// static (extension in Foundation):Swift.String._unconditionallyBridgeFromObjectiveC(__C.NSString?) -> Swift.String
BirSwiftString rt_swift_string_unconditionally_bridge_from_objc(const void* ns_string) {
    if (!ns_string) {
        return make_heap_swift_string("", 0u, true);
    }
    std::string utf8;
    extract_nsstring_utf8(ns_string, utf8);
    const bool ascii = bytes_are_ascii(utf8.data(), utf8.size());
    return make_heap_swift_string(utf8.data(), utf8.size(), ascii);
}

// $sSa10FoundationE19_bridgeToObjectiveCSo7NSArrayCyF
void* rt_swift_array_bridge_to_objc(void* storage, const void* elem_meta, const void* witness) {
    (void)witness;
    struct ArrayCompatLocal { ObjcObject hdr; std::vector<void*> items; };
    auto get_cls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    void* arr_cls = get_cls ? get_cls("NSMutableArray") : nullptr;
    if (!arr_cls) return nullptr;
    auto* arr = new ArrayCompatLocal();
    arr->hdr.isa = static_cast<ObjcClass*>(arr_cls);
    arr->hdr.kind = 4;
    if (!storage) return arr;

    const void* elem_type = nullptr;
    size_t stride = 8u;
    uint64_t count = 0u;
    const bool own_storage = swift_array_storage_lookup(storage, &elem_type, &stride, &count, nullptr);
    const uint8_t* elems = nullptr;
    if (own_storage) {
        if (stride == 0u || stride > 64u) stride = 8u;
        elems = static_cast<const uint8_t*>(swift_array_elements(storage));
        if (!elems) elems = static_cast<const uint8_t*>(storage) + 0x20u;
    } else {
        // Native Swift _ContiguousArrayStorage: header is 32 bytes; count at +0x10.
        const uint8_t* hdr = static_cast<const uint8_t*>(storage);
        memcpy(&count, hdr + 0x10u, sizeof(count));
        const void* em = elem_meta ? elem_meta : elem_type;
        SwiftTypeLayout elay{};
        if (em && meta_layout_any(em, elay) && elay.stride >= 8u && elay.stride <= 64u) {
            stride = elay.stride;
        } else if (em) {
            uintptr_t kind = 0u;
            memcpy(&kind, em, sizeof(kind));
            if (kind == kMetadataKindExistential) {
                stride = 32u;
            } else if (kind == kMetadataKindObjCClassWrapper) {
                stride = 8u;
            } else {
                stride = 8u;
            }
        }
        elems = hdr + 0x20u;
    }
    if (count > kMaxSafeArrayElements) return arr;

    const void* em = elem_meta ? elem_meta : elem_type;
    uintptr_t em_kind = 0u;
    if (em) memcpy(&em_kind, em, sizeof(em_kind));
    const bool is_string_elem = (em != nullptr && em == swift_string_value_metadata());
    const bool is_existential_elem = (em_kind == kMetadataKindExistential);

    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t* ep = elems + i * stride;
        void* obj = nullptr;
        if (is_existential_elem) {
            if (stride >= 32u) {
                // Opaque existential container (Any / protocol): 3-word inline buffer + metadata word.
                void* dyn_meta = nullptr;
                memcpy(&dyn_meta, ep + 24u, sizeof(dyn_meta));
                if (dyn_meta) {
                    ObjcClass* oc = objc_class_from_pointer(dyn_meta);
                    if (!oc) oc = objc_class_from_isa(dyn_meta);
                    if (oc) {
                        memcpy(&obj, ep, sizeof(obj));
                    } else {
                        uintptr_t dk = 0u;
                        memcpy(&dk, dyn_meta, sizeof(dk));
                        if (dk == kMetadataKindObjCClassWrapper) {
                            void* raw_cls = nullptr;
                            memcpy(&raw_cls, static_cast<const uint8_t*>(dyn_meta) + 8u, sizeof(raw_cls));
                            if (raw_cls && (objc_class_from_pointer(raw_cls) || objc_class_from_isa(raw_cls))) {
                                memcpy(&obj, ep, sizeof(obj));
                            }
                        } else if (dk == kMetadataKindClass) {
                            memcpy(&obj, ep, sizeof(obj));
                        } else if (dyn_meta == swift_string_value_metadata()) {
                            BirSwiftString sv{};
                            memcpy(&sv, ep, sizeof(sv));
                            obj = rt_swift_string_bridge_to_objc(sv);
                        }
                    }
                }
            } else {
                // Class-constrained existential (AnyObject): single object pointer.
                memcpy(&obj, ep, sizeof(obj));
            }
        } else if (is_string_elem || stride == 16u) {
            BirSwiftString sv{};
            memcpy(&sv, ep, sizeof(sv));
            obj = rt_swift_string_bridge_to_objc(sv);
        } else {
            memcpy(&obj, ep, sizeof(obj));
        }
        if (!obj) continue;
        objc_rt_retain(obj);
        arr->items.push_back(obj);
    }
    return arr;
}

// $sSa10FoundationE36_unconditionallyBridgeFromObjectiveCySayxGSo7NSArrayCSgFZ
// static (extension in Foundation):Swift.Array._unconditionallyBridgeFromObjectiveC(__C.NSArray?) -> Swift.Array<Element>
struct BirArrayObjCompat { ObjcObject hdr; std::vector<void*> items; };

void* rt_swift_array_unconditionally_bridge_from_objc(const void* ns_array, const void* element_type) {
    std::vector<void*> items;
    if (ns_array) {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(ns_array);
        const uintptr_t top8 = bits >> 56;
        if (bits >= 0x10000u && (bits & 0x7u) == 0u && (top8 == 0u || top8 == 0xB4u)) {
            const auto* hdr = static_cast<const ObjcObject*>(ns_array);
            if (hdr->kind == 4u) {
                const auto* arr = static_cast<const BirArrayObjCompat*>(ns_array);
                items = arr->items;
            }
        }
    }
    const bool is_string_elem = (element_type != nullptr && element_type == swift_string_value_metadata());
    const size_t elem_stride = is_string_elem ? sizeof(BirSwiftString) : sizeof(void*);
    const size_t elem_align  = kSwiftMinAlign;
    const size_t count       = items.size();
    if (count > kMaxSafeArrayElements) return nullptr;
    void* storage = swift_array_storage_create(count, count, element_type, elem_stride,
                                               elem_align, swift_array_storage_metadata());
    if (!storage) return nullptr;
    auto* elem_ptr = static_cast<uint8_t*>(swift_array_elements_mut(storage));
    for (size_t i = 0; i < count; ++i) {
        if (is_string_elem) {
            std::string utf8;
            if (!extract_nsstring_utf8(items[i], utf8)) utf8.clear();
            BirSwiftString s = make_heap_swift_string(utf8.data(), utf8.size(),
                                                      bytes_are_ascii(utf8.data(), utf8.size()));
            memcpy(elem_ptr + i * elem_stride, &s, sizeof(s));
        } else {
            void* item = items[i];
            memcpy(elem_ptr + i * elem_stride, &item, sizeof(item));
        }
    }
    return storage;
}

extern "C" void* bir_swift_empty_dictionary_storage();

// $ss10SetAlgebraPyxqd__ncSTRd__7ElementQyd__ACRtzlufCTj
// dispatch thunk of SetAlgebra.init<A>(_:) — 返回值经 Swift indirect-result 寄存器 x8 传出。
extern "C" void* bir_swift_empty_set_storage();
extern "C" void rt_swift_setalgebra_init_sequence_impl(void* seq, void*, void*, void*, void*, void* ret_buf) {
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                 "setalg init seq=%p ret=%p ra=%p", seq, ret_buf,
                 __builtin_return_address(0));
    if (ret_buf) *reinterpret_cast<void**>(ret_buf) = bir_swift_empty_set_storage();
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_setalgebra_init_sequence() {
    __asm__ volatile(
        "mov x5, x8\n\t"
        "b " BIR_ASM_SYM("rt_swift_setalgebra_init_sequence_impl") "\n\t");
}
#else
extern "C" void rt_swift_setalgebra_init_sequence(void* seq, void* a1, void* a2, void* a3, void* a4) {
    rt_swift_setalgebra_init_sequence_impl(seq, a1, a2, a3, a4, nullptr);
}
#endif

// $ss27_stringCompareWithSmolCheck__9expectingSbs11_StringGutsV_ADs01_G16ComparisonResultOtF
// Swift._stringCompareWithSmolCheck(_: _StringGuts, _: _StringGuts, expecting: _StringComparisonResult) -> Bool
uint8_t rt_swift_string_compare_with_smol_check(BirSwiftString lhs, BirSwiftString rhs, int32_t expecting) {
    std::string a, b;
    if (!decode_swift_string(lhs, a)) a.clear();
    if (!decode_swift_string(rhs, b)) b.clear();
    int cmp = 0;
    if (a < b) cmp = -1;
    else if (a > b) cmp = 1;
    // _StringComparisonResult: 0 == equal, 1 == less, 2 == greater（保守映射）
    int want = 0;
    if (expecting == 1) want = -1;
    else if (expecting == 2) want = 1;
    else want = 0;
    return (cmp == want) ? 1u : 0u;
}

// ---- Swift Dictionary 原生存储（_RawDictionaryStorage 兼容布局） ----
// 字段偏移与 guest 编译代码一致：
// +0x10 count, +0x18 capacityLimit, +0x20 scale(byte), +0x28 seed,
// +0x30 keys ptr, +0x38 values ptr, +0x40 metadata bitset inline。
// 在 bitset 之后追加隐藏 trailer 保存 Key/Value 元素步长（guest 不访问该区域）。
struct BirDictStorageHeader {
    uint64_t metadata;
    uint64_t refcount;
    uint64_t count;
    uint64_t capacity_limit;
    uint32_t scale;
    uint32_t reserved;
    uint64_t seed;
    void*    keys;
    void*    values;
};

struct BirDictStorageTrailer {
    uint32_t key_stride;
    uint32_t value_stride;
};

uint64_t g_bir_dict_dummy_metadata[4] = {0, 0x200, 0, 0};
constexpr uint64_t kBirDictSeed = 0x9E3779B97F4A7C15ull;

BirDictStorageTrailer* bir_dict_trailer(void* storage) {
    if (!storage) return nullptr;
    const auto* hdr = static_cast<const BirDictStorageHeader*>(storage);
    if (hdr->scale > 20u) return nullptr;
    const uint64_t bucket_count = 1ull << hdr->scale;
    const size_t meta_words = static_cast<size_t>((bucket_count + 63ull) >> 6);
    return reinterpret_cast<BirDictStorageTrailer*>(
        static_cast<uint8_t*>(storage) + 0x40u + meta_words * 8u);
}

static bool bir_meta_stride(const void* meta, size_t& out_stride) {
    if (!meta) return false;
    if (!bir::low_contains(meta)) return false;
    const uint8_t* vwt = static_cast<const uint8_t*>(meta) - 8u;
    const void* vwt_ptr = nullptr;
    std::memcpy(&vwt_ptr, vwt, sizeof(vwt_ptr));
    if (!vwt_ptr || !bir::low_contains(vwt_ptr)) return false;
    uint64_t stride = 0;
    std::memcpy(&stride, static_cast<const uint8_t*>(vwt_ptr) + 0x48u, sizeof(stride));
    if (stride < 1u || stride > 512u) return false;
    out_stride = static_cast<size_t>(stride);
    return true;
}

void* bir_dict_storage_create(uint32_t scale, uint32_t key_stride = 16u, uint32_t value_stride = 8u) {
    if (scale > 20u) scale = 20u;
    if (key_stride == 0u || key_stride > 256u) key_stride = 16u;
    if (value_stride == 0u || value_stride > 256u) value_stride = 8u;
    const uint64_t bucket_count = 1ull << scale;
    const uint64_t meta_words = (bucket_count + 63ull) >> 6;
    const size_t meta_bytes = static_cast<size_t>(meta_words * 8u);
    const size_t total = 0x40u + meta_bytes + sizeof(BirDictStorageTrailer);
    auto* storage = static_cast<uint8_t*>(bir::low_alloc(total, 16u));
    if (!storage) return nullptr;
    std::memset(storage, 0, total);
    auto* hdr = reinterpret_cast<BirDictStorageHeader*>(storage);
    hdr->metadata = reinterpret_cast<uint64_t>(&g_bir_dict_dummy_metadata[0]);
    hdr->refcount = 1u;
    hdr->count = 0u;
    hdr->capacity_limit = (bucket_count * 3u) / 4u;
    if (hdr->capacity_limit == 0u) hdr->capacity_limit = 1u;
    hdr->scale = scale;
    hdr->reserved = 0u;
    hdr->seed = kBirDictSeed;
    hdr->keys = bir::low_alloc(static_cast<size_t>(bucket_count * key_stride), 16u);
    hdr->values = bir::low_alloc(static_cast<size_t>(bucket_count * value_stride), 8u);
    if (!hdr->keys || !hdr->values) return nullptr;
    std::memset(hdr->keys, 0, static_cast<size_t>(bucket_count * key_stride));
    std::memset(hdr->values, 0, static_cast<size_t>(bucket_count * value_stride));
    auto* tr = reinterpret_cast<BirDictStorageTrailer*>(storage + 0x40u + meta_bytes);
    tr->key_stride = key_stride;
    tr->value_stride = value_stride;
    return storage;
}

extern "C" int64_t rt_cocoa_array_end_index(void* buffer_obj) {
    if (!buffer_obj) return 0;
    void* imp = bir_objc_lookup_imp(buffer_obj, "count");
    if (!imp) return 0;
    using CountFn = uint64_t (*)(void*, const char*);
    return static_cast<int64_t>(reinterpret_cast<CountFn>(imp)(buffer_obj, "count"));
}

extern "C" void* rt_cocoa_array_subscript(void* buffer_obj, uint64_t idx) {
    if (!buffer_obj) return nullptr;
    void* imp = bir_objc_lookup_imp(buffer_obj, "objectAtIndex:");
    if (!imp) return nullptr;
    using AtFn = void* (*)(void*, const char*, uint64_t);
    return reinterpret_cast<AtFn>(imp)(buffer_obj, "objectAtIndex:", idx);
}

extern "C" void* rt_dict_storage_allocate_helper(uint64_t capacity) {
    // Swift class-method ABI：self/metatype 在 x20；参数 capacity 在 x0。
    uintptr_t meta_bits = 0;
    __asm__ volatile("mov %0, x20" : "=r"(meta_bits));
    const void* meta = reinterpret_cast<const void*>(meta_bits);
    uint32_t key_stride = 16u;
    uint32_t value_stride = 8u;
    if (meta && bir::low_contains(meta)) {
        const void* km = nullptr;
        const void* vm = nullptr;
        std::memcpy(&km, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(km));
        std::memcpy(&vm, static_cast<const uint8_t*>(meta) + 0x58u, sizeof(vm));
        size_t ks = 0u, vs = 0u;
        if (bir_meta_stride(km, ks) && ks >= 1u && ks <= 256u) key_stride = static_cast<uint32_t>(ks);
        if (bir_meta_stride(vm, vs) && vs >= 1u && vs <= 256u) value_stride = static_cast<uint32_t>(vs);
    }
    if (capacity > (1ull << 20)) capacity = (1ull << 20);
    uint32_t scale = 2u;
    while (((1ull << scale) * 3ull) / 4ull < capacity) {
        ++scale;
        if (scale >= 20u) break;
    }
    void* r = bir_dict_storage_create(scale, key_stride, value_stride);
    bir_diag_log(BIR_DIAG_INFO, "arr",
                 "dictalloc cap=%llu meta=%p kstride=%u vstride=%u scale=%u -> %p",
                 (unsigned long long)capacity, meta, key_stride, value_stride, scale, r);
    return r;
}

extern "C" uint64_t rt_native_dict_ensure_unique_helper(void* slot_ptr,
                                                       uint64_t is_unique,
                                                       uint64_t capacity,
                                                       uint64_t meta_candidate,
                                                       uint64_t r4, uint64_t r5,
                                                       uint64_t r6, uint64_t r7) {
    (void)r4; (void)r5; (void)r6; (void)r7;
    size_t key_stride = 16u;
    size_t value_stride = 8u;
    const void* meta = reinterpret_cast<const void*>(meta_candidate);
    if (meta && bir::low_contains(meta)) {
        const void* km = nullptr;
        const void* vm = nullptr;
        std::memcpy(&km, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(km));
        std::memcpy(&vm, static_cast<const uint8_t*>(meta) + 0x58u, sizeof(vm));
        bir_meta_stride(km, key_stride);
        bir_meta_stride(vm, value_stride);
    }
    if (!slot_ptr) return 0u;
    auto* slot = static_cast<void**>(slot_ptr);
    void* old_storage = *slot;
    uint64_t old_limit = 0u;
    uint32_t old_scale = 0u;
    uint64_t old_count = 0u;
    size_t old_key_stride = key_stride;
    size_t old_value_stride = value_stride;
    if (old_storage) {
        const auto* h = static_cast<const BirDictStorageHeader*>(old_storage);
        old_limit = h->capacity_limit;
        old_scale = h->scale;
        old_count = h->count;
        if (auto* tr = bir_dict_trailer(old_storage)) {
            if (tr->key_stride) old_key_stride = tr->key_stride;
            if (tr->value_stride) old_value_stride = tr->value_stride;
        }
        // 旧存储有效布局优先（同一字典实例应保持布局一致）。
        if (old_scale > 0u && bir_dict_trailer(old_storage)) {
            key_stride = old_key_stride;
            value_stride = old_value_stride;
        }
    }
    const bool empty_singleton = (old_scale == 0u && old_limit == 0u && old_count == 0u);
    if (old_storage && !empty_singleton && is_unique && capacity <= old_limit) {
        return 0u;
    }
    uint32_t scale = (old_scale < 3u) ? 3u : old_scale;
    while (((1ull << scale) * 3ull) / 4ull < capacity) {
        ++scale;
        if (scale >= 20u) break;
    }
    void* fresh = bir_dict_storage_create(scale, static_cast<uint32_t>(key_stride),
                                          static_cast<uint32_t>(value_stride));
    if (!fresh) return 0u;
    bir_diag_log(BIR_DIAG_INFO, "arr",
                 "dict ensure slot=%p meta=%p ks=%zu vs=%zu cap=%llu old=%p",
                 slot_ptr, meta, key_stride, value_stride,
                 (unsigned long long)capacity, old_storage);
    // 复制旧条目（按真实 Key/Value 步长）
    if (old_storage && old_count > 0u && old_scale > 0u) {
        const auto* oh = static_cast<const BirDictStorageHeader*>(old_storage);
        const uint64_t old_buckets = 1ull << old_scale;
        const auto* old_meta = reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(old_storage) + 0x40);
        auto* nh = static_cast<BirDictStorageHeader*>(fresh);
        const uint64_t new_buckets = 1ull << nh->scale;
        uint64_t new_meta[16] = {};
        auto* new_keys = static_cast<uint8_t*>(nh->keys);
        auto* new_values = static_cast<uint8_t*>(nh->values);
        for (uint64_t i = 0; i < old_buckets; ++i) {
            const bool used = (old_meta[i >> 6] >> (i & 63u)) & 1u;
            if (!used) continue;
            const uint8_t* old_keys = static_cast<const uint8_t*>(oh->keys);
            const uint8_t* old_values = static_cast<const uint8_t*>(oh->values);
            uint64_t b = i & (new_buckets - 1u);
            while ((new_meta[b >> 6] >> (b & 63u)) & 1u) b = (b + 1u) & (new_buckets - 1u);
            new_meta[b >> 6] |= (1ull << (b & 63u));
            std::memcpy(new_keys + b * key_stride, old_keys + i * old_key_stride,
                        std::min(key_stride, old_key_stride));
            std::memcpy(new_values + b * value_stride, old_values + i * old_value_stride,
                        std::min(value_stride, old_value_stride));
            ++nh->count;
        }
        std::memcpy(static_cast<uint8_t*>(fresh) + 0x40, new_meta,
                    static_cast<size_t>((new_buckets + 63u) >> 6) * 8u);
    }
    *slot = fresh;
    return 1u;
}

#if defined(__aarch64__)
#if defined(__APPLE__)
#define BIR_CB_ASM_SYM(x) "_" #x
#else
#define BIR_CB_ASM_SYM(x) #x
#endif
extern "C" __attribute__((naked)) uint64_t rt_native_dict_ensure_unique() {
    __asm__ volatile(
        "mov x7, x6\n"
        "mov x6, x5\n"
        "mov x5, x4\n"
        "mov x4, x3\n"
        "mov x3, x2\n"
        "mov x2, x1\n"
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_CB_ASM_SYM(rt_native_dict_ensure_unique_helper) "\n");
}
#else
extern "C" uint64_t rt_native_dict_ensure_unique(void* slot_ptr, uint64_t is_unique, uint64_t capacity,
                                                 uint64_t meta_candidate, uint64_t r4, uint64_t r5,
                                                 uint64_t r6, uint64_t r7) {
    return rt_native_dict_ensure_unique_helper(slot_ptr, is_unique, capacity,
                                               meta_candidate, r4, r5, r6, r7);
}
#endif

extern "C" uint64_t rt_native_dict_unchecked_remove_helper(void* out_key, void* out_value,
                                                           uint64_t bucket, uint64_t is_unique,
                                                           const void* meta, void* slot) {
    (void)is_unique; (void)meta;
    if (!slot) return 0u;
    auto* slot_ptr = static_cast<void**>(slot);
    void* storage = *slot_ptr;
    if (!storage) return 0u;
    auto* hdr = static_cast<BirDictStorageHeader*>(storage);
    if (hdr->scale == 0u || hdr->scale > 20u || !hdr->keys || !hdr->values) return 0u;
    size_t key_stride = 16u;
    size_t value_stride = 8u;
    if (auto* tr = bir_dict_trailer(storage)) {
        if (tr->key_stride) key_stride = tr->key_stride;
        if (tr->value_stride) value_stride = tr->value_stride;
    }
    if (out_key) std::memset(out_key, 0, key_stride);
    if (out_value) std::memset(out_value, 0, value_stride);
    const uint64_t bucket_count = 1ull << hdr->scale;
    if (bucket >= bucket_count) return 0u;
    auto* meta_words = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(storage) + 0x40u);
    const uint64_t bit = 1ull << (bucket & 63u);
    if ((meta_words[bucket >> 6] & bit) == 0u) return 0u;
    if (out_key) {
        std::memcpy(out_key, static_cast<uint8_t*>(hdr->keys) + bucket * key_stride, key_stride);
    }
    if (out_value) {
        std::memcpy(out_value, static_cast<uint8_t*>(hdr->values) + bucket * value_stride, value_stride);
    }
    meta_words[bucket >> 6] &= ~bit;
    std::memset(static_cast<uint8_t*>(hdr->keys) + bucket * key_stride, 0, key_stride);
    std::memset(static_cast<uint8_t*>(hdr->values) + bucket * value_stride, 0, value_stride);
    if (hdr->count > 0u) --hdr->count;
    return 1u;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_native_dict_unchecked_remove() {
    __asm__ volatile(
        "mov x5, x20\n"
        "b " BIR_CB_ASM_SYM(rt_native_dict_unchecked_remove_helper) "\n");
}
#else
extern "C" void rt_native_dict_unchecked_remove(void* out_key, void* out_value,
                                                uint64_t bucket, uint64_t is_unique,
                                                const void* meta, void* slot) {
    rt_native_dict_unchecked_remove_helper(out_key, out_value, bucket, is_unique, meta, slot);
}
#endif

extern "C" void* rt_set_storage_resize_helper(void* original, uint64_t capacity, uint64_t move, const void* meta);
extern "C" void* rt_swift_set_init_min_capacity(uint64_t capacity, const void* a1, const void* a2) {
    (void)a1; (void)a2;
    if (capacity > (1ull << 18)) capacity = 0u;
    return rt_set_storage_resize_helper(nullptr, capacity, 1u, nullptr);
}

// ---- Swift Set 原生存储（_RawSetStorage 兼容布局：metadata bitset 在 +0x38） ----
struct BirSetStorageHeader {
    uint64_t metadata;
    uint64_t refcount;
    uint64_t count;
    uint64_t capacity_limit;
    uint32_t scale;
    uint32_t reserved;
    uint64_t seed;
    void*    keys;
};

extern "C" void* rt_set_storage_allocate_helper(uint64_t capacity, const void* meta) {
    void* r = rt_set_storage_resize_helper(nullptr, capacity, 1u, meta);
    bir_diag_log(BIR_DIAG_INFO, "arr", "setalloc cap=%llu meta=%p -> %p",
                 (unsigned long long)capacity, meta, r);
    return r;
}

extern "C" void* rt_set_storage_resize_helper(void* original, uint64_t capacity,
                                              uint64_t move, const void* meta) {
    (void)move;
    (void)meta;
    if (capacity > (1ull << 20)) capacity = (1ull << 20);
    uint32_t scale = 3u;
    while (((1ull << scale) * 3ull) / 4ull < capacity) {
        ++scale;
        if (scale >= 20u) break;
    }
    const uint64_t bucket_count = 1ull << scale;
    const uint64_t meta_words = (bucket_count + 63ull) >> 6;
    const size_t total = 0x38u + static_cast<size_t>(meta_words * 8u);
    // Swift _SetStorage 的 bucket 步长 = Element 的 VWT stride（如 ValueBoxKey 为 24）。
    size_t bucket_stride = 16u;
    size_t bucket_align = 8u;
    if (meta && reinterpret_cast<uintptr_t>(meta) >= 0x10000u &&
        (reinterpret_cast<uintptr_t>(meta) & 7u) == 0u) {
        const void* elem_meta = nullptr;
        memcpy(&elem_meta, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(elem_meta));
        const uintptr_t em = reinterpret_cast<uintptr_t>(elem_meta);
        if (em < 0x10000u || (em & 7u) != 0u) elem_meta = meta;
        const void* vwt = nullptr;
        memcpy(&vwt, static_cast<const uint8_t*>(elem_meta) - 8u, sizeof(vwt));
        const uintptr_t v = reinterpret_cast<uintptr_t>(vwt);
        if (v >= 0x10000u && (v & 7u) == 0u) {
            uint64_t esize = 0u, estride = 0u;
            uint32_t eflags = 0u;
            memcpy(&esize, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(esize));
            memcpy(&estride, static_cast<const uint8_t*>(vwt) + 0x48u, sizeof(estride));
            memcpy(&eflags, static_cast<const uint8_t*>(vwt) + 0x50u, sizeof(eflags));
            if (estride >= 1u && estride <= 4096u) bucket_stride = static_cast<size_t>(estride);
            else if (esize >= 1u && esize <= 4096u) bucket_stride = static_cast<size_t>(esize);
            const size_t al = static_cast<size_t>(eflags & 0xFFu) + 1u;
            if (al >= 1u && al <= 64u && (al & (al - 1u)) == 0u) bucket_align = al;
        }
    }
    auto* storage = static_cast<uint8_t*>(bir::low_alloc(total, 16u));
    if (!storage) return original;
    std::memset(storage, 0, total);
    auto* hdr = reinterpret_cast<BirSetStorageHeader*>(storage);
    hdr->metadata = reinterpret_cast<uint64_t>(&g_bir_dict_dummy_metadata[0]);
    hdr->refcount = 1u;
    hdr->count = 0u;
    hdr->capacity_limit = (bucket_count * 3ull) / 4ull;
    if (hdr->capacity_limit == 0u) hdr->capacity_limit = 1u;
    hdr->scale = scale;
    hdr->reserved = static_cast<uint32_t>(bucket_stride);
    hdr->seed = kBirDictSeed ^ 0x517CC1B727220A95ull;
    hdr->keys = bir::low_alloc(static_cast<size_t>(bucket_count * bucket_stride), bucket_align);
    if (hdr->keys) std::memset(hdr->keys, 0, static_cast<size_t>(bucket_count * bucket_stride));
    bir_diag_log(BIR_DIAG_INFO, "arr",
                 "setalloc_stride meta=%p bucket_stride=%zu buckets=%llu cap=%llu",
                 meta, bucket_stride, (unsigned long long)bucket_count,
                 (unsigned long long)capacity);
    // 旧集合非空时按旧桶复制 key（保持确定性，调用方随后会重算哈希）
    if (original) {
        const auto* oh = static_cast<const BirSetStorageHeader*>(original);
        if (oh->count > 0u && oh->scale > 0u && oh->keys) {
            const uint64_t old_buckets = 1ull << oh->scale;
            const auto* old_meta = reinterpret_cast<const uint64_t*>(
                static_cast<const uint8_t*>(original) + 0x38u);
            auto* new_meta = reinterpret_cast<uint64_t*>(storage + 0x38u);
            const auto* old_keys = static_cast<const uint8_t*>(oh->keys);
            auto* new_keys = static_cast<uint8_t*>(hdr->keys);
            for (uint64_t i = 0; i < old_buckets; ++i) {
                if (!((old_meta[i >> 6] >> (i & 63u)) & 1u)) continue;
                uint64_t b = i & (bucket_count - 1u);
                while ((new_meta[b >> 6] >> (b & 63u)) & 1u)
                    b = (b + 1u) & (bucket_count - 1u);
                new_meta[b >> 6] |= (1ull << (b & 63u));
                std::memcpy(new_keys + b * bucket_stride, old_keys + i * bucket_stride, bucket_stride);
                ++hdr->count;
            }
        }
    }
    return storage;
}

extern "C" void* rt_set_storage_copy_helper(const void* original) {
    if (!original) return nullptr;
    const auto* oh = static_cast<const BirSetStorageHeader*>(original);
    uint32_t scale = oh->scale & 0x1Fu;
    if (scale > 20u) scale = 20u;
    size_t bucket_stride = static_cast<size_t>(oh->reserved);
    if (bucket_stride < 1u || bucket_stride > 4096u) bucket_stride = 8u;
    const uint64_t bucket_count = 1ull << scale;
    const uint64_t meta_words = (bucket_count + 63ull) >> 6;
    const size_t total = 0x38u + static_cast<size_t>(meta_words * 8u);
    auto* storage = static_cast<uint8_t*>(bir::low_alloc(total, 16u));
    if (!storage) return nullptr;
    std::memset(storage, 0, total);
    auto* hdr = reinterpret_cast<BirSetStorageHeader*>(storage);
    hdr->metadata = oh->metadata;
    hdr->refcount = 1u;
    hdr->count = oh->count;
    hdr->capacity_limit = oh->capacity_limit;
    hdr->scale = scale;
    hdr->reserved = static_cast<uint32_t>(bucket_stride);
    hdr->seed = oh->seed;
    hdr->keys = bir::low_alloc(static_cast<size_t>(bucket_count * bucket_stride), 16u);
    if (hdr->keys) {
        std::memset(hdr->keys, 0, static_cast<size_t>(bucket_count * bucket_stride));
        if (oh->keys) {
            std::memcpy(hdr->keys, oh->keys, static_cast<size_t>(bucket_count * bucket_stride));
        }
    }
    if (oh->count > 0u) {
        std::memcpy(storage + 0x38u,
                    static_cast<const uint8_t*>(original) + 0x38u,
                    static_cast<size_t>(meta_words * 8u));
    }
    bir_diag_log(BIR_DIAG_INFO, "arr", "setcopy orig=%p new=%p scale=%u stride=%zu count=%llu",
                 original, storage, scale, bucket_stride,
                 (unsigned long long)oh->count);
    return storage;
}

// Swift.Hasher（72 字节结构；使用自描述快照哈希，finalize 对 72 字节状态做 FNV-1a）
extern "C" void rt_swift_hasher_seed_helper(void* out, uint64_t seed) {
    if (!out) return;
    std::memset(out, 0, 72u);
    auto* words = static_cast<uint64_t*>(out);
    words[0] = 0x4249524841534831ull;
    words[1] = seed;
    words[2] = seed * 0x9E3779B97F4A7C15ull;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_hasher_init_seed() {
    __asm__ volatile(
        "mov x1, x0\n"
        "mov x0, x8\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_seed_helper) "\n");
}
#else
extern "C" void rt_swift_hasher_init_seed(void* out, uint64_t seed) {
    rt_swift_hasher_seed_helper(out, seed);
}
#endif
extern "C" uint64_t rt_swift_hasher_finalize_helper(void* self) {
    if (!self) return 0u;
    const auto* bytes = static_cast<const uint8_t*>(self);
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < 72u; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 0x100000001B3ull;
    }
    return h;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) uint64_t rt_swift_hasher_finalize() {
    __asm__ volatile(
        "mov x0, x20\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_finalize_helper) "\n");
}
#else
extern "C" uint64_t rt_swift_hasher_finalize(void* self) {
    return rt_swift_hasher_finalize_helper(self);
}
#endif
extern "C" void rt_swift_hasher_combine_byte_helper(void* self, uint32_t byte) {
    if (!self) return;
    auto* words = static_cast<uint64_t*>(self);
    uint64_t h = words[3];
    if (h == 0u) h = 0xCBF29CE484222325ull ^ words[1];
    h ^= static_cast<uint64_t>(byte & 0xFFu);
    h *= 0x100000001B3ull;
    words[3] = h;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_hasher_combine_byte() {
    __asm__ volatile(
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_combine_byte_helper) "\n");
}
#else
extern "C" void rt_swift_hasher_combine_byte(void* self, uint32_t byte) {
    rt_swift_hasher_combine_byte_helper(self, byte);
}
#endif
extern "C" void rt_swift_hasher_combine_u64_helper(void* self, uint64_t value) {
    if (!self) return;
    for (int i = 0; i < 8; ++i) {
        rt_swift_hasher_combine_byte_helper(self,
            static_cast<uint32_t>((value >> (i * 8)) & 0xFFu));
    }
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_hasher_combine_u64() {
    __asm__ volatile(
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_combine_u64_helper) "\n");
}
#else
extern "C" void rt_swift_hasher_combine_u64(void* self, uint64_t value) {
    rt_swift_hasher_combine_u64_helper(self, value);
}
#endif

extern "C" void rt_swift_hasher_combine_bytes_helper(void* self, const uint8_t* start, const uint8_t* end) {
    if (!self || !start || !end || end < start) return;
    const size_t n = static_cast<size_t>(end - start);
    for (size_t i = 0; i < n; ++i) rt_swift_hasher_combine_byte_helper(self, start[i]);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_hasher_combine_bytes() {
    __asm__ volatile(
        "mov x3, x20\n"
        "mov x2, x1\n"
        "mov x1, x0\n"
        "mov x0, x3\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_combine_bytes_helper) "\n");
}
#else
extern "C" void rt_swift_hasher_combine_bytes(void* self, const uint8_t* start, const uint8_t* end) {
    rt_swift_hasher_combine_bytes_helper(self, start, end);
}
#endif

extern "C" void rt_swift_hasher_combine_u32_helper(void* self, uint32_t value) {
    if (!self) return;
    for (int i = 0; i < 4; ++i) {
        rt_swift_hasher_combine_byte_helper(self, (value >> (i * 8)) & 0xFFu);
    }
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_hasher_combine_u32() {
    __asm__ volatile(
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_CB_ASM_SYM(rt_swift_hasher_combine_u32_helper) "\n");
}
#else
extern "C" void rt_swift_hasher_combine_u32(void* self, uint32_t value) {
    rt_swift_hasher_combine_u32_helper(self, value);
}
#endif

extern "C" int64_t rt_swift_hasher_hash_seed_helper(int64_t seed, uint64_t value) {
    uint64_t x = static_cast<uint64_t>(seed) ^ (value + 0x9E3779B97F4A7C15ull +
                                              (static_cast<uint64_t>(seed) << 6) +
                                              (static_cast<uint64_t>(seed) >> 2));
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27; x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return static_cast<int64_t>(x);
}

extern "C" int64_t rt_swift_hasher_hash_seed_bytes_count(int64_t seed, uint64_t bytes, int64_t count) {
    return rt_swift_hasher_hash_seed_helper(seed, bytes ^ static_cast<uint64_t>(count));
}

extern "C" void rt_swift_string_hash_into_helper(void* hasher, uint64_t a, uint64_t b) {
    if (!hasher) return;
    BirSwiftString str{a, reinterpret_cast<void*>(static_cast<uintptr_t>(b))};
    std::string decoded;
    if (!decode_swift_string(str, decoded)) return;
    for (unsigned char c : decoded) {
        rt_swift_hasher_combine_byte_helper(hasher, c);
    }
}

// $ss23CustomStringConvertibleP11descriptionSSvgTj
// dispatch thunk of CustomStringConvertible.description.getter
// Swift 值类型 self 通过 x20 间接传入（此处为 Int32）。
extern "C" __attribute__((used)) BirSwiftString rt_swift_custom_string_description_helper(const void* self_ptr) {
    if (!self_ptr) return make_heap_swift_string("", 0u, true);
    int32_t v = 0;
    memcpy(&v, self_ptr, sizeof(v));
    char buf[32];
    const int n = snprintf(buf, sizeof(buf), "%d", v);
    return make_heap_swift_string(buf, n > 0 ? static_cast<size_t>(n) : 0u, true);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_custom_string_description() {
    __asm__ volatile(
        "mov x0, x20\n\t"
        "b " BIR_ASM_SYM("rt_swift_custom_string_description_helper") "\n\t");
}
#else
extern "C" BirSwiftString rt_swift_custom_string_description(const void* self_ptr) {
    return rt_swift_custom_string_description_helper(self_ptr);
}
#endif

// $sSS_5radix9uppercaseSSx_SiSbtcSzRzlufC
// Swift.String.init<A: BinaryInteger>(_ value: A, radix: Int, uppercase: Bool) -> String
BirSwiftString rt_swift_string_init_radix(const void* value_ptr, int64_t radix,
                                          int32_t uppercase, const void*,
                                          const void*) {
    uint64_t v = 0u;
    if (value_ptr) v = *static_cast<const uint64_t*>(value_ptr);
    if (radix < 2 || radix > 36) radix = 10;
    const char* alphabet = uppercase ? "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                     : "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string out;
    if (v == 0u) {
        out = "0";
    } else {
        while (v != 0u) {
            const uint64_t d = v % static_cast<uint64_t>(radix);
            out.push_back(alphabet[d]);
            v /= static_cast<uint64_t>(radix);
        }
        std::reverse(out.begin(), out.end());
    }
    return make_heap_swift_string(out.data(), out.size(), true);
}

// $sSD10FoundationE36_unconditionallyBridgeFromObjectiveCySDyxq_GSo12NSDictionaryCSgFZ
// static (extension in Foundation):Swift.Dictionary._unconditionallyBridgeFromObjectiveC(__C.NSDictionary?) -> [Key: Value]
void* rt_swift_dictionary_unconditionally_bridge_from_objc(const void*, const void*, const void*) {
    return bir_swift_empty_dictionary_storage();
}

// $ss018_bridgeAnyObjectToB0yypyXlSgF
// Swift._bridgeAnyObjectToAny(Swift.AnyObject?) -> Any
struct BirSwiftAnyHFA { void* words[4]; };

BirSwiftAnyHFA rt_swift_bridge_anyobject_to_any(const void* obj) {
    BirSwiftAnyHFA out{};
    if (!obj) return out;
    out.words[0] = const_cast<void*>(obj);
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    const uintptr_t top = bits >> 56;
    if (top == 0xB4u) {
        void* isa = nullptr;
        memcpy(&isa, obj, sizeof(isa));
        out.words[3] = objc_swift_metadata_for_isa(isa);
    } else if (bir::low_contains(obj)) {
        const void* meta = nullptr;
        memcpy(&meta, obj, sizeof(meta));
        out.words[3] = const_cast<void*>(meta);
    } else {
        const void* meta = nullptr;
        memcpy(&meta, obj, sizeof(meta));
        out.words[3] = const_cast<void*>(meta);
    }
    return out;
}

// $ss27_bridgeAnythingToObjectiveCyyXlxlF
// Swift._bridgeAnythingToObjectiveC<A>(A) -> Swift.AnyObject
// ABI：x0 为值缓冲区指针，x1 为类型 metadata。
void* rt_swift_bridge_anything_to_objc(const void* value, const void* meta) {
    if (!value) return nullptr;
    if (meta == swift_string_value_metadata() || meta == swift_string_storage_metadata()) {
        BirSwiftString s{};
        memcpy(&s, value, sizeof(s));
        return rt_swift_string_bridge_to_objc(s);
    }
    // 引用类型（class / ObjC 对象）：缓冲区首字即对象指针，返回强引用对象。
    void* obj = nullptr;
    memcpy(&obj, value, sizeof(obj));
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (obj && (bits & 0x7u) == 0u && bits >= 0x10000u &&
        (bits >> 56) != 0xFFu) {
        // 进一步确认对象头部所在地址可读
        const uintptr_t top = bits >> 56;
        if (top == 0u || top == 0xB4u || bir::low_contains(obj)) {
            objc_rt_retain(obj);
            return obj;
        }
    }
    return nullptr;
}

// $sSQ2eeoiySbx_xtFZTj
// dispatch thunk of static Swift.Equatable.== infix(A, A) -> Swift.Bool
// ABI：x0/x1 为左右值缓冲区指针（泛型间接传参），x2 为类型 metadata。
size_t equatable_value_size(const void* meta) {
    if (!meta) return sizeof(void*);
    {
        std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
        SwiftTypeLayout layout{};
        if (query_managed_layout_unlocked(meta, layout)) {
            if (layout.size > 0u && layout.size <= 4096u) return layout.size;
        }
    }
    const uint8_t* slot = static_cast<const uint8_t*>(meta) - 8u;
    if (bir::low_contains(slot) || bir_diag_is_module_address(slot)) {
        const void* vwt = nullptr;
        memcpy(&vwt, slot, sizeof(vwt));
        if (vwt && (bir::low_contains(vwt) || bir_diag_is_module_address(vwt))) {
            const uint8_t* lay = static_cast<const uint8_t*>(vwt) + 0x40u;
            if (bir::low_contains(lay) || bir_diag_is_module_address(lay)) {
                SwiftTypeLayout layout{};
                memcpy(&layout, lay, sizeof(layout));
                if (layout.size > 0u && layout.size <= 4096u) return layout.size;
            }
        }
    }
    return sizeof(void*);
}

bool rt_swift_equatable_dispatch_eq(const void* lhs, const void* rhs, const void* meta) {
    if (lhs == rhs) return true;
    if (!lhs || !rhs) return false;
    const size_t sz = equatable_value_size(meta);
    if (sz == 1u || sz == 2u || sz == 4u || sz == 8u || sz == 16u || sz == 32u) {
        return memcmp(lhs, rhs, sz) == 0;
    }
    if (sz <= 256u) return memcmp(lhs, rhs, sz) == 0;
    return memcmp(lhs, rhs, sizeof(void*)) == 0;
}

// $ss5print_9separator10terminatoryypd_S2StFfA0_ (Swift.print 默认 separator = " ")
BirSwiftString rt_swift_print_default_separator() {
    return make_heap_swift_string(" ", 1u, true);
}

// $ss5print_9separator10terminatoryypd_S2StFfA1_ (Swift.print 默认 terminator = "\n")
BirSwiftString rt_swift_print_default_terminator() {
    return make_heap_swift_string("\n", 1u, true);
}

std::string format_any_element(const uint8_t* elem_ptr, size_t elem_stride) {
    if (!elem_ptr || elem_stride < sizeof(uint64_t)) {
        return "<Any>";
    }
    uint64_t words[4]{};
    const size_t copy_sz = (elem_stride < sizeof(words)) ? elem_stride : sizeof(words);
    memcpy(words, elem_ptr, copy_sz);

    // 尝试将前两个字解析为 BirSwiftString
    if (elem_stride >= sizeof(BirSwiftString)) {
        const BirSwiftString candidate{words[0], reinterpret_cast<void*>(words[1])};
        const uintptr_t obj_bits = reinterpret_cast<uintptr_t>(candidate.object);
        const bool is_small = (obj_bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) ==
                              (kBridgeObjBitImmortal | kBridgeObjBitSmall);
        const bool is_cocoa = (obj_bits & (kBridgeObjBitCocoa | kBridgeObjBitSmall)) ==
                              kBridgeObjBitCocoa;
        bool is_bir_str = false;
        if (is_valid_user_ptr(candidate.object)) {
            const auto* st = static_cast<const SwiftStringStorage*>(candidate.object);
            is_bir_str = (st->magic == kSwiftStringMagic);
        }
        if (is_small || is_cocoa || is_bir_str ||
            reinterpret_cast<const void*>(words[3]) == swift_string_value_metadata()) {
            std::string decoded;
            if (decode_swift_string(candidate, decoded)) {
                return decoded;
            }
        }
    }

    // 尝试将首字解析为 Foundation NSString（BirStringObj）
    const void* p0 = reinterpret_cast<const void*>(words[0]);
    if (is_valid_user_ptr(p0)) {
        const auto* hdr = static_cast<const ObjcObject*>(p0);
        if (hdr->kind == 1u) {
            std::string decoded;
            if (extract_nsstring_utf8(p0, decoded)) {
                return decoded;
            }
        }
    }

    char buf[64]{};
    snprintf(buf, sizeof(buf), "<Any:0x%llx>", static_cast<unsigned long long>(words[0]));
    return std::string(buf);
}

// $ss5print_9separator10terminatoryypd_S2StF
// Swift.print(_: Any..., separator: Swift.String, terminator: Swift.String) -> ()
void rt_swift_print(void* items_array, BirSwiftString separator, BirSwiftString terminator) {
    std::string sep;
    if (!decode_swift_string(separator, sep)) {
        sep = " ";
    }
    std::string term;
    if (!decode_swift_string(terminator, term)) {
        term = "\n";
    }

    std::string line;
    if (is_valid_user_ptr(items_array)) {
        uint64_t arr_count = 0u, arr_cap = 0u;
        size_t arr_stride = kDefaultArrayStride;
        const void* arr_elem_type = nullptr;
        const uint8_t* arr_base = nullptr;
        size_t arr_n = 0u;
        size_t arr_step = kDefaultArrayStride;
        if (swift_array_storage_lookup(items_array, &arr_elem_type, &arr_stride, &arr_count, &arr_cap)) {
            arr_n = (arr_count > 1024u) ? 1024u : static_cast<size_t>(arr_count);
            arr_step = (arr_stride > 0u && arr_stride <= kMaxSafeElementStride)
                    ? arr_stride : kDefaultArrayStride;
            arr_base = static_cast<const uint8_t*>(swift_array_elements(items_array));
        } else {
            uint64_t c0 = 0u;
            memcpy(&c0, static_cast<const uint8_t*>(items_array) + 0x10u, sizeof(c0));
            if (c0 > 0u && c0 <= 1024u) {
                arr_n = static_cast<size_t>(c0);
                arr_base = static_cast<const uint8_t*>(items_array) + 0x20u;
                arr_step = kDefaultArrayStride;
            } else {
                const auto* hdr = static_cast<const ObjcObject*>(items_array);
                if (hdr->kind == 1u) {
                    extract_nsstring_utf8(items_array, line);
                }
            }
        }
        if (arr_base) {
            for (size_t i = 0u; i < arr_n; ++i) {
                if (i > 0u) line += sep;
                line += format_any_element(arr_base + i * arr_step, arr_step);
            }
        }
    }

    if (!term.empty() && term.back() == '\n') {
        fprintf(stderr, "[Swift.print] %s%s", line.c_str(), term.c_str());
    } else {
        fprintf(stderr, "[Swift.print] %s%s\n", line.c_str(), term.c_str());
    }
    bir_diag_log(BIR_DIAG_INFO, "swiftprint", "%s", line.c_str());
}

// $sSayxSicig — Array<Element>.subscript(Int) -> Element（x8 间接返回）
extern "C" void* rt_swift_array_subscript_get_helper(uint64_t index, void* storage,
                                                    const void* meta, void* out) {
    (void)meta;
    if (!out) return out;
    const void* elem_type = nullptr;
    size_t stride = 8u;
    uint64_t count = 0u;
    if (!swift_array_storage_lookup(storage, &elem_type, &stride, &count, nullptr)) {
        // 兼容 swift_allocObject 直接分配的数组存储（无前缀）
        stride = 8u;
        count = storage ? *reinterpret_cast<const uint64_t*>(static_cast<uint8_t*>(storage) + 0x10u) : 0u;
    }
    if (stride == 0u || stride > 64u) stride = 8u;
    if (!storage || index >= count) {
        std::memset(out, 0, stride);
        return out;
    }
    size_t copy_size = stride;
    if (elem_type && (reinterpret_cast<uintptr_t>(elem_type) & 7u) == 0u) {
        const void* vwt = reinterpret_cast<const void* const*>(elem_type)[-1];
        if (vwt && (reinterpret_cast<uintptr_t>(vwt) & 7u) == 0u) {
            uint64_t sz = 0u;
            std::memcpy(&sz, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(sz));
            if (sz > 0u && sz <= stride) copy_size = static_cast<size_t>(sz);
        }
    }
    const uint8_t* elems = static_cast<const uint8_t*>(swift_array_elements(storage));
    if (!elems) elems = static_cast<const uint8_t*>(storage) + 0x20u;
    std::memcpy(out, elems + index * stride, copy_size);
    return out;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_array_subscript_get() {
    __asm__ volatile(
        "mov x3, x8\n"
        "b " BIR_CB_ASM_SYM(rt_swift_array_subscript_get_helper) "\n");
}
#else
extern "C" void* rt_swift_array_subscript_get(uint64_t index, void* storage,
                                              const void* meta, void* out) {
    return rt_swift_array_subscript_get_helper(index, storage, meta, out);
}
#endif

// $sSa13_adoptStorage_5countSayxG_SpyxGts016_ContiguousArrayB0CyxGn_SitFZ
// Swift.Array._adoptStorage(_:count:) -> ([Element], UnsafeMutablePointer<Element>)
BirSwiftArrayPair rt_swift_array_adopt_storage(void* storage, uint64_t count) {
    if (count > kMaxSafeArrayElements) return {nullptr, nullptr};
    const void* storage_meta = nullptr;
    const void* elem_meta = nullptr;
    size_t stride = 8u;
    if (storage) {
        std::memcpy(&storage_meta, storage, sizeof(storage_meta));
        if (storage_meta && bir::low_contains(storage_meta)) {
            std::memcpy(&elem_meta, static_cast<const uint8_t*>(storage_meta) + 0x50u,
                        sizeof(elem_meta));
            if (elem_meta) {
                const uint8_t* vwt = static_cast<const uint8_t*>(elem_meta) - 8u;
                uint64_t vwt_stride = 0u;
                std::memcpy(&vwt_stride, vwt + 0x48u, sizeof(vwt_stride));
                if (vwt_stride >= 1u && vwt_stride <= 64u) stride = static_cast<size_t>(vwt_stride);
            }
        }
    }
    const size_t need = 0x20u + static_cast<size_t>(count) * stride;
    const size_t orig_size = storage ? bir::low_alloc_size(storage) : 0u;
    bir_diag_log(BIR_DIAG_INFO, "arr",
                 "adoptStorage storage=%p meta=%p elem=%p stride=%zu count=%llu orig_size=%zu",
                 storage, storage_meta, elem_meta, stride, (unsigned long long)count, orig_size);
    if (storage && orig_size >= need && orig_size >= 0x20u && stride == 8u) {
        auto* words = static_cast<uint64_t*>(storage);
        words[2] = count; // +0x10
        words[3] = count; // +0x18
        return {storage, static_cast<uint8_t*>(storage) + 0x20u};
    }
    void* fresh = swift_array_storage_create(count, count, elem_meta, stride, stride,
                                             swift_array_storage_metadata());
    if (!fresh) return {nullptr, nullptr};
    return {fresh, swift_array_elements_mut(fresh)};
}

// $ss27_allocateUninitializedArrayySayxG_BptBwlF
// Swift._allocateUninitializedArray<A>(Builtin.Word) -> ([A], Builtin.RawPointer)
BirSwiftArrayPair rt_swift_allocate_uninitialized_array(size_t count, const void* element_type) {
    if (count > kMaxSafeArrayElements) {
        return {nullptr, nullptr};
    }

    size_t elem_stride = kDefaultArrayStride;
    size_t elem_align  = kSwiftMinAlign;
    if (element_type) {
        std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
        SwiftTypeLayout layout{};
        if (query_managed_layout_unlocked(element_type, layout)) {
            if (layout.stride > 0u && layout.stride <= kMaxSafeElementStride) {
                elem_stride = layout.stride;
            }
            const size_t a = static_cast<size_t>(layout.flags & 0xFFu) + 1u;
            if (a > elem_align && a <= 64u && (a & (a - 1u)) == 0u) {
                elem_align = a;
            }
        }
    }

    // 防止 count * elem_stride 溢出
    if (count > 0u && elem_stride > (kMaxSafeStringBytes / count)) {
        return {nullptr, nullptr};
    }
    void* storage = swift_array_storage_create(count, count, element_type, elem_stride,
                                               elem_align, swift_array_storage_metadata());
    if (!storage) {
        return {nullptr, nullptr};
    }
    void* elem_ptr = swift_array_elements_mut(storage);
    return {storage, elem_ptr};
}

// $ss27_finalizeUninitializedArrayySayxGABnlF
// Swift._finalizeUninitializedArray<A>(_:) -> [A]
void* rt_swift_finalize_uninitialized_array(void* array_object, const void*) {
    return array_object;
}

// $ss17_assertionFailure__4file4line5flagss5NeverOs12StaticStringV_SSAHSus6UInt32VtF
// Swift._assertionFailure(_: StaticString, _: String, file: StaticString, line: UInt, flags: UInt32) -> Never
// 按 ARM64 swiftcc 展开的标量寄存器布局接收参数（x0..x7 + 栈上 line/flags），记录清晰诊断而非崩溃
void rt_swift_assertion_failure(const char* prefix_ptr,
                                uint64_t    prefix_len,
                                uint8_t     prefix_flags,
                                uint64_t    msg_count_and_flags,
                                void*       msg_object,
                                const char* file_ptr,
                                uint64_t    file_len,
                                uint8_t     file_flags,
                                uint64_t    line,
                                uint32_t    flags) {
    const std::string prefix = decode_static_string(prefix_ptr, prefix_len, prefix_flags);
    std::string message;
    decode_swift_string(BirSwiftString{msg_count_and_flags, msg_object}, message);
    const std::string file = decode_static_string(file_ptr, file_len, file_flags);

    fprintf(stderr,
            "[Swift.assertionFailure] %s: %s (%s:%llu, flags=0x%x)\n",
            prefix.empty() ? "Assertion failed" : prefix.c_str(),
            message.c_str(),
            file.empty() ? "<unknown>" : file.c_str(),
            static_cast<unsigned long long>(line),
            flags);
}

// $ss17_assertionFailure__4file4line5flagss5NeverOs12StaticStringV_A2HSus6UInt32VtF
// StaticString 消息重载版本
void rt_swift_assertion_failure_static(const char* prefix_ptr,
                                       uint64_t    prefix_len,
                                       uint8_t     prefix_flags,
                                       const char* msg_ptr,
                                       uint64_t    msg_len,
                                       uint8_t     msg_flags,
                                       const char* file_ptr,
                                       uint64_t    file_len,
                                       uint8_t     file_flags,
                                       uint64_t    line,
                                       uint32_t    flags) {
    const std::string prefix  = decode_static_string(prefix_ptr, prefix_len, prefix_flags);
    const std::string message = decode_static_string(msg_ptr, msg_len, msg_flags);
    const std::string file    = decode_static_string(file_ptr, file_len, file_flags);

    fprintf(stderr,
            "[Swift.assertionFailure] %s: %s (%s:%llu, flags=0x%x)\n",
            prefix.empty() ? "Assertion failed" : prefix.c_str(),
            message.c_str(),
            file.empty() ? "<unknown>" : file.c_str(),
            static_cast<unsigned long long>(line),
            flags);
}

// ============================================================================
// 第五部分：Swift 5/6 复合 Metadata 构造与规范化缓存
// ============================================================================

// swift_getTupleTypeMetadata(request, flags, elements, labels, proposedWitnesses)
SwiftMetadataResponse rt_swift_getTupleTypeMetadata(size_t,
                                                    size_t             flags,
                                                    const void* const* elements,
                                                    const char*        labels,
                                                    const void*        proposed_witnesses) {
    const size_t num_elements = flags & 0xFFFFu;
    if (num_elements > 1024u) {
        return {nullptr, kMetadataStateComplete};
    }

    std::string cache_key;
    cache_key.reserve(16u + num_elements * 8u);
    append_raw_u64(cache_key, static_cast<uint64_t>(num_elements));
    for (size_t i = 0u; i < num_elements; ++i) {
        const void* elt = elements ? elements[i] : nullptr;
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(elt));
    }
    if (labels && is_valid_user_ptr(labels)) {
        cache_key.push_back('|');
        cache_key.append(labels);
    }

    std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
    auto it = g_tuple_meta_cache.find(cache_key);
    if (it != g_tuple_meta_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }

    // 分配：SwiftTupleMetadataRecord + SwiftTupleElement[num_elements] + SwiftValueWitnessTable + labels 副本
    const size_t elems_bytes = num_elements * sizeof(SwiftTupleElement);
    const size_t vwt_offset  =
        (sizeof(SwiftTupleMetadataRecord) + elems_bytes + 15u) & ~static_cast<size_t>(15u);
    const size_t label_len   = (labels && is_valid_user_ptr(labels)) ? (strlen(labels) + 1u) : 0u;
    const size_t total_bytes = vwt_offset + sizeof(SwiftValueWitnessTable) + label_len;

    void* mem = nullptr;
    mem = bir::low_alloc(total_bytes, kSwiftMinAlign);
    if (!mem) {
        return {nullptr, kMetadataStateComplete};
    }
    memset(mem, 0, total_bytes);

    auto* rec   = static_cast<SwiftTupleMetadataRecord*>(mem);
    auto* slots = reinterpret_cast<SwiftTupleElement*>(rec + 1);
    auto* vwt   = reinterpret_cast<SwiftValueWitnessTable*>(static_cast<uint8_t*>(mem) + vwt_offset);

    char* owned_labels = nullptr;
    if (label_len > 0u) {
        owned_labels = reinterpret_cast<char*>(vwt + 1);
        memcpy(owned_labels, labels, label_len);
    }

    size_t cur_offset = 0u;
    size_t max_align  = 1u;
    uint32_t tuple_extra = 0u;
    for (size_t i = 0u; i < num_elements; ++i) {
        const void* elt_type = elements ? elements[i] : nullptr;
        size_t elt_size  = sizeof(void*);
        size_t elt_align = alignof(void*);
        SwiftTypeLayout elt_layout{};
        if (query_runtime_layout_unlocked(elt_type, elt_layout)) {
            elt_size  = elt_layout.size;
            const size_t a = static_cast<size_t>(elt_layout.flags & 0xFFu) + 1u;
            if (a > 0u && a <= 64u && (a & (a - 1u)) == 0u) {
                elt_align = a;
            }
            if (elt_layout.extra_inhabitant_count > tuple_extra) {
                tuple_extra = elt_layout.extra_inhabitant_count;
            }
        } else if (elt_type && is_valid_user_ptr(elt_type)) {
            const uintptr_t k = *reinterpret_cast<const uintptr_t*>(elt_type);
            if (k == 0u) tuple_extra = (tuple_extra > 1u) ? tuple_extra : 1u;
        }
        cur_offset = (cur_offset + elt_align - 1u) & ~(elt_align - 1u);
        slots[i].type   = elt_type;
        slots[i].offset = cur_offset;
        cur_offset += elt_size;
        if (elt_align > max_align) max_align = elt_align;
    }

    const size_t total_size = cur_offset;
    const size_t total_stride =
        (total_size == 0u) ? 1u : ((total_size + max_align - 1u) & ~(max_align - 1u));
    const uint32_t align_mask = static_cast<uint32_t>((max_align - 1u) & 0xFFu);

    init_vwt(*vwt, total_size, total_stride, align_mask);
    vwt->layout.extra_inhabitant_count = tuple_extra;
    rec->value_witnesses = proposed_witnesses
                               ? static_cast<const SwiftValueWitnessTable*>(proposed_witnesses)
                               : vwt;
    rec->kind         = kMetadataKindTuple;
    rec->num_elements = num_elements;
    rec->labels       = owned_labels;

    {
        char ebuf[256]; size_t eo = 0;
        for (size_t i = 0u; i < num_elements && i < 6u; ++i) {
            int n = snprintf(ebuf + eo, sizeof(ebuf) - eo, "%s%p@%llu",
                             i ? "," : "", elements ? elements[i] : nullptr,
                             (unsigned long long)slots[i].offset);
            if (n < 0 || (size_t)n >= sizeof(ebuf) - eo) break;
            eo += (size_t)n;
        }
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "tuple meta=%p n=%zu size=%zu stride=%zu elems=%s",
                     &rec->kind, num_elements, total_size, total_stride, ebuf);
    }
    const void* addr_point = &rec->kind;
    g_tuple_meta_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    g_managed_layouts[addr_point] = {total_size, total_stride, align_mask, tuple_extra};
    return {addr_point, kMetadataStateComplete};
}

SwiftMetadataResponse rt_swift_getTupleTypeMetadata2(size_t      request,
                                                     const void* elt0,
                                                     const void* elt1,
                                                     const char* labels,
                                                     const void* proposed_witnesses) {
    const void* elts[2] = {elt0, elt1};
    const size_t flags  = 2u | (labels ? 0x10000u : 0u);
    return rt_swift_getTupleTypeMetadata(request, flags, elts, labels, proposed_witnesses);
}

SwiftMetadataResponse rt_swift_getTupleTypeMetadata3(size_t      request,
                                                     const void* elt0,
                                                     const void* elt1,
                                                     const void* elt2,
                                                     const char* labels,
                                                     const void* proposed_witnesses) {
    const void* elts[3] = {elt0, elt1, elt2};
    const size_t flags  = 3u | (labels ? 0x10000u : 0u);
    return rt_swift_getTupleTypeMetadata(request, flags, elts, labels, proposed_witnesses);
}

// swift_getFunctionTypeMetadata(flags, parameters, parameterFlags, result)
// 返回 SwiftMetadataResponse（x0 为 Metadata*，x1 为 Complete=0，同时兼容 const void* 与 MetadataResponse 调用方）
SwiftMetadataResponse rt_swift_getFunctionTypeMetadata(size_t             flags,
                                                       const void* const* parameters,
                                                       const uint32_t*    parameter_flags,
                                                       const void*        result) {
    const size_t num_params      = flags & 0xFFFFu;
    const bool   has_param_flags = (flags & (1ull << 25)) != 0u && parameter_flags != nullptr;
    if (num_params > 1024u) {
        return {nullptr, kMetadataStateComplete};
    }

    std::string cache_key;
    cache_key.reserve(24u + num_params * 12u);
    append_raw_u64(cache_key, static_cast<uint64_t>(flags));
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(result));
    for (size_t i = 0u; i < num_params; ++i) {
        const void* p = parameters ? parameters[i] : nullptr;
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(p));
        if (has_param_flags) {
            append_raw_u32(cache_key, parameter_flags[i]);
        }
    }

    std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
    auto it = g_func_meta_cache.find(cache_key);
    if (it != g_func_meta_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }

    const size_t params_bytes = num_params * sizeof(const void*);
    const size_t pflags_bytes = has_param_flags ? (num_params * sizeof(uint32_t)) : 0u;
    const size_t vwt_offset =
        (sizeof(SwiftFunctionMetadataRecord) + params_bytes + pflags_bytes + 15u) &
        ~static_cast<size_t>(15u);
    const size_t total_bytes = vwt_offset + sizeof(SwiftValueWitnessTable);

    void* mem = nullptr;
    mem = bir::low_alloc(total_bytes, kSwiftMinAlign);
    if (!mem) {
        return {nullptr, kMetadataStateComplete};
    }
    memset(mem, 0, total_bytes);

    auto* rec      = static_cast<SwiftFunctionMetadataRecord*>(mem);
    auto* param_ps = reinterpret_cast<const void**>(rec + 1);
    auto* vwt = reinterpret_cast<SwiftValueWitnessTable*>(static_cast<uint8_t*>(mem) + vwt_offset);

    for (size_t i = 0u; i < num_params; ++i) {
        param_ps[i] = parameters ? parameters[i] : nullptr;
    }
    if (has_param_flags) {
        auto* pf_dst = reinterpret_cast<uint32_t*>(param_ps + num_params);
        memcpy(pf_dst, parameter_flags, pflags_bytes);
    }

    // Swift thick function 值布局：{ fn_ptr, context_ptr } = 16 字节，8 字节对齐
    const size_t fn_size = 2u * sizeof(void*);
    init_vwt(*vwt, fn_size, fn_size, static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = vwt;
    rec->kind            = kMetadataKindFunction;
    rec->flags           = flags;
    rec->result_type     = result;

    const void* addr_point = &rec->kind;
    g_func_meta_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    g_managed_layouts[addr_point] = {
        fn_size, fn_size, static_cast<uint32_t>(alignof(void*) - 1u), 0u};
    return {addr_point, kMetadataStateComplete};
}

// swift_getExistentialTypeMetadata(classConstraint, superclassConstraint, numProtocols, protocols)
SwiftMetadataResponse rt_swift_getExistentialTypeMetadata(size_t             class_constraint,
                                                          const void*        superclass_constraint,
                                                          size_t             num_protocols,
                                                          const void* const* protocols) {
    if (num_protocols > 1024u) {
        return {nullptr, kMetadataStateComplete};
    }

    const uint32_t cc_byte      = static_cast<uint32_t>(class_constraint & 0xFFu);
    const bool     is_class_obj = (cc_byte == 0u) || (superclass_constraint != nullptr);

    std::string cache_key;
    cache_key.reserve(24u + num_protocols * 8u);
    append_raw_u32(cache_key, cc_byte);
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(superclass_constraint));
    append_raw_u64(cache_key, static_cast<uint64_t>(num_protocols));
    for (size_t i = 0u; i < num_protocols; ++i) {
        const void* p = protocols ? protocols[i] : nullptr;
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(p));
    }

    std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
    auto it = g_existential_meta_cache.find(cache_key);
    if (it != g_existential_meta_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }

    const size_t super_bytes = superclass_constraint ? sizeof(const void*) : 0u;
    const size_t proto_bytes = num_protocols * sizeof(const void*);
    const size_t vwt_offset =
        (sizeof(SwiftExistentialMetadataRecord) + super_bytes + proto_bytes + 15u) &
        ~static_cast<size_t>(15u);
    const size_t total_bytes = vwt_offset + sizeof(SwiftValueWitnessTable);

    void* mem = nullptr;
    mem = bir::low_alloc(total_bytes, kSwiftMinAlign);
    if (!mem) {
        return {nullptr, kMetadataStateComplete};
    }
    memset(mem, 0, total_bytes);

    auto* rec  = static_cast<SwiftExistentialMetadataRecord*>(mem);
    auto* tail = reinterpret_cast<const void**>(rec + 1);
    auto* vwt  = reinterpret_cast<SwiftValueWitnessTable*>(static_cast<uint8_t*>(mem) + vwt_offset);

    if (superclass_constraint) {
        *tail++ = superclass_constraint;
    }
    for (size_t i = 0u; i < num_protocols; ++i) {
        tail[i] = protocols ? protocols[i] : nullptr;
    }

    // Swift 5/6 Existential 容器尺寸：
    // - Class 约束：1 个对象指针 + N 个 witness table 指针
    // - Opaque（Any / 值类型协议）：3 个内联缓冲字 + 1 个动态 metadata 字 + N 个 witness table 指针
    const size_t word_count = (is_class_obj ? 1u : 4u) + num_protocols;
    const size_t ex_size    = word_count * sizeof(void*);
    const uint32_t align_mask = static_cast<uint32_t>(alignof(void*) - 1u);

    uint32_t ex_flags = static_cast<uint32_t>(num_protocols & 0x00FFFFFFu);
    if (!is_class_obj) ex_flags |= (1u << 31);          // ClassConstraint::Any
    if (superclass_constraint) ex_flags |= (1u << 30);  // HasSuperclassConstraint

    init_vwt(*vwt, ex_size, ex_size, align_mask);
    rec->value_witnesses = vwt;
    rec->kind            = kMetadataKindExistential;
    rec->flags           = ex_flags;
    rec->num_protocols   = static_cast<uint32_t>(num_protocols);

    const void* addr_point = &rec->kind;
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "existential meta=%p cls=%zu super=%p np=%zu size=%zu ra=%p",
                 addr_point, class_constraint, superclass_constraint, num_protocols, ex_size,
                 __builtin_return_address(0));
    g_existential_meta_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    g_managed_layouts[addr_point] = {ex_size, ex_size, align_mask, 0u};
    return {addr_point, kMetadataStateComplete};
}

// swift_getForeignTypeMetadata(request, nonUnique)
SwiftMetadataResponse rt_swift_getForeignTypeMetadata(size_t, void* non_unique) {
    if (!non_unique) {
        return {nullptr, kMetadataStateComplete};
    }

    std::lock_guard<std::mutex> lk(g_stdlib_meta_mu);
    auto it = g_foreign_meta_cache.find(non_unique);
    if (it != g_foreign_meta_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }
    g_foreign_meta_cache[non_unique] = non_unique;
    return {non_unique, kMetadataStateComplete};
}

} // namespace

void* bir_tuple_metadata_for_runtime_full(size_t num_elements, const void* const* elements) {
    SwiftMetadataResponse r = rt_swift_getTupleTypeMetadata(0u, num_elements, elements, nullptr, nullptr);
    return const_cast<void*>(r.value);
}

extern "C" void* bir_swift_empty_array_storage();

static bool bir_meta_layout_any(const void* meta, size_t& out_size, size_t& out_stride,
                                 size_t& out_align) {
    out_size = sizeof(void*); out_stride = sizeof(void*); out_align = alignof(void*);
    if (!meta) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(meta);
    if (a < 0x10000u || (a & 7u) != 0u) return false;
    const void* vwt = nullptr;
    memcpy(&vwt, static_cast<const uint8_t*>(meta) - 8u, sizeof(vwt));
    if (!vwt) return false;
    const uintptr_t v = reinterpret_cast<uintptr_t>(vwt);
    if (v < 0x10000u || (v & 7u) != 0u) return false;
    SwiftTypeLayout layout{};
    memcpy(&layout, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(layout));
    if (layout.size == 0u || layout.size > 65536u) return false;
    if (layout.stride == 0u || layout.stride > 65536u) return false;
    size_t align = static_cast<size_t>(layout.flags & 0xFFu) + 1u;
    if (align == 0u || align > 64u || (align & (align - 1u)) != 0u) align = alignof(void*);
    out_size = layout.size;
    out_stride = layout.stride;
    out_align = align;
    return true;
}

extern "C" void* rt_swift_dict_dictionary_literal(void* array_storage,
                                                  const void* key_meta,
                                                  const void* value_meta,
                                                  const void* hash_witness,
                                                  void* r4, void* r5) {
    (void)hash_witness; (void)r4; (void)r5;
    bir_diag_log(BIR_DIAG_INFO, "dlit", "literal arr=%p km=%p vm=%p ra=%p",
                 array_storage, key_meta, value_meta, __builtin_return_address(0));
    if (!array_storage) return bir_swift_empty_dictionary_storage();

    const void* elem_meta = nullptr;
    size_t tuple_stride = 0u;
    uint64_t count = 0u;
    uint64_t capacity = 0u;
    bool has_arr = swift_array_storage_lookup(array_storage, &elem_meta, &tuple_stride,
                                              &count, &capacity);
    const uint8_t* base = nullptr;
    if (has_arr) {
        if (count == 0u) return bir_swift_empty_dictionary_storage();
        base = static_cast<const uint8_t*>(swift_array_elements(array_storage));
    } else if (array_storage == bir_swift_empty_array_storage()) {
        return bir_swift_empty_dictionary_storage();
    } else {
        // 兼容 guest inline 的 Array 存储布局（count@0x10, elements@0x20）
        memcpy(&count, static_cast<const uint8_t*>(array_storage) + 0x10u, 8u);
        if (count == 0u || count > (1ull << 24)) return bir_swift_empty_dictionary_storage();
        base = static_cast<const uint8_t*>(array_storage) + 0x20u;
    }

    size_t key_size = 16u, key_stride = 16u, key_align = 8u;
    size_t val_size = 8u, val_stride = 8u, val_align = 8u;
    bir_meta_layout_any(key_meta, key_size, key_stride, key_align);
    bir_meta_layout_any(value_meta, val_size, val_stride, val_align);
    if (key_align == 0u) key_align = 8u;
    if (val_align == 0u) val_align = 8u;
    const size_t val_offset = (key_size + val_align - 1u) & ~(val_align - 1u);
    const size_t tuple_size = val_offset + val_size;
    const size_t tuple_align = (key_align > val_align) ? key_align : val_align;
    if (tuple_stride < tuple_size || tuple_stride > 65536u) {
        tuple_stride = (tuple_size + tuple_align - 1u) & ~(tuple_align - 1u);
        if (tuple_stride == 0u) tuple_stride = tuple_size;
    }
    if (key_stride == 0u || key_stride > 256u) key_stride = 16u;
    if (val_stride == 0u || val_stride > 256u) val_stride = 8u;

    uint32_t scale = 3u;
    while (scale < 20u && (((1ull << scale) * 3ull) / 4ull) < count) ++scale;
    void* storage = bir_dict_storage_create(scale, static_cast<uint32_t>(key_stride),
                                            static_cast<uint32_t>(val_stride));
    if (!storage) return bir_swift_empty_dictionary_storage();
    auto* hdr = reinterpret_cast<BirDictStorageHeader*>(storage);
    const uint64_t bucket_count = 1ull << scale;
    const uint64_t mask = bucket_count - 1u;
    auto* bits = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(storage) + 0x40u);
    auto* keys_base = static_cast<uint8_t*>(hdr->keys);
    auto* values_base = static_cast<uint8_t*>(hdr->values);

    for (uint64_t i = 0u; i < count; ++i) {
        const uint8_t* tuple = base + static_cast<size_t>(i) * tuple_stride;
        const uint8_t* kptr = tuple;
        const uint8_t* vptr = tuple + val_offset;
        uint64_t h = 0xCBF29CE484222325ull;
        for (size_t b = 0u; b < key_stride; ++b) {
            h ^= static_cast<uint64_t>(kptr[b]);
            h *= 0x100000001B3ull;
        }
        uint64_t bucket = h & mask;
        while (bits[bucket >> 6] & (1ull << (bucket & 63u))) {
            bucket = (bucket + 1u) & mask;
        }
        bits[bucket >> 6] |= (1ull << (bucket & 63u));
        memcpy(keys_base + bucket * key_stride, kptr, key_stride);
        memcpy(values_base + bucket * val_stride, vptr, val_stride);
        ++hdr->count;
    }
    return storage;
}

extern "C" int rt_swift_optional_anyobject_eq(void* a, void* b) {
    return a == b ? 1 : 0;
}
extern "C" int rt_swift_optional_anyobject_ne(void* a, void* b) {
    return a != b ? 1 : 0;
}

void* rt_contiguous_array_static_element_type(void* storage) {
    if (!storage) return nullptr;
    const void* meta = nullptr;
    memcpy(&meta, storage, sizeof(meta));
    if (meta) {
        if (bir::low_contains(meta)) {
            void* em = nullptr;
            memcpy(&em, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(em));
            if (em) return em;
        }
        if (bir_diag_is_module_address(meta)) {
            // Native Swift metadata: generic argument slot may be available at +0x50 or via prefix.
            void* em = nullptr;
            memcpy(&em, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(em));
            if (em) return em;
        }
    }
    const uint8_t* pfx = static_cast<const uint8_t*>(storage) - 32u;
    if (bir::low_contains(pfx)) {
        uint64_t magic = 0;
        memcpy(&magic, pfx, sizeof(magic));
        if (magic == kSwiftArrayPrefixMagic) {
            void* em = nullptr;
            memcpy(&em, pfx + 8u, sizeof(em));
            if (em) return em;
        }
    }
    return const_cast<void*>(meta);
}

} // namespace bir

extern "C" bir::BirSwiftString rt_swift_type_name(void* type_ptr, uint64_t qualified) {
    (void)qualified;
    char buf[64];
    const uintptr_t a = reinterpret_cast<uintptr_t>(type_ptr);
    std::snprintf(buf, sizeof(buf), "T%llx", (unsigned long long)a);
    return bir::make_heap_swift_string(buf, std::strlen(buf), true);
}

extern "C" void* rt_swift_string_utf8cstring(void* count_and_flags, void* object) {
    bir::BirSwiftString self{reinterpret_cast<uint64_t>(count_and_flags), object};
    std::string utf8;
    if (!bir::decode_swift_string(self, utf8)) utf8.clear();
    if (utf8.find("PRAGMA") != std::string::npos || utf8.find("pragma") != std::string::npos ||
        utf8.find("INSERT") != std::string::npos || utf8.find("SELECT") != std::string::npos ||
        utf8.find("CREATE") != std::string::npos || utf8.find("UPDATE") != std::string::npos ||
        utf8.find("DELETE") != std::string::npos) {
        bir_diag_log(BIR_DIAG_INFO, "u8", "utf8cstring len=%zu text=[%s]", utf8.size(), utf8.c_str());
    }
    const size_t count = utf8.size() + 1u;
    void* storage = bir::swift_array_storage_create(count, count, nullptr, 1u, 1u, nullptr);
    if (!storage) return nullptr;
    auto* elems = static_cast<uint8_t*>(bir::swift_array_elements_mut(storage));
    if (!utf8.empty()) std::memcpy(elems, utf8.data(), utf8.size());
    elems[utf8.size()] = 0u;
    return storage;
}

extern "C" int32_t rt_darwin_swift_open(const char* path, int32_t oflag, uint16_t mode) {
    using OpenFn = int (*)(const char*, int, ...);
    auto fn = reinterpret_cast<OpenFn>(bir_resolve_darwin_symbol("open"));
    if (!fn) return -1;
    return fn(path, static_cast<int>(oflag), static_cast<unsigned>(mode));
}

extern "C" int32_t rt_darwin_swift_close(int32_t fd) {
    using CloseFn = int (*)(int);
    auto fn = reinterpret_cast<CloseFn>(bir_resolve_darwin_symbol("close"));
    return fn ? fn(static_cast<int>(fd)) : -1;
}

extern "C" uint16_t darwin_const_mode_irusr() { return 0400u; }
extern "C" uint16_t darwin_const_mode_iwusr() { return 0200u; }
extern "C" uint16_t darwin_const_mode_ixusr() { return 0100u; }
extern "C" uint16_t darwin_const_mode_irwxu() { return 0700u; }
extern "C" uint16_t darwin_const_mode_irgrp() { return 0040u; }
extern "C" uint16_t darwin_const_mode_iwgrp() { return 0020u; }
extern "C" uint16_t darwin_const_mode_ixgrp() { return 0010u; }
extern "C" uint16_t darwin_const_mode_irwxg() { return 0070u; }
extern "C" uint16_t darwin_const_mode_iroth() { return 0004u; }
extern "C" uint16_t darwin_const_mode_iwoth() { return 0002u; }
extern "C" uint16_t darwin_const_mode_ixoth() { return 0001u; }
extern "C" uint16_t darwin_const_mode_irwxo() { return 0007u; }
extern "C" uint16_t darwin_const_mode_isuid() { return 04000u; }
extern "C" uint16_t darwin_const_mode_isgid() { return 02000u; }
extern "C" uint16_t darwin_const_mode_isvtx() { return 01000u; }

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_encodable_encode_thunk_noop() {
    __asm__ volatile("ret\n");
}
#else
extern "C" void rt_swift_encodable_encode_thunk_noop() {}
#endif

extern "C" void* bir_resolve_swift_stdlib_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    if (strncmp(s, "$s6Darwin", 9u) == 0) {
        if (strstr(s, "4openys5Int32VSPys4Int8VG_ADs6UInt16VtF"))
            return reinterpret_cast<void*>(rt_darwin_swift_open);
        if (strstr(s, "5closeys5Int32VSitF") || strstr(s, "5closeys5Int32VSiF"))
            return reinterpret_cast<void*>(rt_darwin_swift_close);
        if (strstr(s, "S_IRWXU")) return reinterpret_cast<void*>(darwin_const_mode_irwxu);
        if (strstr(s, "S_IRUSR")) return reinterpret_cast<void*>(darwin_const_mode_irusr);
        if (strstr(s, "S_IWUSR")) return reinterpret_cast<void*>(darwin_const_mode_iwusr);
        if (strstr(s, "S_IXUSR")) return reinterpret_cast<void*>(darwin_const_mode_ixusr);
        if (strstr(s, "S_IRWXG")) return reinterpret_cast<void*>(darwin_const_mode_irwxg);
        if (strstr(s, "S_IRGRP")) return reinterpret_cast<void*>(darwin_const_mode_irgrp);
        if (strstr(s, "S_IWGRP")) return reinterpret_cast<void*>(darwin_const_mode_iwgrp);
        if (strstr(s, "S_IXGRP")) return reinterpret_cast<void*>(darwin_const_mode_ixgrp);
        if (strstr(s, "S_IRWXO")) return reinterpret_cast<void*>(darwin_const_mode_irwxo);
        if (strstr(s, "S_IROTH")) return reinterpret_cast<void*>(darwin_const_mode_iroth);
        if (strstr(s, "S_IWOTH")) return reinterpret_cast<void*>(darwin_const_mode_iwoth);
        if (strstr(s, "S_IXOTH")) return reinterpret_cast<void*>(darwin_const_mode_ixoth);
        if (strstr(s, "S_ISUID")) return reinterpret_cast<void*>(darwin_const_mode_isuid);
        if (strstr(s, "S_ISGID")) return reinterpret_cast<void*>(darwin_const_mode_isgid);
        if (strstr(s, "S_ISVTX")) return reinterpret_cast<void*>(darwin_const_mode_isvtx);
    }
    // Swift 5/6 String 字面量构造与 Foundation NSString 双向桥接
    if (strcmp(s, "$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_init_builtin_literal);
    }
    if (strcmp(s, "$sSh15minimumCapacityShyxGSi_tcfC") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_set_init_min_capacity);
    }
    if (strcmp(s, "$sSayxSicig") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_array_subscript_get);
    }
    if (strcmp(s, "$sSa13_adoptStorage_5countSayxG_SpyxGts016_ContiguousArrayB0CyxGn_SitFZ") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_array_adopt_storage);
    }
    if (strcmp(s, "$ss28__ContiguousArrayStorageBaseC17staticElementTypeypXpvgTj") == 0 ||
        strcmp(s, "$ss28__ContiguousArrayStorageBaseC17staticElementTypeypXpvg") == 0) {
        return reinterpret_cast<void*>(&bir::rt_contiguous_array_static_element_type);
    }
    if (strcmp(s, "$ss3neeoiySbyXlSg_ABtF") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_optional_anyobject_ne);
    }
    if (strcmp(s, "$ss2eeoiySbyXlSg_ABtF") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_optional_anyobject_eq);
    }
    if (strcmp(s, "$ss9_typeName_9qualifiedSSypXp_SbtF") == 0) {
        return reinterpret_cast<void*>(&rt_swift_type_name);
    }
    if (strcmp(s, "$sSa10FoundationE19_bridgeToObjectiveCSo7NSArrayCyF") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_array_bridge_to_objc);
    }
    if (strcmp(s, "$sSh10FoundationE19_bridgeToObjectiveCSo5NSSetCyF") == 0) {
        return reinterpret_cast<void*>(&bir::rt_swift_set_bridge_to_objc);
    }
    if (strcmp(s, "$sSS11utf8CStrings15ContiguousArrayVys4Int8VGvg") == 0) {
        return reinterpret_cast<void*>(&rt_swift_string_utf8cstring);
    }
    if (strcmp(s, "$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_bridge_to_objc);
    }
    if (strcmp(s, "$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_unconditionally_bridge_from_objc);
    }
    if (strcmp(s, "$sSa10FoundationE36_unconditionallyBridgeFromObjectiveCySayxGSo7NSArrayCSgFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_array_unconditionally_bridge_from_objc);
    }
    if (strcmp(s, "$sSD17dictionaryLiteralSDyxq_Gx_q_td_tcfC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_dict_dictionary_literal);
    }
    if (strcmp(s, "$sSQ2eeoiySbx_xtFZTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_equatable_dispatch_eq);
    }
    if (strcmp(s, "$sSE6encode2toys7Encoder_p_tKFTj") == 0) {
        return reinterpret_cast<void*>(&rt_swift_encodable_encode_thunk_noop);
    }
    if (strcmp(s, "$ss27_bridgeAnythingToObjectiveCyyXlxlF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_bridge_anything_to_objc);
    }
    if (strcmp(s, "$ss018_bridgeAnyObjectToB0yypyXlSgF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_bridge_anyobject_to_any);
    }
    if (strcmp(s, "$sSD10FoundationE36_unconditionallyBridgeFromObjectiveCySDyxq_GSo12NSDictionaryCSgFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_dictionary_unconditionally_bridge_from_objc);
    }
    if (strcmp(s, "$sSS_5radix9uppercaseSSx_SiSbtcSzRzlufC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_init_radix);
    }
    if (strcmp(s, "$ss23CustomStringConvertibleP11descriptionSSvgTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_custom_string_description);
    }
    if (strcmp(s, "$ss17_NativeDictionaryV12ensureUnique02isD08capacityS2b_SitF") == 0 ||
        strcmp(s, "$ss17_NativeDictionaryV12ensureUnique02isD08capacityS2b_SitFTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_native_dict_ensure_unique);
    }
    if (strcmp(s, "$ss17_NativeDictionaryV15uncheckedRemove2at8isUniquex3key_q_5valuets10_HashTableV6BucketV_SbtF") == 0 ||
        strcmp(s, "$ss17_NativeDictionaryV15uncheckedRemove2at8isUniquex3key_q_5valuets10_HashTableV6BucketV_SbtFTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_native_dict_unchecked_remove);
    }
    if (strcmp(s, "$ss6HasherV5_seedABSi_tcfC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_init_seed);
    }
    if (strcmp(s, "$ss6HasherV9_finalizeSiyF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_finalize);
    }
    if (strcmp(s, "$ss6HasherV5_hash4seed_S2i_s6UInt64VtFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_hash_seed_helper);
    }
    if (strcmp(s, "$ss6HasherV5_hash4seed5bytes5countS2i_s6UInt64VSitFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_hash_seed_bytes_count);
    }
    if (strcmp(s, "$ss6HasherV7combine5bytesySW_tF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_combine_bytes);
    }
    if (strcmp(s, "$ss6HasherV8_combineyys5UInt8VF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_combine_byte);
    }
    if (strcmp(s, "$ss6HasherV8_combineyySuF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_combine_u64);
    }
    if (strcmp(s, "$ss6HasherV8_combineyys6UInt32VF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_combine_u32);
    }
    if (strcmp(s, "$ss6HasherV8_combineyys6UInt64VF") == 0 ||
        strcmp(s, "$ss6HasherV8_combineyys5Int64VF") == 0 ||
        strcmp(s, "$ss6HasherV8_combineyySiF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_hasher_combine_u64);
    }
    if (strcmp(s, "$ss18_CocoaArrayWrapperV8endIndexSivg") == 0) {
        return reinterpret_cast<void*>(bir::rt_cocoa_array_end_index);
    }
    if (strcmp(s, "$ss18_CocoaArrayWrapperVyyXlSicig") == 0 ||
        strcmp(s, "$ss18_CocoaArrayWrapperVyyXlSicigTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_cocoa_array_subscript);
    }
    if (strcmp(s, "$ss18_DictionaryStorageC8allocate8capacityAByxq_GSi_tFZ") == 0 ||
        strcmp(s, "$ss18_DictionaryStorageC8allocate8capacityAByxq_GSi_tFZTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_dict_storage_allocate_helper);
    }
    if (strcmp(s, "$ss11_SetStorageC8allocate8capacityAByxGSi_tFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_set_storage_allocate_helper);
    }
    if (strcmp(s, "$ss11_SetStorageC4copy8originalAByxGs05__RawaB0C_tFZ") == 0 ||
        strcmp(s, "$ss11_SetStorageC4copy8originalAByxGs05__RawaB0C_tFTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_set_storage_copy_helper);
    }
    if (strcmp(s, "$ss11_SetStorageC6resize8original8capacity4moveAByxGs05__RawaB0C_SiSbtFZ") == 0 ||
        strcmp(s, "$ss11_SetStorageC6resize8original8capacity4moveAByxGs05__RawaB0C_SiSbtFZTj") == 0) {
        return reinterpret_cast<void*>(bir::rt_set_storage_resize_helper);
    }
    if (strcmp(s, "$sSS4hash4intoys6HasherVz_tF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_hash_into_helper);
    }
    if (strcmp(s, "$ss27_stringCompareWithSmolCheck__9expectingSbs11_StringGutsV_ADs01_G16ComparisonResultOtF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_compare_with_smol_check);
    }
    if (strcmp(s, "$ss10SetAlgebraPyxqd__ncSTRd__7ElementQyd__ACRtzlufCTj") == 0 ||
        strcmp(s, "$ss10SetAlgebraPyxqd__ncSTRd__7ElementQyd__ACRtzlufCTq") == 0 ||
        strcmp(s, "$ss10SetAlgebraPyxqd__ncSTRd__7ElementQyd__ACRtzlufC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_setalgebra_init_sequence);
    }

    // Swift.print 及默认参数获取器
    if (strcmp(s, "$ss5print_9separator10terminatoryypd_S2StF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_print);
    }
    if (strcmp(s, "$ss5print_9separator10terminatoryypd_S2StFfA0_") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_print_default_separator);
    }
    if (strcmp(s, "$ss5print_9separator10terminatoryypd_S2StFfA1_") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_print_default_terminator);
    }

    // Swift Array 未初始化缓冲区分配与定型
    if (strcmp(s, "$ss27_allocateUninitializedArrayySayxG_BptBwlF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_allocate_uninitialized_array);
    }
    if (strcmp(s, "$ss27_finalizeUninitializedArrayySayxGABnlF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_finalize_uninitialized_array);
    }

    // Swift 断言失败诊断（记录日志而不崩溃）
    if (strcmp(s, "$ss17_assertionFailure__4file4line5flagss5NeverOs12StaticStringV_SSAHSus6UInt32VtF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_assertion_failure);
    }
    if (strcmp(s, "$ss17_assertionFailure__4file4line5flagss5NeverOs12StaticStringV_A2HSus6UInt32VtF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_assertion_failure_static);
    }

    // Swift 5/6 复合 Metadata 构造器
    if (strcmp(s, "swift_getTupleTypeMetadata") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeMetadata);
    }
    if (strcmp(s, "swift_getTupleTypeMetadata2") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeMetadata2);
    }
    if (strcmp(s, "swift_getTupleTypeMetadata3") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeMetadata3);
    }
    if (strcmp(s, "swift_getFunctionTypeMetadata") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata);
    }
    if (strcmp(s, "swift_getExistentialTypeMetadata") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getExistentialTypeMetadata);
    }
    if (strcmp(s, "swift_getForeignTypeMetadata") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_getForeignTypeMetadata);
    }

    return nullptr;
}
