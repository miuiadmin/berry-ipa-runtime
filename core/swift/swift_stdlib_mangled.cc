// 洁净室 Swift 5/6 标准库修饰名（mangled）符号实现与结构化 Metadata / Witness 解析：
// 覆盖 String / Array / Dictionary / Set / 数值类型高频 stdlib 操作（按 16 字节 String
// 与 SwiftArrayStorage 既有内存表示直接实现），以及 stdlib 前缀的 Nominal Type Descriptor、
// Metadata Accessor、Value Witness Table、Protocol Witness / Conformance Table 与
// Protocol Descriptor 的结构化解析缓存。
#include <sys/mman.h>
#include "bir/asm_sym.h"
#include "bir/diag.h"
#include "bir/low_alloc.h"
#include "bir/swift_array_abi.h"
#include "bir/objc.h"
#include "bir/swift_value_refcount.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace bir {
namespace {

// ============================================================================
// 第一部分：与 swift_collections_bridge.cc / swift_runtime.cc 一致的公共布局
// ============================================================================

// 16 字节 Swift HeapObject 头部（metadata 指针 + 64 位内联引用计数）
struct SwiftHeapObject {
    const void*          metadata;
    std::atomic<int64_t> refcount;
};

static_assert(sizeof(SwiftHeapObject) == 16u, "SwiftHeapObject must be 16 bytes");
static_assert(offsetof(SwiftHeapObject, metadata) == 0u, "metadata must be at offset 0");
static_assert(offsetof(SwiftHeapObject, refcount) == 8u, "refcount must be at offset 8");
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

// Swift 5/6 _StringObject.CountAndFlags 位布局
constexpr uint64_t kStringCountMask            = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t kStringFlagIsTailAllocated  = 1ull << 60;
constexpr uint64_t kStringFlagIsNativelyStored = 1ull << 61;
constexpr uint64_t kStringFlagIsNFC            = 1ull << 62;
constexpr uint64_t kStringFlagIsASCII          = 1ull << 63;

// Swift 5/6 _StringObject.object 高位标记
constexpr uint64_t kBridgeObjBitSmall    = 1ull << 61;
constexpr uint64_t kBridgeObjBitCocoa    = 1ull << 62;
constexpr uint64_t kBridgeObjBitImmortal = 1ull << 63;
constexpr uint64_t kBridgeObjPtrMask     = 0x0000FFFFFFFFFFFFull;

constexpr uint64_t kSwiftStringMagic = 0x424952535452494Eull; // "BIRSTRIN"

constexpr size_t kSwiftMinAlign        = 16u;
constexpr size_t kMaxSafeStringBytes   = 1u << 28; // 256 MiB 安全上限
constexpr size_t kMaxSafeArrayElements = 1u << 26;

// 尾分配 UTF-8 字符串存储对象（与 swift_collections_bridge.cc 严格同构）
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
// 第二部分：Metadata / Witness 静态记录结构
// ============================================================================

constexpr uintptr_t kMetadataKindClass    = 0x000u;
constexpr uintptr_t kMetadataKindStruct   = 0x200u;
constexpr uintptr_t kMetadataKindEnum     = 0x201u;
constexpr uintptr_t kMetadataKindTuple    = 0x301u;
constexpr uintptr_t kMetadataKindFunction = 0x302u;
constexpr uintptr_t kMetadataKindExistential = 0x303u;
constexpr uintptr_t kMetadataKindProtocol = 0x400u;
constexpr uint32_t kOptionalMetaMarker = 0x4249524Fu;

struct SwiftMangledMetadataResponse {
    const void* value;
    size_t      state;
};

static_assert(sizeof(SwiftMangledMetadataResponse) == 16u,
              "SwiftMangledMetadataResponse must be 16 bytes (x0, x1)");

struct SwiftMangledTypeLayout {
    size_t   size;
    size_t   stride;
    uint32_t flags; // 低 8 位为 alignmentMask
    uint32_t extra_inhabitant_count;
};

struct alignas(16) SwiftMangledVWT {
    void*    (*initialize_buffer_with_copy)(void*, void*, const void*);
    void     (*destroy)(void*, const void*);
    void*    (*initialize_with_copy)(void*, void*, const void*);
    void*    (*assign_with_copy)(void*, void*, const void*);
    void*    (*initialize_with_take)(void*, void*, const void*);
    void*    (*assign_with_take)(void*, void*, const void*);
    uint32_t (*get_enum_tag_single_payload)(const void*, uint32_t, const void*);
    void     (*store_enum_tag_single_payload)(void*, uint32_t, uint32_t, const void*);
    SwiftMangledTypeLayout layout;
    uint32_t (*get_enum_tag)(const void*, const void*);
    void     (*destructive_project_enum_data)(void*, const void*);
    void     (*destructive_inject_enum_tag)(void*, uint32_t, const void*);
};

// 与 swift_stdlib_ext.cc 的 SwiftFullMetadata 同构：address point 在 kind 字段，
// value_witnesses 位于 address point 之前 -8 字节。
struct alignas(16) SwiftMangledFullMetadata {
    const SwiftMangledVWT* value_witnesses;
    uintptr_t              kind;
    const void*            descriptor;
    const void*            generic_arg0;
    uint32_t               flags;
    uint32_t               reserved;
    uint8_t                abi_extra[0x100];
    SwiftMangledVWT        owned_vwt;
};
static_assert(offsetof(SwiftMangledFullMetadata, abi_extra) == 0x28u,
              "abi_extra must start at metadata + 0x20");

// 64 字节 Nominal Type Descriptor 记录：首个 64 位字为类型类别（struct=0x200 / enum=0x201）
struct alignas(16) SwiftMangledNominalDescriptor {
    uint64_t    kind;
    uint64_t    flags;
    const char* name;
    const void* metadata;
    const void* value_witnesses;
    uint64_t    reserved[3];
};

static_assert(sizeof(SwiftMangledNominalDescriptor) == 64u,
              "nominal type descriptor record must be 64 bytes");

// 64 字节 Protocol Witness / Conformance Table 记录
struct alignas(16) SwiftMangledWitnessRecord {
    const void* conformance;
    const void* type;
    void*       slots[6];
};

static_assert(sizeof(SwiftMangledWitnessRecord) == 64u,
              "protocol witness/conformance record must be 64 bytes");

// 64 字节 Protocol Descriptor 记录
struct alignas(16) SwiftMangledProtocolDescriptor {
    uint64_t    kind;
    uint32_t    flags;
    uint32_t    parent;
    const char* name;
    uint64_t    num_requirements;
    uint64_t    reserved[4];
};

static_assert(sizeof(SwiftMangledProtocolDescriptor) == 64u,
              "protocol descriptor record must be 64 bytes");

// ============================================================================
// 第三部分：Value Witness 安全原语与 stdlib 类型规格表
// ============================================================================

size_t mangled_vwt_size_of(const void* meta) {
    if (!meta) return sizeof(void*);
    const auto* vwt = reinterpret_cast<const SwiftMangledVWT* const*>(meta)[-1];
    return vwt ? vwt->layout.size : sizeof(void*);
}

void mangled_vwt_destroy(void* value, const void* meta) {
    if (!value || !meta) return;
    swift_refcount::release_value(value, meta);
}

static void* mangled_vwt_copy_buffer_init(void* dest, void* src, const void* meta) {
    if (!dest || !src || !meta) return dest;
    const auto* vwt = reinterpret_cast<const SwiftMangledVWT* const*>(meta)[-1];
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

void* mangled_vwt_copy_init(void* dest, void* src, const void* meta) {
    const size_t sz = mangled_vwt_size_of(meta);
    if (meta && sz == 32u && src) {
        const uintptr_t m = *reinterpret_cast<const uintptr_t*>(meta);
        if (m == 0x303u) {
            const uintptr_t slot = *(reinterpret_cast<const uintptr_t*>(src) + 3);
            uintptr_t sk = 0;
            if (slot >= 0x10000ull && (slot & 7u) == 0u) {
                sk = *reinterpret_cast<const uintptr_t*>(slot);
            }
            const bool ok = sk == 0u || sk == 0x200u || sk == 0x201u || sk == 0x202u ||
                            sk == 0x300u || sk == 0x301u || sk == 0x302u || sk == 0x303u ||
                            sk == 0x304u || sk == 0x305u || sk == 0x400u || sk == 0x401u ||
                            sk == 0x402u;
            bir_diag_log(ok ? BIR_DIAG_INFO : BIR_DIAG_WARN, "swiftmeta",
                         "Any copy ok=%d dest=%p src=%p slot=%p slotk=%llx ra=%p",
                         ok ? 1 : 0, dest, src, (void*)slot, (unsigned long long)sk,
                         __builtin_return_address(0));
        }
    }
    if (dest && src && sz > 0u) memcpy(dest, src, sz);
    if (dest && meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* mangled_vwt_copy_assign(void* dest, void* src, const void* meta) {
    if (!dest || !src || dest == src) return dest;
    const size_t sz = mangled_vwt_size_of(meta);
    if (meta) swift_refcount::release_value(dest, meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* mangled_vwt_copy_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = mangled_vwt_size_of(meta);
        if (sz > 0u && dest != src) memcpy(dest, src, sz);
    }
    return dest;
}

void* mangled_vwt_assign_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = mangled_vwt_size_of(meta);
        if (sz > 0u && dest != src) memmove(dest, src, sz);
    }
    return dest;
}

bool mangled_meta_layout(const void* meta, SwiftMangledTypeLayout& out) {
    if (!meta) return false;
    const void* vwt = nullptr;
    memcpy(&vwt, static_cast<const uint8_t*>(meta) - 8u, sizeof(vwt));
    if (!vwt) return false;
    memcpy(&out, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(out));
    return out.size > 0u && out.size <= 65536u;
}

int mangled_extra_inhabitant_index_value(const void* value, const void* meta, int depth) {
    if (!value || !meta || depth > 8) return -1;
    uintptr_t kind = 0u;
    memcpy(&kind, meta, sizeof(kind));
    SwiftMangledTypeLayout lay{};
    if (!mangled_meta_layout(meta, lay) || lay.extra_inhabitant_count == 0u) return -1;

    if (kind == kMetadataKindClass || kind == kMetadataKindFunction ||
        kind == kMetadataKindExistential ||
        (kind == kMetadataKindStruct && lay.size == sizeof(void*))) {
        uint64_t v = 0u;
        memcpy(&v, value, sizeof(v));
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
            SwiftMangledTypeLayout elay{};
            if (!mangled_meta_layout(emeta, elay)) continue;
            if (elay.extra_inhabitant_count > chosen_extra) {
                chosen_extra = elay.extra_inhabitant_count;
                chosen_meta = emeta;
                chosen_offset = eoff;
            }
        }
        if (!chosen_meta || chosen_extra == 0u || chosen_offset >= lay.size) return -1;
        return mangled_extra_inhabitant_index_value(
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
            const int inner = mangled_extra_inhabitant_index_value(value, payload, depth + 1);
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

uint32_t mangled_vwt_get_tag_sp(const void* value, uint32_t num_extra, const void* meta) {
    if (!value || !meta) return 0u;
    const int idx = mangled_extra_inhabitant_index_value(value, meta, 0);
    if (idx >= 0) return static_cast<uint32_t>(idx) + 1u;
    SwiftMangledTypeLayout lay{};
    if (!mangled_meta_layout(meta, lay)) return 0u;
    if (lay.extra_inhabitant_count == 0u && lay.size > 0u && lay.size <= 4096u) {
        return (static_cast<const uint8_t*>(value)[lay.size] != 0u) ? 1u : 0u;
    }
    (void)num_extra;
    return 0u;
}
void mangled_store_extra_index_value(void* value, const void* meta, uint32_t idx, int depth) {
    if (!value || !meta || depth > 8) return;
    uintptr_t kind = 0u;
    memcpy(&kind, meta, sizeof(kind));
    SwiftMangledTypeLayout lay{};
    if (!mangled_meta_layout(meta, lay)) return;
    if (lay.extra_inhabitant_count == 0u) {
        if (lay.size > 0u && lay.size <= 4096u) {
            const uint64_t tag = static_cast<uint64_t>(idx) + 1u;
            memcpy(static_cast<uint8_t*>(value) + lay.size, &tag,
                   (lay.size + 8u <= 8192u) ? 1u : 1u);
        }
        return;
    }
    if (kind == kMetadataKindClass || kind == kMetadataKindFunction ||
        kind == kMetadataKindExistential ||
        (kind == kMetadataKindStruct && lay.size == sizeof(void*))) {
        const uint64_t v = static_cast<uint64_t>(idx);
        memcpy(value, &v, (lay.size < sizeof(v)) ? lay.size : sizeof(v));
        if (lay.size > sizeof(v)) {
            memset(static_cast<uint8_t*>(value) + sizeof(v), 0, lay.size - sizeof(v));
        }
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
            SwiftMangledTypeLayout elay{};
            if (!mangled_meta_layout(emeta, elay)) continue;
            if (elay.extra_inhabitant_count > chosen_extra) {
                chosen_extra = elay.extra_inhabitant_count;
                chosen_meta = emeta;
                chosen_offset = eoff;
            }
        }
        if (!chosen_meta || chosen_extra == 0u || chosen_offset >= lay.size) return;
        memset(value, 0, lay.size);
        mangled_store_extra_index_value(static_cast<uint8_t*>(value) + chosen_offset,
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
            if (!payload) return;
            // Optional<T> 的第 k 个额外居民对应 T 的第 k+1 个额外居民
            mangled_store_extra_index_value(value, payload, idx + 1u, depth + 1);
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

void mangled_vwt_store_tag_sp(void* value, uint32_t tag, uint32_t num_extra, const void* meta) {
    if (!value || !meta) return;
    SwiftMangledTypeLayout lay{};
    if (!mangled_meta_layout(meta, lay)) return;
    if (tag == 0u) {
        if (lay.extra_inhabitant_count == 0u && lay.size > 0u && lay.size <= 4096u) {
            static_cast<uint8_t*>(value)[lay.size] = 0u;
        }
        return;
    }
    (void)num_extra;
    mangled_store_extra_index_value(value, meta, tag - 1u, 0);
}
uint32_t mangled_vwt_get_enum_tag(const void*, const void*) { return 0u; }
void     mangled_vwt_project_enum(void*, const void*) {}
void     mangled_vwt_inject_enum(void*, uint32_t, const void*) {}

void init_mangled_vwt(SwiftMangledVWT& vwt,
                      size_t           size,
                      size_t           stride,
                      uint32_t         align_mask) {
    vwt.initialize_buffer_with_copy   = mangled_vwt_copy_buffer_init;
    vwt.destroy                       = mangled_vwt_destroy;
    vwt.initialize_with_copy          = mangled_vwt_copy_init;
    vwt.assign_with_copy              = mangled_vwt_copy_assign;
    vwt.initialize_with_take          = mangled_vwt_copy_take;
    vwt.assign_with_take              = mangled_vwt_assign_take;
    vwt.get_enum_tag_single_payload   = mangled_vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = mangled_vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = (align_mask & 0xFFu) | (size > 24u ? 0x20000u : 0u);
    vwt.layout.extra_inhabitant_count = 0u;
    vwt.get_enum_tag                  = mangled_vwt_get_enum_tag;
    vwt.destructive_project_enum_data = mangled_vwt_project_enum;
    vwt.destructive_inject_enum_tag   = mangled_vwt_inject_enum;
}

enum class StdlibPrefix : size_t {
    String = 0,
    Array,
    Dictionary,
    Set,
    Optional,
    Int,
    Double,
    Float,
    UInt,
    Bool,
    Range,
    ClosedRange,
    Module,
    Sequence,
    Collection,
    BidirectionalCollection,
    MutableCollection,
    RandomAccessCollection,
    Count
};

constexpr size_t kStdlibPrefixCount = static_cast<size_t>(StdlibPrefix::Count);

struct StdlibTypeSpec {
    size_t      size;
    size_t      stride;
    uint32_t    align_mask;
    uintptr_t   kind;
    const char* name;
};

StdlibTypeSpec spec_for_prefix(StdlibPrefix p) {
    switch (p) {
        case StdlibPrefix::String:
            return {16u, 16u, 7u, kMetadataKindStruct, "Swift.String"};
        case StdlibPrefix::Array:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Array"};
        case StdlibPrefix::Dictionary:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Dictionary"};
        case StdlibPrefix::Set:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Set"};
        case StdlibPrefix::Optional:
            return {16u, 16u, 15u, kMetadataKindEnum, "Swift.Optional"};
        case StdlibPrefix::Int:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Int"};
        case StdlibPrefix::Double:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Double"};
        case StdlibPrefix::Float:
            return {4u, 4u, 3u, kMetadataKindStruct, "Swift.Float"};
        case StdlibPrefix::UInt:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.UInt"};
        case StdlibPrefix::Bool:
            return {1u, 1u, 0u, kMetadataKindStruct, "Swift.Bool"};
        case StdlibPrefix::Range:
            return {16u, 16u, 7u, kMetadataKindStruct, "Swift.Range"};
        case StdlibPrefix::ClosedRange:
            return {16u, 16u, 7u, kMetadataKindStruct, "Swift.ClosedRange"};
        case StdlibPrefix::Module:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift"};
        case StdlibPrefix::Sequence:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Sequence"};
        case StdlibPrefix::Collection:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.Collection"};
        case StdlibPrefix::BidirectionalCollection:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.BidirectionalCollection"};
        case StdlibPrefix::MutableCollection:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.MutableCollection"};
        case StdlibPrefix::RandomAccessCollection:
            return {8u, 8u, 7u, kMetadataKindStruct, "Swift.RandomAccessCollection"};
        case StdlibPrefix::Count:
            break;
    }
    return {8u, 8u, 7u, kMetadataKindStruct, "Swift"};
}

// 每个 stdlib 类型前缀一份稳定 Metadata 记录（含 -8 偏移的 Value Witness Table）
const void* type_metadata_for(StdlibPrefix p) {
    struct Table {
        SwiftMangledFullMetadata recs[kStdlibPrefixCount];
    };
    static Table* table = []() {
        auto* t = static_cast<Table*>(bir::low_alloc(sizeof(Table), alignof(Table)));
            if (!t) return static_cast<Table*>(nullptr);
            memset(t, 0, sizeof(Table));
        for (size_t i = 0u; i < kStdlibPrefixCount; ++i) {
            const StdlibTypeSpec sp = spec_for_prefix(static_cast<StdlibPrefix>(i));
            SwiftMangledFullMetadata& rec = t->recs[i];
            init_mangled_vwt(rec.owned_vwt, sp.size, sp.stride, sp.align_mask);
            if (static_cast<StdlibPrefix>(i) == StdlibPrefix::String ||
                static_cast<StdlibPrefix>(i) == StdlibPrefix::Array ||
                static_cast<StdlibPrefix>(i) == StdlibPrefix::Dictionary ||
                static_cast<StdlibPrefix>(i) == StdlibPrefix::Set) {
                rec.owned_vwt.layout.extra_inhabitant_count = 0x7FFFFFFFu;
            } else if (static_cast<StdlibPrefix>(i) == StdlibPrefix::Range ||
                       static_cast<StdlibPrefix>(i) == StdlibPrefix::ClosedRange) {
                rec.owned_vwt.layout.extra_inhabitant_count = 0xFFFFu;
            } else if (static_cast<StdlibPrefix>(i) == StdlibPrefix::Bool) {
                rec.owned_vwt.layout.extra_inhabitant_count = 254u;
            }
            rec.value_witnesses = &rec.owned_vwt;
            rec.kind            = sp.kind;
            rec.descriptor      = sp.name;
            rec.generic_arg0    = nullptr;
            rec.flags           = 0u;
            rec.reserved        = 0u;
            if (static_cast<StdlibPrefix>(i) == StdlibPrefix::Array) {
                rec.reserved = swift_refcount::kRefStorageMarker;
            }

        }
        for (size_t i = 0u; i < kStdlibPrefixCount; ++i) {
            const void* ap = &t->recs[i].kind;
            const void* vw = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(ap) - 8u);
            if (reinterpret_cast<uintptr_t>(ap) < 0x200002000ull) {
                bir_diag_log(BIR_DIAG_INFO, "stdlibmeta", "table=%p i=%zu addr=%p vwt=%p", t, i, ap, vw);
            }
        }
        return t;
    }();
    return &table->recs[static_cast<size_t>(p)].kind;
}

const void* vwt_for_prefix(StdlibPrefix p) {
    // address point 位于 kind 字段（偏移 8），其前一个指针字（meta[-1]）即 value_witnesses
    const void* meta = type_metadata_for(p);
    return reinterpret_cast<const void* const*>(meta)[-1];
}

// 字符串存储对象与数组存储对象自身的 metadata（HeapObject 头部）
const void* string_storage_metadata() {
    struct Holder {
        SwiftMangledFullMetadata rec;
    };
    static Holder* h = []() {
        auto* holder = static_cast<Holder*>(bir::low_alloc(sizeof(Holder), alignof(Holder)));
        if (!holder) return static_cast<Holder*>(nullptr);
        memset(holder, 0, sizeof(Holder));
        init_mangled_vwt(holder->rec.owned_vwt, sizeof(BirSwiftString), sizeof(BirSwiftString), 15u);
        holder->rec.value_witnesses = &holder->rec.owned_vwt;
        holder->rec.kind            = kMetadataKindClass;
        holder->rec.descriptor      = "Swift.__StringStorage";
        holder->rec.generic_arg0    = nullptr;
        holder->rec.flags           = 0u;
        holder->rec.reserved        = 0u;
        return holder;
    }();
    return &h->rec.kind;
}

const void* array_storage_metadata() {
    struct Holder {
        SwiftMangledFullMetadata rec;
    };
    static Holder* h = []() {
        auto* holder = static_cast<Holder*>(bir::low_alloc(sizeof(Holder), alignof(Holder)));
        if (!holder) return static_cast<Holder*>(nullptr);
        memset(holder, 0, sizeof(Holder));
        init_mangled_vwt(holder->rec.owned_vwt, sizeof(void*), sizeof(void*), sizeof(void*) - 1u);
        holder->rec.value_witnesses = &holder->rec.owned_vwt;
        holder->rec.kind            = kMetadataKindClass;
        holder->rec.descriptor      = "Swift.__ContiguousArrayStorage";
        holder->rec.generic_arg0    = nullptr;
        holder->rec.flags           = 0u;
        holder->rec.reserved        = 0u;
        return holder;
    }();
    return &h->rec.kind;
}

// ============================================================================
// 第四部分：Swift String 编解码、UTF-8 与字符计数辅助
// ============================================================================

bool is_valid_user_ptr(const void* ptr) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(ptr);
    return bits >= 0x10000u && (bits & 0x7u) == 0u &&
           (bits & 0xF000000000000000ull) == 0u;
}

bool bytes_are_ascii(const char* data, size_t len) {
    if (!data) return true;
    for (size_t i = 0u; i < len; ++i) {
        if ((static_cast<uint8_t>(data[i]) & 0x80u) != 0u) return false;
    }
    return true;
}

char* swift_string_storage_bytes(SwiftStringStorage* storage) {
    return reinterpret_cast<char*>(storage + 1);
}

const char* swift_string_storage_bytes(const SwiftStringStorage* storage) {
    return reinterpret_cast<const char*>(storage + 1);
}

bool extract_nsstring_utf8_local(const void* ns_obj, std::string& out) {
    if (!ns_obj || !is_valid_user_ptr(ns_obj)) {
        out.clear();
        return false;
    }
    const auto* hdr = static_cast<const ObjcObject*>(ns_obj);
    if (hdr->kind == 1u && (!hdr->isa || !objc_class_from_pointer(hdr->isa) || objc_class_from_pointer(hdr->isa)->name != "NSConstantString")) {
        const auto* bs = static_cast<const BirStringObj*>(ns_obj);
        out = bs->text;
        return true;
    }
    const char* cstr = nsstring_to_cstr(ns_obj);
    out = cstr ? cstr : "";
    return true;
}

// 与 swift_collections_bridge.cc decode_swift_string 完全一致的解码逻辑
bool decode_swift_string_local(BirSwiftString s, std::string& out) {
    const uintptr_t obj_bits = reinterpret_cast<uintptr_t>(s.object);

    // 1. Swift 5/6 小字符串内联编码（<= 15 字节）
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

    // 1.5 不可变大字符串字面量（isImmortal 位 + 低 48 位对象指针，UTF-8 字节在 +0x20）
    if ((obj_bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall | kBridgeObjBitCocoa)) ==
        kBridgeObjBitImmortal) {
        const uint8_t* base = reinterpret_cast<const uint8_t*>(obj_bits & kBridgeObjPtrMask);
        const size_t count = static_cast<size_t>(s.countAndFlags & kStringCountMask);
        if (base && count <= kMaxSafeStringBytes) {
            if (count == 0u) { out.clear(); return true; }
            const char* ptr = reinterpret_cast<const char*>(base + 32u);
            out.assign(ptr, count);
            return true;
        }
        out.clear();
        return false;
    }

    // 2. 桥接 Objective-C NSString
    if ((obj_bits & (kBridgeObjBitCocoa | kBridgeObjBitSmall)) == kBridgeObjBitCocoa) {
        const void* ns_ptr = reinterpret_cast<const void*>(obj_bits & kBridgeObjPtrMask);
        return extract_nsstring_utf8_local(ns_ptr, out);
    }

    // 3. 空对象
    if (!s.object) {
        out.clear();
        return (s.countAndFlags & kStringCountMask) == 0u;
    }

    // 4. 本运行时堆分配的 SwiftStringStorage 或兼容 BirStringObj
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
            return extract_nsstring_utf8_local(s.object, out);
        }
    }

    out.clear();
    return false;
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
    storage->header.metadata = string_storage_metadata();
    storage->header.refcount.store(1, std::memory_order_relaxed);
    storage->magic      = kSwiftStringMagic;
    storage->byte_count = static_cast<uint64_t>(byte_len);
    storage->capacity   = static_cast<uint64_t>(byte_len);
    storage->flags      = is_ascii ? 1u : 0u;
    storage->reserved   = 0u;

    char* dst = swift_string_storage_bytes(storage);
    if (byte_len > 0u && utf8) memcpy(dst, utf8, byte_len);
    dst[byte_len] = '\0';

    uint64_t count_and_flags = (static_cast<uint64_t>(byte_len) & kStringCountMask) |
                               kStringFlagIsNativelyStored | kStringFlagIsTailAllocated;
    if (is_ascii) {
        count_and_flags |= (kStringFlagIsASCII | kStringFlagIsNFC);
    }
    return {count_and_flags, storage};
}

BirSwiftString make_heap_from_std_string(const std::string& text) {
    const bool ascii = bytes_are_ascii(text.data(), text.size());
    return make_heap_swift_string(text.data(), text.size(), ascii);
}

// UTF-8 标量遍历：返回 0 表示字节非法（按单字节 U+FFFD 处理）
size_t utf8_next_scalar(const std::string& s, size_t pos, uint32_t& cp) {
    const auto byte_at = [&s](size_t i) -> uint8_t {
        return static_cast<uint8_t>(s[i]);
    };
    const uint8_t b0 = byte_at(pos);
    if (b0 < 0x80u) {
        cp = b0;
        return 1u;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1u < s.size()) {
        const uint8_t b1 = byte_at(pos + 1u);
        if ((b1 & 0xC0u) == 0x80u) {
            const uint32_t v = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) |
                               static_cast<uint32_t>(b1 & 0x3Fu);
            if (v >= 0x80u) {
                cp = v;
                return 2u;
            }
        }
    }
    if ((b0 & 0xF0u) == 0xE0u && pos + 2u < s.size()) {
        const uint8_t b1 = byte_at(pos + 1u);
        const uint8_t b2 = byte_at(pos + 2u);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            const uint32_t v = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                               (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                               static_cast<uint32_t>(b2 & 0x3Fu);
            if (v >= 0x800u) {
                cp = v;
                return 3u;
            }
        }
    }
    if ((b0 & 0xF8u) == 0xF0u && pos + 3u < s.size()) {
        const uint8_t b1 = byte_at(pos + 1u);
        const uint8_t b2 = byte_at(pos + 2u);
        const uint8_t b3 = byte_at(pos + 3u);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            const uint32_t v = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                               (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                               (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                               static_cast<uint32_t>(b3 & 0x3Fu);
            if (v >= 0x10000u && v <= 0x10FFFFu) {
                cp = v;
                return 4u;
            }
        }
    }
    cp = 0xFFFDu;
    return 1u;
}

void utf8_append_scalar(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

uint32_t lowercase_scalar(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 0x20u;
    if (cp >= 0xC0u && cp <= 0xDEu && cp != 0xD7u) return cp + 0x20u;
    if (cp >= 0x391u && cp <= 0x3A9u && cp != 0x3A2u) return cp + 0x20u;
    if (cp >= 0x400u && cp <= 0x40Fu) return cp + 0x50u;
    if (cp >= 0x410u && cp <= 0x42Fu) return cp + 0x20u;
    return cp;
}

uint32_t uppercase_scalar(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 0x20u;
    if (cp >= 0xE0u && cp <= 0xFEu && cp != 0xF7u) return cp - 0x20u;
    if (cp >= 0x3B1u && cp <= 0x3C9u) return (cp == 0x3C2u) ? 0x3A3u : (cp - 0x20u);
    if (cp >= 0x430u && cp <= 0x44Fu) return cp - 0x20u;
    if (cp >= 0x450u && cp <= 0x45Fu) return cp - 0x50u;
    return cp;
}

bool is_grapheme_extend(uint32_t cp) {
    if (cp == 0x200Du) return true; // ZWJ
    if (cp >= 0x0300u && cp <= 0x036Fu) return true;
    if (cp >= 0x0483u && cp <= 0x0489u) return true;
    if (cp >= 0x0591u && cp <= 0x05BDu) return true;
    if (cp >= 0x0610u && cp <= 0x061Au) return true;
    if (cp >= 0x064Bu && cp <= 0x065Fu) return true;
    if (cp == 0x0670u) return true;
    if (cp >= 0x1AB0u && cp <= 0x1AFFu) return true;
    if (cp >= 0x1DC0u && cp <= 0x1DFFu) return true;
    if (cp >= 0x20D0u && cp <= 0x20FFu) return true;
    if (cp >= 0xFE00u && cp <= 0xFE0Fu) return true; // variation selectors
    if (cp >= 0xFE20u && cp <= 0xFE2Fu) return true;
    if (cp >= 0x1F3FBu && cp <= 0x1F3FFu) return true; // emoji skin tones
    if (cp >= 0xE0020u && cp <= 0xE007Fu) return true; // emoji tags
    if (cp >= 0xE0100u && cp <= 0xE01EFu) return true;
    return false;
}

bool is_regional_indicator(uint32_t cp) {
    return cp >= 0x1F1E6u && cp <= 0x1F1FFu;
}

// Swift String.count（Character 数量，简化 UAX #29 字素簇聚类）
size_t swift_character_count(const std::string& s) {
    size_t count = 0u;
    bool prev_zwj = false;
    bool prev_ri  = false;
    bool prev_cr  = false;
    size_t pos    = 0u;
    while (pos < s.size()) {
        uint32_t cp   = 0u;
        const size_t n = utf8_next_scalar(s, pos, cp);
        pos += (n == 0u) ? 1u : n;

        if (prev_zwj) {
            prev_zwj = false;
            prev_ri  = false;
            prev_cr  = false;
            continue; // 与 ZWJ 前的基字符合成同一字素簇
        }
        if (cp == 0x200Du) {
            prev_zwj = true;
            prev_ri  = false;
            prev_cr  = false;
            continue;
        }
        if (cp == '\n' && prev_cr) {
            prev_cr = false;
            continue; // CRLF 属于同一字素簇
        }
        if (is_regional_indicator(cp)) {
            if (prev_ri) {
                prev_ri = false;
                prev_cr = false;
                continue; // 区域指示符成对组成同一字素簇
            }
            prev_ri = true;
            prev_cr = false;
            ++count;
            continue;
        }
        prev_ri = false;
        if (is_grapheme_extend(cp) && count > 0u) {
            prev_cr = false;
            continue;
        }
        ++count;
        prev_cr = (cp == '\r');
    }
    return count;
}

std::string transform_case_utf8(const std::string& in, bool upper) {
    std::string out;
    out.reserve(in.size());
    size_t pos = 0u;
    while (pos < in.size()) {
        uint32_t cp   = 0u;
        const size_t n = utf8_next_scalar(in, pos, cp);
        if (n == 0u) {
            pos += 1u;
            continue;
        }
        pos += n;
        const uint32_t mapped = upper ? uppercase_scalar(cp) : lowercase_scalar(cp);
        utf8_append_scalar(out, mapped);
    }
    return out;
}

// Swift Double/Float.description 的接近最短往返格式化
std::string format_swift_floating(double value, bool single_precision) {
    if (isnan(value)) return "nan";
    if (isinf(value)) return signbit(value) ? "-inf" : "inf";
    if (value == 0.0) return signbit(value) ? "-0.0" : "0.0";

    char buf[64]{};
    const double absv = fabs(value);
    if (absv < 1e16 && trunc(value) == value) {
        snprintf(buf, sizeof(buf), "%.0f", value);
        std::string out(buf);
        out += ".0";
        return out;
    }

    std::string chosen;
    const int max_precision = single_precision ? 9 : 17;
    for (int p = 1; p <= max_precision; ++p) {
        snprintf(buf, sizeof(buf), "%.*g", p, value);
        if (single_precision) {
            const float parsed = strtof(buf, nullptr);
            const float orig   = static_cast<float>(value);
            uint32_t a_bits = 0u;
            uint32_t b_bits = 0u;
            memcpy(&a_bits, &parsed, sizeof(a_bits));
            memcpy(&b_bits, &orig, sizeof(b_bits));
            if (a_bits == b_bits) {
                chosen.assign(buf);
                break;
            }
        } else {
            const double parsed = strtod(buf, nullptr);
            uint64_t a_bits = 0u;
            uint64_t b_bits = 0u;
            memcpy(&a_bits, &parsed, sizeof(a_bits));
            memcpy(&b_bits, &value, sizeof(b_bits));
            if (a_bits == b_bits) {
                chosen.assign(buf);
                break;
            }
        }
    }
    if (chosen.empty()) {
        snprintf(buf, sizeof(buf), "%.*g", max_precision, value);
        chosen.assign(buf);
    }

    const bool has_dot_or_exp =
        chosen.find('.') != std::string::npos ||
        chosen.find('e') != std::string::npos ||
        chosen.find('E') != std::string::npos;
    if (!has_dot_or_exp) chosen += ".0";
    return chosen;
}

// ============================================================================
// 第五部分：高频 Stdlib 具体实现（按既有内存布局）
// ============================================================================

// ---- Swift.String ----

int64_t mangled_string_count(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) return 0;
    return static_cast<int64_t>(swift_character_count(decoded));
}

bool mangled_string_is_empty(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) {
        return !self.object && (self.countAndFlags & kStringCountMask) == 0u;
    }
    return decoded.empty();
}

// mutating String.append(_ other: String)：self 为指向 16 字节槽的 inout 指针
void mangled_string_append(BirSwiftString* self, BirSwiftString other) {
    if (!self) return;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(self);
    if (addr < 0x10000u || (addr & 0x7u) != 0u) return;

    std::string lhs;
    std::string rhs;
    const bool ok_l = decode_swift_string_local(*self, lhs);
    const bool ok_r = decode_swift_string_local(other, rhs);
    if (lhs.find("PRAGMA") != std::string::npos || rhs.find("page") != std::string::npos) {
        bir_diag_log(BIR_DIAG_INFO, "app", "append ok_l=%d lhs=[%s] ok_r=%d rhs=[%s] self=%p other_words=%llx,%llx",
                     ok_l ? 1 : 0, lhs.c_str(), ok_r ? 1 : 0, rhs.c_str(),
                     (void*)self,
                     (unsigned long long)other.countAndFlags,
                     (unsigned long long)(uintptr_t)other.object);
    }
    if (!ok_l) return;
    if (!ok_r) return;
    lhs += rhs;
    const BirSwiftString combined = make_heap_from_std_string(lhs);
    if (combined.object) {
        // 旧存储可能被其他 String 值共享（COW），此处不递减引用计数以保证安全
        *self = combined;
    }
}

extern "C" void bir_string_append_impl(BirSwiftString* self, BirSwiftString other) {
    mangled_string_append(self, other);
}

// Swift.String.init(format:arguments:)（Foundation 扩展）
BirSwiftString rt_swift_string_interp_init(int64_t literal_capacity, int64_t interpolation_count) {
    (void)literal_capacity; (void)interpolation_count;
    return BirSwiftString{0u, reinterpret_cast<void*>(0xE000000000000000ull)};
}

// String.init(stringInterpolation: DefaultStringInterpolation)
// DefaultStringInterpolation 内部只有 _storage: String，make() 直接返回该 String。
BirSwiftString rt_swift_string_init_interpolation(BirSwiftString storage) {
    return storage;
}

BirSwiftString rt_swift_string_describing_generic(const void* value_ptr, const void* metadata) {
    const uint64_t v0 = value_ptr ? *reinterpret_cast<const uint64_t*>(value_ptr) : 0u;
    uint64_t v1 = 0u;
    if (value_ptr) memcpy(&v1, static_cast<const uint8_t*>(value_ptr) + 8u, 1u);
    bir_diag_log(BIR_DIAG_INFO, "desc",
                 "String(describing:) meta=%p v0=%llx b8=%llx",
                 metadata, (unsigned long long)v0, (unsigned long long)v1);
    const std::string fallback = "0x" + std::to_string(v0);
    return make_heap_from_std_string(fallback);
}

extern "C" void bir_interp_append_generic() {}

void rt_double_write_text_output(void* out_slot, const void*, const void*, double value) {
    if (!out_slot) return;
    auto* self = static_cast<BirSwiftString*>(out_slot);
    std::string lhs;
    if (!decode_swift_string_local(*self, lhs)) lhs.clear();
    char buf[64];
    const int n = snprintf(buf, sizeof(buf), "%.15g", value);
    if (n > 0) lhs.append(buf, static_cast<size_t>(n));
    const BirSwiftString combined = make_heap_from_std_string(lhs);
    if (combined.object) *self = combined;
}

BirSwiftString rt_swift_string_init_copy_generic(const BirSwiftString* src, void*, void*, void*) {
    if (!src) return BirSwiftString{0u, nullptr};
    if ((reinterpret_cast<uint64_t>(src->object) >> 56) != 0u) {
        bir_diag_log(BIR_DIAG_INFO, "copyg", "src=%p w0=%llx w1=%llx",
                     (const void*)src,
                     (unsigned long long)src->countAndFlags,
                     (unsigned long long)(uintptr_t)src->object);
    }
    return *src;
}

extern "C" const uint8_t* bir_ds_bytes_for_storage(const void* storage, size_t* out_len);

BirSwiftString rt_swift_string_init_data_encoding(uint64_t data_w0, uint64_t data_w1,
                                                  const void* encoding_ptr) {
    (void)encoding_ptr;
    std::string bytes;
    const uint64_t top = data_w1 & 0xF000000000000000ull;
    if (top == 0x4000000000000000ull) {
        const void* storage = reinterpret_cast<const void*>(data_w1 & 0x0000FFFFFFFFFFFFull);
        size_t len = 0u;
        const uint8_t* p = bir_ds_bytes_for_storage(storage, &len);
        if (p && len) bytes.assign(reinterpret_cast<const char*>(p), len);
        else if (len) bytes.assign(len, '\0');
    } else if (data_w1 == 0xC000000000000000ull && data_w0 == 0u) {
        bytes.clear();
    } else if (data_w0 != 0u || (data_w1 & 0x0000FFFFFFFFFFFFull) != 0u) {
        const size_t len = static_cast<size_t>((data_w1 >> 48) & 0xFFFFu);
        bytes.resize(len);
        const size_t n0 = len < 8u ? len : 8u;
        if (n0) memcpy(&bytes[0], &data_w0, n0);
        if (len > 8u) {
            const size_t n1 = (len - 8u) < 6u ? (len - 8u) : 6u;
            memcpy(&bytes[8], &data_w1, n1);
        }
    } else {
        return BirSwiftString{0u, nullptr}; // Optional.none
    }
    return make_heap_from_std_string(bytes);
}

BirSwiftString rt_swift_string_init_format_arguments(BirSwiftString format, void* arguments) {
    (void)arguments;
    std::string decoded;
    if (!decode_swift_string_local(format, decoded)) return format;
    return make_heap_from_std_string(decoded);
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_string_append_swift_abi() {
    __asm__ volatile(
        "mov x2, x1\n"
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_ASM_SYM("bir_string_append_impl") "\n");
}
#else
extern "C" void bir_string_append_swift_abi(BirSwiftString* self, BirSwiftString other) {
    mangled_string_append(self, other);
}
#endif

BirSwiftString mangled_string_lowercased(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) return make_heap_swift_string("", 0u, true);
    return make_heap_from_std_string(transform_case_utf8(decoded, false));
}

BirSwiftString mangled_string_uppercased(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) return make_heap_swift_string("", 0u, true);
    return make_heap_from_std_string(transform_case_utf8(decoded, true));
}

bool mangled_string_has_prefix(BirSwiftString self, BirSwiftString prefix) {
    std::string a;
    std::string b;
    if (!decode_swift_string_local(self, a)) return false;
    if (!decode_swift_string_local(prefix, b)) return false;
    if (b.size() > a.size()) return false;
    return a.compare(0u, b.size(), b) == 0;
}

bool mangled_string_has_suffix(BirSwiftString self, BirSwiftString suffix) {
    std::string a;
    std::string b;
    if (!decode_swift_string_local(self, a)) return false;
    if (!decode_swift_string_local(suffix, b)) return false;
    if (b.size() > a.size()) return false;
    return a.compare(a.size() - b.size(), b.size(), b) == 0;
}

// Swift String 方法 ABI：显式参数在 x0/x1，self 在 x2/x3（16 字节结构）
bool mangled_string_has_prefix_swift_abi(BirSwiftString prefix, BirSwiftString self) {
    return mangled_string_has_prefix(self, prefix);
}
bool mangled_string_has_suffix_swift_abi(BirSwiftString suffix, BirSwiftString self) {
    return mangled_string_has_suffix(self, suffix);
}

BirSwiftString mangled_string_description(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) return make_heap_swift_string("", 0u, true);
    return make_heap_from_std_string(decoded);
}

// ---- Swift.Array ----

struct ArrayStorageView {
    const void* element_type = nullptr;
    size_t stride = 0u;
    uint64_t count = 0u;
    uint64_t capacity = 0u;
};

bool lookup_array_storage(const void* ptr, ArrayStorageView& out) {
    if (swift_array_storage_lookup(ptr, &out.element_type, &out.stride, &out.count, &out.capacity)) {
        if (out.count > kMaxSafeArrayElements || out.capacity > kMaxSafeArrayElements) return false;
        if (out.stride == 0u || out.stride > 4096u) out.stride = sizeof(uint64_t);
        return true;
    }
    // guest inline `_adoptStorage` / Swift stdlib 分配的原生 Array 存储：
    // metadata@0, refcount@8, count@0x10, capacity@0x18, elements@0x20
    if (!ptr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
    if (a < 0x10000u || (a & 7u) != 0u) return false;
    const void* meta = nullptr;
    memcpy(&meta, ptr, sizeof(meta));
    const uintptr_t m = reinterpret_cast<uintptr_t>(meta);
    if (m < 0x10000u || (m & 7u) != 0u) return false;
    uint64_t count = 0u, capacity = 0u;
    memcpy(&count, static_cast<const uint8_t*>(ptr) + 0x10u, sizeof(count));
    memcpy(&capacity, static_cast<const uint8_t*>(ptr) + 0x18u, sizeof(capacity));
    if (count > kMaxSafeArrayElements || capacity > kMaxSafeArrayElements) return false;
    // 排除明显不是 Array 的随机低内存对象（count>capacity 或容量全 0 但有 count）
    if (capacity == 0u && count != 0u) return false;
    if (count > capacity + 1u) return false;
    out.count = count;
    out.capacity = capacity;
    out.element_type = nullptr;
    out.stride = sizeof(uint64_t);
    if (bir::low_contains(meta) || (m >> 40) != 0u) {
        const void* vwt = nullptr;
        memcpy(&vwt, static_cast<const uint8_t*>(meta) - 8u, sizeof(vwt));
        const uintptr_t v = reinterpret_cast<uintptr_t>(vwt);
        if (v >= 0x10000u && (v & 7u) == 0u) {
            uint64_t stride = 0u;
            memcpy(&stride, static_cast<const uint8_t*>(vwt) + 0x48u, sizeof(stride));
            if (stride >= 1u && stride <= 4096u) out.stride = static_cast<size_t>(stride);
            const void* elem = nullptr;
            memcpy(&elem, static_cast<const uint8_t*>(meta) + 0x50u, sizeof(elem));
            out.element_type = elem;
        }
    }
    return true;
}

int64_t mangled_array_count(const void* self) {
    ArrayStorageView v;
    if (!lookup_array_storage(self, v)) return 0;
    return static_cast<int64_t>(v.count);
}

bool mangled_array_is_empty(const void* self) {
    return mangled_array_count(self) == 0;
}

} // namespace
extern "C" void* bir_swift_empty_array_storage();
namespace {

void* mangled_array_init_empty() {
    return bir_swift_empty_array_storage();
}

int64_t mangled_minimum_merge_run_length(int64_t count) {
    int64_t n = (count > 0) ? count : 0;
    int64_t r = 0;
    while (n >= 64) {
        r |= (n & 1);
        n >>= 1;
    }
    return n + r;
}

int64_t mangled_array_start_index(const void*) { return 0; }

int64_t mangled_array_end_index(const void* self) { return mangled_array_count(self); }

void mangled_array_form_index_after(int64_t* index, const void*, const void*) {
    if (!index) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(index);
    if (a < 0x10000u || (a & 0x7u) != 0u) return;
    (*index) += 1;
}

uint64_t array_storage_refcount_word(const void* storage) {
    if (!storage) return 0u;
    uint64_t rc = 0u;
    memcpy(&rc, static_cast<const uint8_t*>(storage) + 8u, sizeof(rc));
    return rc;
}

void array_storage_release_one(const void* storage) {
    if (!storage) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(storage);
    if ((a & 7u) != 0u || !bir::low_contains(storage)) return;
    auto* rc = reinterpret_cast<std::atomic<int64_t>*>(
        static_cast<uint8_t*>(const_cast<void*>(storage)) + 8u);
    const int64_t old = rc->fetch_sub(1, std::memory_order_acq_rel);
    if (old <= 1) {
        // 与 rt_swift_release 一致：低地址存储释放目前为 no-op。
        bir::low_free(const_cast<void*>(storage));
    }
}

size_t element_align_from_meta(const void* elem_meta, size_t fallback) {
    if (elem_meta && (reinterpret_cast<uintptr_t>(elem_meta) & 7u) == 0u) {
        const void* vwt = reinterpret_cast<const void* const*>(elem_meta)[-1];
        if (vwt && (reinterpret_cast<uintptr_t>(vwt) & 7u) == 0u) {
            uint32_t flags = 0u;
            memcpy(&flags, static_cast<const uint8_t*>(vwt) + 0x50u, sizeof(flags));
            size_t align = static_cast<size_t>(flags & 0xFFu) + 1u;
            if (align > 0u && align <= 64u && (align & (align - 1u)) == 0u) return align;
        }
    }
    return fallback;
}

extern "C" void bir_array_remove_at_impl(void* self_slot, int64_t index, const void* meta, void* out) {
    (void)meta;
    if (!self_slot || index < 0) return;
    const uintptr_t slot_bits = reinterpret_cast<uintptr_t>(self_slot);
    if (slot_bits < 0x10000u || (slot_bits & 0x7u) != 0u) return;
    void* storage = *static_cast<void**>(self_slot);
    ArrayStorageView v;
    if (!lookup_array_storage(storage, v)) return;
    const size_t stride = (v.stride > 0u && v.stride <= 4096u) ? v.stride : sizeof(uint64_t);
    size_t elem_size = stride;
    if (v.element_type && (reinterpret_cast<uintptr_t>(v.element_type) & 7u) == 0u) {
        const void* vwt = reinterpret_cast<const void* const*>(v.element_type)[-1];
        if (vwt && (reinterpret_cast<uintptr_t>(vwt) & 7u) == 0u) {
            uint64_t sz = 0u;
            memcpy(&sz, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(sz));
            if (sz > 0u && sz <= stride) elem_size = static_cast<size_t>(sz);
        }
    }
    const size_t count = static_cast<size_t>(v.count);
    if (static_cast<size_t>(index) >= count) return;
    const uint64_t rc = array_storage_refcount_word(storage);
    bir_diag_log(BIR_DIAG_INFO, "arr",
                 "remove slot=%p storage=%p count=%zu stride=%zu size=%zu index=%lld elem=%p ref=%llu",
                 self_slot, storage, count, stride, elem_size, (long long)index, v.element_type,
                 (unsigned long long)rc);
    auto* base = static_cast<uint8_t*>(const_cast<void*>(swift_array_elements(storage)));
    if (!base) return;
    if (out) memcpy(out, base + static_cast<size_t>(index) * stride, elem_size);
    if (rc != 1u) {
        // 共享存储：遵循 Swift Array COW，克隆新存储后再移除，避免污染 copyItems() 快照。
        const size_t align = element_align_from_meta(v.element_type, kSwiftMinAlign);
        const uint64_t new_count = static_cast<uint64_t>(count - 1u);
        void* fresh = swift_array_storage_create(new_count, new_count, v.element_type,
                                                 stride, align, array_storage_metadata());
        if (fresh) {
            uint8_t* nb = static_cast<uint8_t*>(swift_array_elements_mut(fresh));
            if (nb) {
                if (index > 0) {
                    memcpy(nb, base, static_cast<size_t>(index) * stride);
                }
                if (static_cast<size_t>(index) + 1u < count) {
                    memcpy(nb + static_cast<size_t>(index) * stride,
                           base + static_cast<size_t>(index + 1) * stride,
                           (count - static_cast<size_t>(index) - 1u) * stride);
                }
                *static_cast<void**>(self_slot) = fresh;
                array_storage_release_one(storage);
                return;
            }
        }
    }
    if (static_cast<size_t>(index) + 1u < count) {
        memmove(base + static_cast<size_t>(index) * stride,
                base + static_cast<size_t>(index + 1) * stride,
                (count - static_cast<size_t>(index) - 1u) * stride);
    }
    memset(base + (count - 1u) * stride, 0, elem_size);
    swift_array_storage_set_count(storage, static_cast<uint64_t>(count - 1u));
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_array_remove_at_swift_abi() {
    __asm__ volatile(
        "mov x3, x8\n"
        "mov x2, x1\n"
        "mov x1, x0\n"
        "mov x0, x20\n"
        "b " BIR_ASM_SYM("bir_array_remove_at_impl") "\n");
}
#else
extern "C" void bir_array_remove_at_swift_abi(void* self_slot, int64_t index,
                                              const void* meta, void* out) {
    bir_array_remove_at_impl(self_slot, index, meta, out);
}
#endif

// Array.append(_ newElement: Element)（安全受限实现）：仅在自有数组存储且元素步长恰为 8 字节时写入。
void mangled_array_append(void** self_slot, uint64_t element_word) {
    if (!self_slot) return;
    const uintptr_t slot_bits = reinterpret_cast<uintptr_t>(self_slot);
    if (slot_bits < 0x10000u || (slot_bits & 0x7u) != 0u) return;

    const void* storage = *self_slot;
    ArrayStorageView v;
    if (!lookup_array_storage(storage, v) || v.stride != 8u) return;
    const size_t count = static_cast<size_t>(v.count);
    const uint64_t rc = array_storage_refcount_word(storage);
    size_t capacity = (v.capacity <= kMaxSafeArrayElements) ? static_cast<size_t>(v.capacity) : count;
    const uint8_t* base = static_cast<const uint8_t*>(swift_array_elements(storage));
    if (count < capacity && rc == 1u) {
        auto* slot = reinterpret_cast<uint64_t*>(const_cast<uint8_t*>(base) + count * sizeof(uint64_t));
        *slot = element_word;
        swift_array_storage_set_count(const_cast<void*>(storage), static_cast<uint64_t>(count + 1u));
        return;
    }
    if (count < capacity) {
        const size_t align = element_align_from_meta(v.element_type, kSwiftMinAlign);
        const size_t new_capacity = (capacity == 0u) ? 4u : capacity;
        void* new_storage = swift_array_storage_create(count + 1u, new_capacity, v.element_type,
                                                       8u, align, array_storage_metadata());
        if (!new_storage) return;
        uint8_t* new_base = static_cast<uint8_t*>(swift_array_elements_mut(new_storage));
        if (count > 0u) memcpy(new_base, base, count * sizeof(uint64_t));
        reinterpret_cast<uint64_t*>(new_base)[count] = element_word;
        *self_slot = new_storage;
        array_storage_release_one(storage);
        return;
    }
    if (capacity > kMaxSafeArrayElements / 2u) {
        if (capacity >= kMaxSafeArrayElements) return;
        capacity = count;
    }
    const size_t new_capacity =
        (capacity == 0u) ? 4u : ((capacity * 2u > count) ? capacity * 2u : count + 1u);
    if (new_capacity <= count || new_capacity > kMaxSafeArrayElements) return;
    if (new_capacity > (kMaxSafeStringBytes / sizeof(uint64_t))) return;
    void* new_storage = swift_array_storage_create(count + 1u, new_capacity, v.element_type,
                                                   8u, kSwiftMinAlign, array_storage_metadata());
    if (!new_storage) return;
    uint8_t* new_base = static_cast<uint8_t*>(swift_array_elements_mut(new_storage));
    if (count > 0u) memcpy(new_base, base, count * sizeof(uint64_t));
    reinterpret_cast<uint64_t*>(new_base)[count] = element_word;
    *self_slot = new_storage;
    array_storage_release_one(storage);
}

extern "C" void* bir_swift_empty_array_storage();

// ---- 通用 Array.append(__owned A)：Swift 方法 ABI（x20=self inout 槽，x0=元素地址，x1=Array<Element> metadata）----
bool valid_type_meta_ptr(const void* p) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(p);
    return bits >= 0x10000u && (bits & 0x7u) == 0u && (bits & 0xF000000000000000ull) == 0u;
}

bool element_layout_from_meta(const void* meta, size_t& out_size, size_t& out_stride,
                              uint32_t& out_align_mask) {
    out_size = 8u; out_stride = 8u; out_align_mask = 7u;
    if (!valid_type_meta_ptr(meta)) return false;
    const void* const* m = static_cast<const void* const*>(meta);
    const void* vwt = m[-1];
    if (!valid_type_meta_ptr(vwt)) return false;
    const auto* layout = reinterpret_cast<const SwiftMangledTypeLayout*>(
        static_cast<const uint8_t*>(vwt) + 0x40u);
    size_t sz = layout->size;
    size_t st = layout->stride;
    if (st == 0u || st > 65536u || sz > 65536u) return false;
    if (sz == 0u) sz = 1u;
    if (st < sz) st = sz;
    out_size = sz;
    out_stride = st;
    uint32_t am = layout->flags & 0xFFu;
    if (am > 63u) am = 7u;
    out_align_mask = am;
    return true;
}

const void* array_element_meta(const void* array_meta) {
    if (!valid_type_meta_ptr(array_meta)) return nullptr;
    const uint8_t* m = static_cast<const uint8_t*>(array_meta);
    const void* elem = nullptr;
    memcpy(&elem, m + 0x10, sizeof(elem)); // generic_arg0（meta+0x10）
    if (!valid_type_meta_ptr(elem)) memcpy(&elem, m + 0x50, sizeof(elem)); // abi_extra+0x30
    return valid_type_meta_ptr(elem) ? elem : nullptr;
}

void mangled_array_append_owned_impl(void* self_slot, const void* element_ptr, const void* array_meta) {
    if (!self_slot || !element_ptr) return;
    uintptr_t slot_bits = reinterpret_cast<uintptr_t>(self_slot);
    if (slot_bits < 0x10000u || (slot_bits & 0x7u) != 0u) return;
    if (!valid_type_meta_ptr(element_ptr)) return;

    const void* storage_ptr = *static_cast<const void* const*>(self_slot);
    ArrayStorageView v;
    const bool has_storage = lookup_array_storage(storage_ptr, v);
    const bool empty_singleton = (storage_ptr == bir_swift_empty_array_storage());
    if (!has_storage && !empty_singleton && storage_ptr != nullptr) return;

    const void* elem_meta = array_element_meta(array_meta);
    if (!elem_meta && has_storage && valid_type_meta_ptr(v.element_type)) elem_meta = v.element_type;

    size_t elem_size = 8u, stride = 8u;
    uint32_t align_mask = 7u;
    if (!element_layout_from_meta(elem_meta, elem_size, stride, align_mask)) {
        if (has_storage && v.stride > 0u && v.stride <= 4096u) {
            stride = v.stride;
            elem_size = (stride >= sizeof(uint64_t)) ? sizeof(uint64_t) : stride;
        }
    }
    if (stride == 0u || stride > 4096u) return;
    (void)align_mask;

    size_t count = has_storage ? static_cast<size_t>(v.count) : 0u;
    size_t capacity = has_storage ? static_cast<size_t>(v.capacity) : 0u;
    if (count > kMaxSafeArrayElements || capacity > kMaxSafeArrayElements) return;
    const uint8_t* old_base = has_storage
        ? static_cast<const uint8_t*>(swift_array_elements(storage_ptr)) : nullptr;

    const uint64_t storage_rc = has_storage ? array_storage_refcount_word(storage_ptr) : 1u;
    if (has_storage && count < capacity && storage_rc == 1u) {
        uint8_t* slot = static_cast<uint8_t*>(swift_array_elements_mut(const_cast<void*>(storage_ptr))) +
                        count * stride;
        memset(slot, 0, stride);
        memcpy(slot, element_ptr, elem_size);
        swift_array_storage_set_count(const_cast<void*>(storage_ptr), static_cast<uint64_t>(count + 1u));
        return;
    }
    if (has_storage && count < capacity) {
        const size_t elem_align = element_align_from_meta(elem_meta, kSwiftMinAlign);
        const void* stored_elem_type = elem_meta ? elem_meta : v.element_type;
        void* new_storage = swift_array_storage_create(count + 1u, capacity, stored_elem_type,
                                                       stride, elem_align, array_storage_metadata());
        if (!new_storage) return;
        uint8_t* new_base = static_cast<uint8_t*>(swift_array_elements_mut(new_storage));
        if (count > 0u && old_base) memcpy(new_base, old_base, count * stride);
        uint8_t* new_slot = new_base + count * stride;
        memset(new_slot, 0, stride);
        memcpy(new_slot, element_ptr, elem_size);
        *reinterpret_cast<const void**>(self_slot) = new_storage;
        array_storage_release_one(storage_ptr);
        return;
    }

    if (capacity > kMaxSafeArrayElements / 2u) {
        if (capacity >= kMaxSafeArrayElements) return;
        capacity = count;
    }
    const size_t new_capacity =
        (capacity == 0u) ? 4u : ((capacity * 2u > count) ? capacity * 2u : count + 1u);
    if (new_capacity <= count || new_capacity > kMaxSafeArrayElements) return;
    if (new_capacity > (kMaxSafeStringBytes / stride)) return;

    const void* stored_elem_type = elem_meta ? elem_meta : (has_storage ? v.element_type : nullptr);
    const size_t elem_align = static_cast<size_t>(align_mask) + 1u;
    void* new_storage = swift_array_storage_create(count + 1u, new_capacity, stored_elem_type,
                                                   stride, elem_align, array_storage_metadata());
    if (!new_storage) return;
    uint8_t* new_base = static_cast<uint8_t*>(swift_array_elements_mut(new_storage));
    if (count > 0u && old_base) memcpy(new_base, old_base, count * stride);
    uint8_t* new_slot = new_base + count * stride;
    memset(new_slot, 0, stride);
    memcpy(new_slot, element_ptr, elem_size);
    *reinterpret_cast<const void**>(self_slot) = new_storage;
    if (has_storage) array_storage_release_one(storage_ptr);
}

extern "C" void bir_array_append_owned_impl(void* self_slot, const void* element_ptr,
                                            const void* array_meta) {
    mangled_array_append_owned_impl(self_slot, element_ptr, array_meta);
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_array_append_owned_swift_abi() {
    __asm__ volatile(
        "mov x3, x1\n"
        "mov x2, x0\n"
        "mov x0, x20\n"
        "mov x1, x2\n"
        "mov x2, x3\n"
        "b " BIR_ASM_SYM("bir_array_append_owned_impl") "\n");
}
#else
extern "C" void bir_array_append_owned_swift_abi(void* self_slot, const void* element_ptr,
                                                 const void* array_meta) {
    mangled_array_append_owned_impl(self_slot, element_ptr, array_meta);
}
#endif

struct SwiftArrayUninitResult {
    void* array;
    void* pointer;
};

extern "C" void* bir_swift_empty_array_storage();
extern "C" void* bir_swift_empty_dictionary_storage();

// Swift.Array._allocateUninitialized(_ count: Int) -> ([Element], UnsafeMutablePointer<Element>)
// 返回二元组（x0=数组值，x1=元素缓冲区指针）；count==0 返回空数组单例。
SwiftArrayUninitResult mangled_array_allocate_uninitialized(int64_t count,
                                                           const void* element_type) {
    uintptr_t b20 = 0;
    b20 = bir_asm_read_x20();
    if (count < 0 || static_cast<uint64_t>(count) > kMaxSafeArrayElements) {
        return {bir_swift_empty_array_storage(), nullptr};
    }
    if (count == 0) {
        uintptr_t a20 = 0;
        void* r = bir_swift_empty_array_storage();
        a20 = bir_asm_read_x20();
        if (b20 != a20) bir_diag_log(BIR_DIAG_WARN, "abi", "arruninit clobber x20 %p -> %p", reinterpret_cast<void*>(b20), reinterpret_cast<void*>(a20));
        return {r, nullptr};
    }
    size_t stride = sizeof(uint64_t);
    size_t align_mask = alignof(void*) - 1u;
    if (element_type && reinterpret_cast<uintptr_t>(element_type) >= 0x10000u) {
        const void* const* meta = static_cast<const void* const*>(element_type);
        const void* vwt_ptr = meta[-1]; // metadata[-1] = ValueWitnessTable*
        if (vwt_ptr && reinterpret_cast<uintptr_t>(vwt_ptr) >= 0x10000u) {
            const SwiftMangledTypeLayout* layout =
                reinterpret_cast<const SwiftMangledTypeLayout*>(static_cast<const uint8_t*>(vwt_ptr) + 0x40u);
            if (layout->stride > 0u && layout->stride <= 4096u) stride = layout->stride;
            if (layout->size > stride) stride = layout->size;
            align_mask = layout->flags & 0xFFu;
            if (align_mask > 63u) align_mask = alignof(void*) - 1u;
        }
    }
    const size_t elem_align = align_mask + 1u;
    void* storage = swift_array_storage_create(static_cast<uint64_t>(count),
                                               static_cast<uint64_t>(count),
                                               element_type, stride, elem_align,
                                               array_storage_metadata());
    if (!storage) {
        return {bir_swift_empty_array_storage(), nullptr};
    }
    return {storage, swift_array_elements_mut(storage)};
}

// Swift.Dictionary.init(dictionaryLiteral: (Key, Value)...)
// 当前运行时未建立非空 Dictionary 存储：空字面量返回空字典单例，其余同样返回空单例。
void* mangled_dict_dictionary_literal(void*, void*, void*, void*, void*, void*) {
    return bir_swift_empty_dictionary_storage();
}

// ---- Swift.Dictionary / Swift.Set ----
// 当前运行时未建立自有 Dictionary/Set 非空存储：空单例（payload 全零）、null 与
// 未知外部存储均按安全语义返回 0 计数 / isEmpty=true。
void rt_collection_remove_all_common(uintptr_t self_slot_addr) {
    if (self_slot_addr < 0x10000u || (self_slot_addr & 7u) != 0u) return;
    void* slot_base = reinterpret_cast<void*>(self_slot_addr);
    if (!bir::low_contains(slot_base) && !(self_slot_addr >> 56)) {
        // 栈/堆槽仍可能可写（如 guest 栈）；保持直接访问，但避免低地址。
    }
    void* storage = nullptr;
    memcpy(&storage, slot_base, sizeof(storage));
    if (!storage) return;
    {
        const void* elem_ty = nullptr;
        size_t stride = 0;
        uint64_t count = 0, capacity = 0;
        if (bir::swift_array_storage_lookup(storage, &elem_ty, &stride, &count, &capacity)) {
            bir::swift_array_storage_set_count(storage, 0u);
            return;
        }
    }
    if (bir::low_contains(storage)) {
        uint32_t scale = 0;
        memcpy(&scale, static_cast<const uint8_t*>(storage) + 0x20u, 4u);
        if (scale <= 20u) {
            const uint64_t zero = 0u;
            memcpy(static_cast<uint8_t*>(storage) + 0x10u, &zero, sizeof(zero));
        }
    }
}
extern "C" void rt_collection_remove_all_common_c(uintptr_t self_slot_addr) {
    rt_collection_remove_all_common(self_slot_addr);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_array_remove_all_thunk() {
    __asm__ volatile("mov x0, x20\n\tb " BIR_ASM_SYM("rt_collection_remove_all_common_c") "\n\t");
}
extern "C" __attribute__((naked)) void rt_dict_remove_all_thunk() {
    __asm__ volatile("mov x0, x20\n\tb " BIR_ASM_SYM("rt_collection_remove_all_common_c") "\n\t");
}
extern "C" __attribute__((naked)) void rt_set_remove_all_thunk() {
    __asm__ volatile("mov x0, x20\n\tb " BIR_ASM_SYM("rt_collection_remove_all_common_c") "\n\t");
}
#else
extern "C" void rt_array_remove_all_thunk(void*) {}
extern "C" void rt_dict_remove_all_thunk(void*) {}
extern "C" void rt_set_remove_all_thunk(void*) {}
#endif

int64_t mangled_dictionary_count(const void*) { return 0; }
bool    mangled_dictionary_is_empty(const void*) { return true; }
int64_t mangled_set_count(const void*) { return 0; }
bool    mangled_set_is_empty(const void*) { return true; }

// ---- 数值类型 description ----

BirSwiftString mangled_int_description(int64_t self) {
    return make_heap_from_std_string(std::to_string(self));
}

BirSwiftString mangled_uint_description(uint64_t self) {
    return make_heap_from_std_string(std::to_string(self));
}

BirSwiftString mangled_bool_description(bool self) {
    return make_heap_from_std_string(self ? std::string("true") : std::string("false"));
}

BirSwiftString mangled_double_description(double self) {
    return make_heap_from_std_string(format_swift_floating(self, false));
}

BirSwiftString mangled_float_description(float self) {
    return make_heap_from_std_string(
        format_swift_floating(static_cast<double>(self), true));
}

// ============================================================================
// 第六部分：结构化 Metadata / Witness / Protocol Descriptor 解析与缓存
// ============================================================================

std::mutex g_mangled_meta_mu;
std::unordered_map<std::string, void*> g_nominal_desc_cache;
std::unordered_map<std::string, void*> g_witness_cache;

char* dup_cstr(const char* text) {
    if (!text) return nullptr;
    const size_t n = strlen(text);
    char* copy = static_cast<char*>(bir::low_alloc(n + 1u, 8u));
    if (!copy) return nullptr;
    memcpy(copy, text, n + 1u);
    return copy;
}

bool str_ends_with(const char* s, const char* suffix) {
    const size_t sl = strlen(s);
    const size_t fl = strlen(suffix);
    if (fl > sl) return false;
    return memcmp(s + (sl - fl), suffix, fl) == 0;
}

void* alloc_zeroed_aligned(size_t bytes) {
    void* mem = nullptr;
    mem = bir::low_alloc(bytes, kSwiftMinAlign);
    if (!mem) return nullptr;
    memset(mem, 0, bytes);
    return mem;
}

struct ExactStdlibSpec {
    const char* base;
    size_t      size;
    size_t      stride;
    uint32_t    align_mask;
    uintptr_t   kind;
    const char* name;
};

const ExactStdlibSpec kExactStdlibSpecs[] = {
    {"$ss4Int8V",             1u,  1u, 0u, kMetadataKindStruct, "Swift.Int8"},
    {"$ss5Int8V",             1u,  1u, 0u, kMetadataKindStruct, "Swift.Int8"},
    {"$ss5Int16V",            2u,  2u, 1u, kMetadataKindStruct, "Swift.Int16"},
    {"$ss6Int16V",            2u,  2u, 1u, kMetadataKindStruct, "Swift.Int16"},
    {"$ss5Int32V",            4u,  4u, 3u, kMetadataKindStruct, "Swift.Int32"},
    {"$ss5Int64V",            8u,  8u, 7u, kMetadataKindStruct, "Swift.Int64"},
    {"$ss4UInt8V",            1u,  1u, 0u, kMetadataKindStruct, "Swift.UInt8"},
    {"$ss5UInt8V",            1u,  1u, 0u, kMetadataKindStruct, "Swift.UInt8"},
    {"$ss5UInt16V",           2u,  2u, 1u, kMetadataKindStruct, "Swift.UInt16"},
    {"$ss6UInt16V",           2u,  2u, 1u, kMetadataKindStruct, "Swift.UInt16"},
    {"$ss6UInt32V",           4u,  4u, 3u, kMetadataKindStruct, "Swift.UInt32"},
    {"$ss6UInt64V",           8u,  8u, 7u, kMetadataKindStruct, "Swift.UInt64"},
    {"$ss7UnicodeO6ScalarV",  4u,  4u, 3u, kMetadataKindStruct, "Swift.Unicode.Scalar"},
    {"$ss13OpaquePointerV",   8u,  8u, 7u, kMetadataKindStruct, "Swift.OpaquePointer"},
    {"$ss17CodingUserInfoKeyV", 8u, 8u, 7u, kMetadataKindStruct, "Foundation.CodingUserInfoKey"},
    {"$ss12StaticStringV",   16u, 16u, 7u, kMetadataKindStruct, "Swift.StaticString"},
    {"$ss11AnyIteratorV",     8u,  8u, 7u, kMetadataKindStruct, "Swift.AnyIterator"},
};

struct ExactStdlibMetaEntry {
    SwiftMangledFullMetadata* meta;
    SwiftMangledNominalDescriptor* desc;
};
std::unordered_map<std::string, ExactStdlibMetaEntry> g_exact_meta_cache;

SwiftMangledFullMetadata* exact_type_metadata_for(const ExactStdlibSpec& spec) {
    std::lock_guard<std::mutex> lk(g_mangled_meta_mu);
    const std::string key(spec.base);
    auto it = g_exact_meta_cache.find(key);
    if (it != g_exact_meta_cache.end()) return it->second.meta;
    struct Holder { SwiftMangledFullMetadata rec; };
    auto* h = static_cast<Holder*>(bir::low_alloc(sizeof(Holder), alignof(Holder)));
    if (!h) return nullptr;
    memset(h, 0, sizeof(Holder));
    init_mangled_vwt(h->rec.owned_vwt, spec.size, spec.stride, spec.align_mask);
    h->rec.value_witnesses = &h->rec.owned_vwt;
    h->rec.kind            = spec.kind;
    h->rec.descriptor      = spec.name;
    h->rec.generic_arg0    = nullptr;
    h->rec.flags           = 0u;
    h->rec.reserved        = 0u;
    ExactStdlibMetaEntry e{&h->rec, nullptr};
    g_exact_meta_cache.emplace(key, e);
    return &h->rec;
}

bool match_exact_stdlib_symbol(const char* s, const ExactStdlibSpec*& out_spec, const char*& out_suffix) {
    if (!s) return false;
    for (const auto& spec : kExactStdlibSpecs) {
        const size_t n = strlen(spec.base);
        if (strncmp(s, spec.base, n) != 0) continue;
        const char* rest = s + n;
        if (strcmp(rest, "Mn") == 0 || strcmp(rest, "N") == 0 ||
            strcmp(rest, "WV") == 0 || strcmp(rest, "Ma") == 0 ||
            strcmp(rest, "Mf") == 0 || strcmp(rest, "Mm") == 0) {
            out_spec = &spec;
            out_suffix = rest;
            return true;
        }
    }
    return false;
}

std::unordered_map<const void*, std::array<size_t, 4>> g_stdlib_desc_layouts;

void register_stdlib_desc_layout(const void* desc, size_t size, size_t stride,
                                 size_t align, size_t extra) {
    std::lock_guard<std::mutex> lk(g_mangled_meta_mu);
    g_stdlib_desc_layouts[desc] = {size, stride, align, extra};
}

void* nominal_descriptor_for(const char* sym, StdlibPrefix prefix) {
    const ExactStdlibSpec* exact = nullptr;
    const char* exact_suffix = nullptr;
    const bool has_exact = match_exact_stdlib_symbol(sym, exact, exact_suffix) &&
                           strcmp(exact_suffix, "Mn") == 0;
    SwiftMangledFullMetadata* exact_meta = has_exact ? exact_type_metadata_for(*exact) : nullptr;
    // stdlib class Mn symbols（如 _$ss12_IteratorBoxCMn / _$ss11_SetStorageCMn）在 Mn 前为 C
    const size_t slen = strlen(sym);
    const bool sym_is_class = slen >= 3u && sym[slen - 3u] == 'C' &&
                              sym[slen - 2u] == 'M' && sym[slen - 1u] == 'n';

    std::lock_guard<std::mutex> lk(g_mangled_meta_mu);
    const std::string key(sym);
    auto it = g_nominal_desc_cache.find(key);
    if (it != g_nominal_desc_cache.end()) return it->second;

    void* mem = alloc_zeroed_aligned(sizeof(SwiftMangledNominalDescriptor));
    if (!mem) return nullptr;
    auto* desc = static_cast<SwiftMangledNominalDescriptor*>(mem);
    uint64_t ctx_kind = 0x11u;
    if (sym_is_class) ctx_kind = 0x10u;
    else if (prefix == StdlibPrefix::Optional) ctx_kind = 0x12u;
    else if (has_exact && exact->kind == kMetadataKindEnum) ctx_kind = 0x12u;
    // 记录首字按 Swift ContextDescriptorFlags 的低 5 位编码，runtime_full 的
    // rel 解析路径据此识别为合成可布局描述符。
    desc->kind = ctx_kind;
    desc->flags = 0u;
    desc->name  = dup_cstr(sym);
    desc->metadata = has_exact ? reinterpret_cast<const void*>(exact_meta)
                               : type_metadata_for(prefix);
    desc->value_witnesses = has_exact
        ? reinterpret_cast<const void*>(&exact_meta->owned_vwt)
        : vwt_for_prefix(prefix);
    g_nominal_desc_cache.emplace(key, mem);

    size_t lsize = has_exact ? exact->size : 8u;
    size_t lstride = has_exact ? exact->stride : 8u;
    size_t lalign = has_exact ? (static_cast<size_t>(exact->align_mask) + 1u) : 8u;
    size_t lextra = 0u;
    if (sym_is_class) { lsize = 8u; lstride = 8u; lalign = 8u; }
    g_stdlib_desc_layouts[mem] = {lsize, lstride, lalign, lextra};
    return mem;
}

bool is_protocol_prefix(StdlibPrefix p) {
    return p == StdlibPrefix::Sequence || p == StdlibPrefix::Collection ||
           p == StdlibPrefix::BidirectionalCollection ||
           p == StdlibPrefix::MutableCollection ||
           p == StdlibPrefix::RandomAccessCollection;
}

size_t protocol_index(StdlibPrefix p) {
    switch (p) {
        case StdlibPrefix::Sequence: return 0u;
        case StdlibPrefix::Collection: return 1u;
        case StdlibPrefix::BidirectionalCollection: return 2u;
        case StdlibPrefix::MutableCollection: return 3u;
        case StdlibPrefix::RandomAccessCollection: return 4u;
        default: return 0u;
    }
}

const char* protocol_display_name(StdlibPrefix p) {
    switch (p) {
        case StdlibPrefix::Sequence: return "Swift.Sequence";
        case StdlibPrefix::Collection: return "Swift.Collection";
        case StdlibPrefix::BidirectionalCollection: return "Swift.BidirectionalCollection";
        case StdlibPrefix::MutableCollection: return "Swift.MutableCollection";
        case StdlibPrefix::RandomAccessCollection: return "Swift.RandomAccessCollection";
        default: return "Swift.Sequence";
    }
}

void* protocol_descriptor_for(StdlibPrefix p) {
    struct Table {
        SwiftMangledProtocolDescriptor recs[5];
    };
    static Table* table = []() {
        auto* t = static_cast<Table*>(bir::low_alloc(sizeof(Table), alignof(Table)));
            if (!t) return static_cast<Table*>(nullptr);
            memset(t, 0, sizeof(Table));
        for (size_t i = 0u; i < 5u; ++i) {
            auto prefix_for_index = [](size_t idx) -> StdlibPrefix {
                switch (idx) {
                    case 0u: return StdlibPrefix::Sequence;
                    case 1u: return StdlibPrefix::Collection;
                    case 2u: return StdlibPrefix::BidirectionalCollection;
                    case 3u: return StdlibPrefix::MutableCollection;
                    default: return StdlibPrefix::RandomAccessCollection;
                }
            };
            const StdlibPrefix pp = prefix_for_index(i);
            SwiftMangledProtocolDescriptor& rec = t->recs[i];
            rec.kind             = kMetadataKindProtocol;
            rec.flags            = 0u;
            rec.parent           = 0u;
            rec.name             = protocol_display_name(pp);
            rec.num_requirements = 0u;
        }
        return t;
    }();
    return &table->recs[protocol_index(p)];
}

uint64_t mangled_witness_noop() { return 0u; }

void* witness_record_for(const char* sym, StdlibPrefix prefix) {
    std::lock_guard<std::mutex> lk(g_mangled_meta_mu);
    const std::string key(sym);
    auto it = g_witness_cache.find(key);
    if (it != g_witness_cache.end()) return it->second;

    void* mem = alloc_zeroed_aligned(sizeof(SwiftMangledWitnessRecord));
    if (!mem) return nullptr;
    auto* rec = static_cast<SwiftMangledWitnessRecord*>(mem);
    const void* conformance =
        is_protocol_prefix(prefix) ? protocol_descriptor_for(prefix) : type_metadata_for(prefix);
    rec->conformance = conformance;
    rec->type        = type_metadata_for(prefix);
    void* stub_addr  = reinterpret_cast<void*>(&mangled_witness_noop);
    for (size_t i = 0u; i < 6u; ++i) {
        rec->slots[i] = stub_addr;
    }
    g_witness_cache.emplace(key, mem);
    return mem;
}

template <StdlibPrefix P>
SwiftMangledMetadataResponse metadata_accessor_thunk(size_t) {
    return {type_metadata_for(P), 0u};
}

// Swift ABI：Array 元数据访问器 (request x0, Element metadata x1) -> Array<Element> metadata
std::mutex g_array_meta_mu;
std::unordered_map<const void*, SwiftMangledFullMetadata*> g_array_meta_cache;

SwiftMangledMetadataResponse array_metadata_accessor_thunk(size_t, const void* element_meta) {
    if (!valid_type_meta_ptr(element_meta)) {
        return {type_metadata_for(StdlibPrefix::Array), 0u};
    }
    {
        std::lock_guard<std::mutex> lk(g_array_meta_mu);
        auto it = g_array_meta_cache.find(element_meta);
        if (it != g_array_meta_cache.end()) {
            return {&it->second->kind, 0u};
        }
    }
    auto* rec = static_cast<SwiftMangledFullMetadata*>(bir::low_alloc(sizeof(SwiftMangledFullMetadata), alignof(SwiftMangledFullMetadata)));
    if (!rec) return {type_metadata_for(StdlibPrefix::Array), 0u};
    memset(rec, 0, sizeof(*rec));
    memset(rec, 0, sizeof(*rec));
    init_mangled_vwt(rec->owned_vwt, 8u, 8u, 7u);
    rec->owned_vwt.layout.extra_inhabitant_count = 0x7FFFFFFFu;
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind = kMetadataKindStruct;
    rec->descriptor = "Swift.Array";
    rec->reserved = swift_refcount::kRefStorageMarker;
    rec->generic_arg0 = element_meta;
    memcpy(rec->abi_extra + 0x30u, &element_meta, sizeof(element_meta));
    {
        std::lock_guard<std::mutex> lk(g_array_meta_mu);
        auto it = g_array_meta_cache.find(element_meta);
        if (it != g_array_meta_cache.end()) {
            delete rec;
            return {&it->second->kind, 0u};
        }
        g_array_meta_cache.emplace(element_meta, rec);
    }
    return {&rec->kind, 0u};
}

std::mutex g_optional_meta_mu;
std::unordered_map<const void*, SwiftMangledFullMetadata*> g_optional_meta_cache;
SwiftMangledMetadataResponse optional_metadata_accessor_thunk(size_t, const void* element_meta) {
    if (!valid_type_meta_ptr(element_meta)) {
        return {type_metadata_for(StdlibPrefix::Optional), 0u};
    }
    {
        std::lock_guard<std::mutex> lk(g_optional_meta_mu);
        auto it = g_optional_meta_cache.find(element_meta);
        if (it != g_optional_meta_cache.end()) return {&it->second->kind, 0u};
    }
    uint64_t esize = 16u, estride = 16u;
    uint32_t eflags = 15u;
    uint32_t eextra = 0u;
    const uintptr_t ekind = *reinterpret_cast<const uintptr_t*>(element_meta);
    const void* vwt = reinterpret_cast<const void* const*>(element_meta)[-1];
    if (vwt && (reinterpret_cast<uintptr_t>(vwt) & 7u) == 0u) {
        memcpy(&esize, static_cast<const uint8_t*>(vwt) + 0x40u, sizeof(esize));
        memcpy(&estride, static_cast<const uint8_t*>(vwt) + 0x48u, sizeof(estride));
        memcpy(&eflags, static_cast<const uint8_t*>(vwt) + 0x50u, sizeof(eflags));
        memcpy(&eextra, static_cast<const uint8_t*>(vwt) + 0x54u, sizeof(eextra));
    }
    if (esize == 0u || esize > 4096u) esize = 8u;
    if (estride < esize || estride > 8192u) estride = esize;
    uint32_t align_mask = eflags & 0xFFu;
    size_t align = static_cast<size_t>(align_mask) + 1u;
    if (align == 0u || align > 64u || (align & (align - 1u)) != 0u) {
        align = 8u; align_mask = 7u;
    }
    const bool extra =
        ekind == kMetadataKindClass || ekind == 0x302u || ekind == 0x303u ||
        eextra > 0u ||
        element_meta == type_metadata_for(StdlibPrefix::String) ||
        element_meta == type_metadata_for(StdlibPrefix::Bool);
    const size_t osize = extra ? static_cast<size_t>(esize) : static_cast<size_t>(esize + 1u);
    const size_t ostride = extra ? static_cast<size_t>(estride)
                                 : ((osize + align - 1u) & ~(align - 1u));

    auto* rec = static_cast<SwiftMangledFullMetadata*>(bir::low_alloc(sizeof(SwiftMangledFullMetadata), alignof(SwiftMangledFullMetadata)));
    if (!rec) return {type_metadata_for(StdlibPrefix::Optional), 0u};
    memset(rec, 0, sizeof(*rec));
    rec->reserved = kOptionalMetaMarker;
    init_mangled_vwt(rec->owned_vwt, osize, ostride, align_mask);
    rec->owned_vwt.layout.extra_inhabitant_count =
        extra ? ((eextra > 1u) ? (eextra - 1u) : 0xFFFEu) : 0u;
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind = kMetadataKindEnum;
    rec->descriptor = "Swift.Optional";
    rec->generic_arg0 = element_meta;
    memcpy(rec->abi_extra + 0x30u, &element_meta, sizeof(element_meta));
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                 "optmeta elem=%p ekind=%llx esize=%llu estride=%llu -> size=%zu stride=%zu extra=%d",
                 element_meta, (unsigned long long)ekind, (unsigned long long)esize,
                 (unsigned long long)estride, osize, ostride, extra ? 1 : 0);
    {
        std::lock_guard<std::mutex> lk(g_optional_meta_mu);
        auto it = g_optional_meta_cache.find(element_meta);
        if (it != g_optional_meta_cache.end()) return {&it->second->kind, 0u};
        g_optional_meta_cache.emplace(element_meta, rec);
    }
    return {&rec->kind, 0u};
}

void* accessor_for_prefix(StdlibPrefix p) {
    switch (p) {
        case StdlibPrefix::String:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::String>);
        case StdlibPrefix::Array:
            return reinterpret_cast<void*>(&array_metadata_accessor_thunk);
        case StdlibPrefix::Dictionary:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Dictionary>);
        case StdlibPrefix::Set:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Set>);
        case StdlibPrefix::Optional:
            return reinterpret_cast<void*>(&optional_metadata_accessor_thunk);
        case StdlibPrefix::Int:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Int>);
        case StdlibPrefix::Double:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Double>);
        case StdlibPrefix::Float:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Float>);
        case StdlibPrefix::UInt:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::UInt>);
        case StdlibPrefix::Bool:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Bool>);
        case StdlibPrefix::Range:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Range>);
        case StdlibPrefix::ClosedRange:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::ClosedRange>);
        case StdlibPrefix::Module:
        case StdlibPrefix::Sequence:
        case StdlibPrefix::Collection:
        case StdlibPrefix::BidirectionalCollection:
        case StdlibPrefix::MutableCollection:
        case StdlibPrefix::RandomAccessCollection:
        case StdlibPrefix::Count:
            break;
    }
    return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Module>);
}

bool identify_stdlib_prefix(const char* s, StdlibPrefix& out_prefix) {
    static const struct PrefixEntry {
        const char*   text;
        StdlibPrefix  prefix;
    } kPrefixes[] = {
        {"$sSS", StdlibPrefix::String},
        {"$sSa", StdlibPrefix::Array},
        {"$sSD", StdlibPrefix::Dictionary},
        {"$sSh", StdlibPrefix::Set},
        {"$sSq", StdlibPrefix::Optional},
        {"$sSi", StdlibPrefix::Int},
        {"$sSd", StdlibPrefix::Double},
        {"$sSf", StdlibPrefix::Float},
        {"$sSu", StdlibPrefix::UInt},
        {"$sSb", StdlibPrefix::Bool},
        {"$sSn", StdlibPrefix::Range},
        {"$sSN", StdlibPrefix::ClosedRange},
        {"$ss",  StdlibPrefix::Module},
        {"$sST", StdlibPrefix::Sequence},
        {"$sSl", StdlibPrefix::Collection},
        {"$sSk", StdlibPrefix::BidirectionalCollection},
        {"$sSm", StdlibPrefix::MutableCollection},
        {"$sSR", StdlibPrefix::RandomAccessCollection},
    };

    size_t best_len = 0u;
    bool found = false;
    for (const PrefixEntry& entry : kPrefixes) {
        const size_t n = strlen(entry.text);
        if (n > best_len && strncmp(s, entry.text, n) == 0) {
            best_len = n;
            out_prefix = entry.prefix;
            found = true;
        }
    }
    return found;
}

void* resolve_structural(const char* s, StdlibPrefix prefix) {
    // 协议描述符精确符号（$sST / $sSl / $sSk / $sSm / $sSR）
    if (strcmp(s, "$sST") == 0) return protocol_descriptor_for(StdlibPrefix::Sequence);
    if (strcmp(s, "$sSl") == 0) return protocol_descriptor_for(StdlibPrefix::Collection);
    if (strcmp(s, "$sSk") == 0)
        return protocol_descriptor_for(StdlibPrefix::BidirectionalCollection);
    if (strcmp(s, "$sSm") == 0) return protocol_descriptor_for(StdlibPrefix::MutableCollection);
    if (strcmp(s, "$sSR") == 0)
        return protocol_descriptor_for(StdlibPrefix::RandomAccessCollection);

    // 协议见证表 / 协议一致性描述符
    if (str_ends_with(s, "WP") || str_ends_with(s, "Mc")) {
        return witness_record_for(s, prefix);
    }
    // Value Witness Table
    if (str_ends_with(s, "WV")) {
        return const_cast<void*>(vwt_for_prefix(prefix));
    }
    // Nominal Type Descriptor（...Mn）：64 字节静态描述符记录
    if (str_ends_with(s, "Mn")) {
        return nominal_descriptor_for(s, prefix);
    }
    // Metadata Accessor（Ma / Mf / Mm）：返回可调用的 accessor 函数指针，
    // 调用后按 SwiftMetadataResponse (x0=Metadata*, x1=Complete) 返回类型 metadata
    if (str_ends_with(s, "Ma") || str_ends_with(s, "Mf") ||
        str_ends_with(s, "Mm")) {
        return accessor_for_prefix(prefix);
    }
    // 静态类型元数据符号（...N）：返回带 VWT（address point[-1]）的 metadata 记录，
    // 首字仍为 struct=0x200 / enum=0x201 供既有布局检查使用。
    if (str_ends_with(s, "N")) {
        return const_cast<void*>(type_metadata_for(prefix));
    }
    return nullptr;
}

// ============================================================================
// 第七部分：具体实现注册表（table-driven）
// ============================================================================

extern "C" void bir_string_guts_grow_noop() {}
extern "C" void bir_swift_print_noop() {}
extern "C" void rt_swift_string_encoding_utf8_write(void* out) {
    if (!out) return;
    const uint64_t v = 4u;
    memcpy(out, &v, sizeof(v));
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_string_encoding_utf8() {
    __asm__ volatile(
        "mov x0, x8\n\t"
        "b " BIR_ASM_SYM("rt_swift_string_encoding_utf8_write") "\n\t");
}
#else
extern "C" void rt_swift_string_encoding_utf8(void* out) {
    rt_swift_string_encoding_utf8_write(out);
}
#endif

struct ConcreteEntry {
    const char* symbol;
    void*       fn;
};

// Swift.AnyIterator.box.next 的 dispatch thunk 等价实现：
// `_IteratorBox<Base>` 对象布局 (header 16B) + 0x10 = closure fn ptr, +0x18 = closure context。
// `_ClosureBasedIterator<Element>` 的 next() 就是调用该 closure；闭包上下文保存在 x20，
// 泛型 Optional<Element> 返回值缓冲区由调用方放在 x8。
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_any_iterator_next_thunk() {
    // Swift 实例方法 self 在 x20（不是 x0）；零参数方法调用点只保证 x20=self 与 x8=返回缓冲区。
    __asm__ volatile(
        "ldr x16, [x20, #0x10]\n\t"
        "ldr x17, [x20, #0x18]\n\t"
        "cbz x16, 1f\n\t"
        "mov x20, x17\n\t"
        "br x16\n\t"
        "1:\n\t"
        "ret\n\t");
}
#else
extern "C" void rt_swift_any_iterator_next_thunk() {}
#endif

// AnyIterator.init(_ body: @escaping () -> Element?)：
// x0 = body fn ptr, x1 = body closure context, x2 = Element metadata；返回 AnyIterator (x0=_box)。
extern "C" void* rt_swift_any_iterator_init_body(void* body_fn, void* body_ctx, void* elem_meta) {
    (void)elem_meta;
    if (!body_fn) return nullptr;
    void* mem = bir::low_alloc(32u, 16u);
    if (!mem) return nullptr;
    memset(mem, 0, 32u);
    auto* words = static_cast<uint64_t*>(mem);
    words[0] = reinterpret_cast<uint64_t>(bir::array_storage_metadata());
    words[1] = 1u;
    words[2] = reinterpret_cast<uint64_t>(body_fn);
    words[3] = reinterpret_cast<uint64_t>(body_ctx);
    return mem;
}

const ConcreteEntry kConcreteTable[] = {
    // Swift.AnyIterator / _IteratorBox
    {"$ss19_AnyIteratorBoxBaseC4nextxSgyFTj", reinterpret_cast<void*>(&rt_swift_any_iterator_next_thunk)},
    {"$ss11AnyIteratorVyAByxGxSgyccfC", reinterpret_cast<void*>(&rt_swift_any_iterator_init_body)},
    {"$sSS19stringInterpolationSSs013DefaultStringB0V_tcfC", reinterpret_cast<void*>(&rt_swift_string_init_interpolation)},
    // Swift.String
    {"$sSS5countSivg",       reinterpret_cast<void*>(&mangled_string_count)},
    {"$sSS7isEmptySbvg",     reinterpret_cast<void*>(&mangled_string_is_empty)},
    {"$sSS6appendyySSF",     reinterpret_cast<void*>(&bir_string_append_swift_abi)},
    {"$sSSySSxcs25LosslessStringConvertibleRzSTRzSJ7ElementSTRtzlufC", reinterpret_cast<void*>(&rt_swift_string_init_copy_generic)},
    {"$ss11_StringGutsV4growyySiF", reinterpret_cast<void*>(&bir_string_guts_grow_noop)},
    {"$sSS10FoundationE6format9argumentsS2Sh_Says7CVarArg_pGhtcfC", reinterpret_cast<void*>(&rt_swift_string_init_format_arguments)},
    {"$sSS10FoundationE4data8encodingSSSgAA4DataVh_SSAAE8EncodingVtcfC", reinterpret_cast<void*>(&rt_swift_string_init_data_encoding)},
    {"$sSS10describingSSx_tclufC", reinterpret_cast<void*>(&rt_swift_string_describing_generic)},
    {"$ss26DefaultStringInterpolationV15literalCapacity18interpolationCountABSi_SitcfC", reinterpret_cast<void*>(&rt_swift_string_interp_init)},
    {"$ss26DefaultStringInterpolationV13appendLiteralyySSF", reinterpret_cast<void*>(&bir_string_append_swift_abi)},
    {"$ss26DefaultStringInterpolationV06appendC0yyxlF", reinterpret_cast<void*>(&bir_interp_append_generic)},
    {"$sSd5write2toyxz_ts16TextOutputStreamRzlF", reinterpret_cast<void*>(&rt_double_write_text_output)},
    {"$sSS10FoundationE8EncodingV4utf8ACvgZ", reinterpret_cast<void*>(&rt_swift_string_encoding_utf8)},
    {"$sSS10FoundationE6format9argumentsS2Sh_Says7CVarArg_pGhtcfc", reinterpret_cast<void*>(&rt_swift_string_init_format_arguments)},
    {"$ss15_print_unlockedyyx_q_zts16TextOutputStreamR_r0_lF", reinterpret_cast<void*>(&bir_swift_print_noop)},
    {"$sSS10lowercasedSSyF", reinterpret_cast<void*>(&mangled_string_lowercased)},
    {"$sSS10uppercasedSSyF", reinterpret_cast<void*>(&mangled_string_uppercased)},
    {"$sSS8lowercasedSSyF",  reinterpret_cast<void*>(&mangled_string_lowercased)},
    {"$sSS8uppercasedSSyF",  reinterpret_cast<void*>(&mangled_string_uppercased)},
    {"$sSS9hasPrefixySbSSF", reinterpret_cast<void*>(&mangled_string_has_prefix_swift_abi)},
    {"$sSS9hasSuffixySbSSF", reinterpret_cast<void*>(&mangled_string_has_suffix_swift_abi)},
    {"$sSS10hasPrefixSbSSF", reinterpret_cast<void*>(&mangled_string_has_prefix)},
    {"$sSS10hasSuffixSbSSF", reinterpret_cast<void*>(&mangled_string_has_suffix)},
    {"$sSS11descriptionSSvg", reinterpret_cast<void*>(&mangled_string_description)},
    // Swift.Array
    {"$sS2ayxGycfC",         reinterpret_cast<void*>(&mangled_array_init_empty)},
    {"$ss22_minimumMergeRunLengthyS2iF", reinterpret_cast<void*>(&mangled_minimum_merge_run_length)},
    {"$sSa5countSivg",       reinterpret_cast<void*>(&mangled_array_count)},
    {"$sSa7isEmptySbvg",     reinterpret_cast<void*>(&mangled_array_is_empty)},
    {"$sSa10startIndexSivg", reinterpret_cast<void*>(&mangled_array_start_index)},
    {"$sSa8endIndexSivg",    reinterpret_cast<void*>(&mangled_array_end_index)},
    {"$sSa9formIndex5afterySiz_tF", reinterpret_cast<void*>(&mangled_array_form_index_after)},
    {"$sSa6remove2atxSi_tF", reinterpret_cast<void*>(&bir_array_remove_at_swift_abi)},
    {"$sSa6appendyyxF",      reinterpret_cast<void*>(&mangled_array_append)},
    {"$sSa6appendyyxnF",     reinterpret_cast<void*>(&bir_array_append_owned_swift_abi)},
    {"$sSa22_allocateUninitializedySayxG_SpyxGtSiFZ",
                             reinterpret_cast<void*>(&mangled_array_allocate_uninitialized)},
    {"$sSa9removeAll15keepingCapacityySb_tF", reinterpret_cast<void*>(&rt_array_remove_all_thunk)},
    {"$sSD9removeAll15keepingCapacityySb_tF", reinterpret_cast<void*>(&rt_dict_remove_all_thunk)},
    {"$sSD8_VariantV9removeAll15keepingCapacityySb_tF", reinterpret_cast<void*>(&rt_dict_remove_all_thunk)},
    {"$sSh9removeAll15keepingCapacityySb_tF", reinterpret_cast<void*>(&rt_set_remove_all_thunk)},
    {"$ss10_NativeSetV9removeAll8isUniqueySb_tF", reinterpret_cast<void*>(&rt_set_remove_all_thunk)},
    // Swift.Dictionary / Swift.Set
    {"$sSD17dictionaryLiteralSDyxq_Gx_q_td_tcfC",
                             reinterpret_cast<void*>(&mangled_dict_dictionary_literal)},
    {"$sSD5countSivg",       reinterpret_cast<void*>(&mangled_dictionary_count)},
    {"$sSD7isEmptySbvg",     reinterpret_cast<void*>(&mangled_dictionary_is_empty)},
    {"$sSh5countSivg",       reinterpret_cast<void*>(&mangled_set_count)},
    {"$sSh7isEmptySbvg",     reinterpret_cast<void*>(&mangled_set_is_empty)},
    // 数值类型 description
    {"$sSi11descriptionSSvg", reinterpret_cast<void*>(&mangled_int_description)},
    {"$sSu11descriptionSSvg", reinterpret_cast<void*>(&mangled_uint_description)},
    {"$sSb11descriptionSSvg", reinterpret_cast<void*>(&mangled_bool_description)},
    {"$sSd11descriptionSSvg", reinterpret_cast<void*>(&mangled_double_description)},
    {"$sSf11descriptionSSvg", reinterpret_cast<void*>(&mangled_float_description)},
};

constexpr size_t kConcreteCount = sizeof(kConcreteTable) / sizeof(kConcreteTable[0]);

} // namespace

extern "C" const void* bir_make_optional_metadata(const void* element_meta) {
    return optional_metadata_accessor_thunk(0u, element_meta).value;
}

void* resolve_swift_stdlib_mangled_impl(const char* s) {
    // 1. 具体实现精确匹配
    for (const ConcreteEntry& entry : kConcreteTable) {
        if (strcmp(s, entry.symbol) == 0) {
            return entry.fn;
        }
    }
    {
        const ExactStdlibSpec* spec = nullptr;
        const char* suffix = nullptr;
        if (match_exact_stdlib_symbol(s, spec, suffix)) {
            if (strcmp(suffix, "Mn") == 0) {
                return nominal_descriptor_for(s, StdlibPrefix::Module);
            }
            if (strcmp(suffix, "N") == 0) {
                SwiftMangledFullMetadata* m = exact_type_metadata_for(*spec);
                return m ? static_cast<void*>(&m->kind) : nullptr;
            }
            if (strcmp(suffix, "WV") == 0) {
                SwiftMangledFullMetadata* m = exact_type_metadata_for(*spec);
                return m ? static_cast<void*>(&m->owned_vwt) : nullptr;
            }
        }
    }
    // 专用 overlay 模块的符号留给后续 Dispatch / os / Foundation / Combine 解析器，
    // 避免通用 stdlib 元数据兜底（M* 后缀）吞掉它们的真实符号。
    if (strncmp(s, "$s8Dispatch", 11u) == 0 || strstr(s, "8DispatchE") != nullptr ||
        strncmp(s, "$s2os", 5u) == 0 || strstr(s, "10Foundation") != nullptr ||
        strncmp(s, "$s7Combine", 10u) == 0 || strstr(s, "7SwiftUI") != nullptr) {
        return nullptr;
    }

    // 2. 仅处理 stdlib 类型前缀下的结构化元数据 / 见证符号
    StdlibPrefix prefix = StdlibPrefix::String;
    if (!identify_stdlib_prefix(s, prefix)) {
        // 通用 stdlib 元数据符号兜底：许多类型（如 BinaryFloatingPoint）以 Mp/WV/Mn/N 结尾，
        // 业务代码会解引用其结果，返回有效占位记录避免空指针解引用。
        if (str_ends_with(s, "Mp")) {
            alignas(16) static uint8_t g_generic_protocol_desc[256] = {};
            return g_generic_protocol_desc;
        }
        if (str_ends_with(s, "WV")) {
            return const_cast<void*>(vwt_for_prefix(StdlibPrefix::Int));
        }
        if (str_ends_with(s, "Mn")) {
            alignas(16) static uint8_t g_generic_nominal_desc[256] = {};
            return g_generic_nominal_desc;
        }
        if (str_ends_with(s, "Ma") || str_ends_with(s, "Mf") || str_ends_with(s, "Mm")) {
            return accessor_for_prefix(StdlibPrefix::Int);
        }
        if (str_ends_with(s, "WP") || str_ends_with(s, "Mc")) {
            alignas(16) static uint8_t g_generic_witness[256] = {};
            return g_generic_witness;
        }
        if (str_ends_with(s, "N")) {
            return const_cast<void*>(type_metadata_for(StdlibPrefix::Int));
        }
        return nullptr;
    }
    return resolve_structural(s, prefix);
}

size_t swift_stdlib_mangled_concrete_count() {
    return kConcreteCount;
}

} // namespace bir

extern "C" int bir_stdlib_descriptor_layout(const void* desc, size_t* size,
                                            size_t* stride, size_t* align, int* extra) {
    if (!desc) return 0;
    std::lock_guard<std::mutex> lk(bir::g_mangled_meta_mu);
    auto it = bir::g_stdlib_desc_layouts.find(desc);
    if (it == bir::g_stdlib_desc_layouts.end()) return 0;
    if (size) *size = it->second[0];
    if (stride) *stride = it->second[1];
    if (align) *align = it->second[2];
    if (extra) *extra = static_cast<int>(it->second[3]);
    return 1;
}

extern "C" void* bir_resolve_swift_stdlib_mangled(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    {
        const char* z = (sym[0] == '_') ? sym + 1 : sym;
        if (strcmp(z, "$sytN") == 0) {
            struct VoidMetaHolder { bir::SwiftMangledFullMetadata rec; };
            static VoidMetaHolder* h = []() -> VoidMetaHolder* {
                auto* holder = static_cast<VoidMetaHolder*>(
                    bir::low_alloc(sizeof(VoidMetaHolder), alignof(VoidMetaHolder)));
                if (!holder) return nullptr;
                memset(holder, 0, sizeof(VoidMetaHolder));
                bir::init_mangled_vwt(holder->rec.owned_vwt, 0u, 1u, 0u);
                holder->rec.value_witnesses = &holder->rec.owned_vwt;
                holder->rec.kind = 0x301u;
                holder->rec.descriptor = "()";
                return holder;
            }();
            return static_cast<void*>(h);
        }
        if (strcmp(z, "$sypN") == 0) {
            struct AnyMetaHolder { bir::SwiftMangledFullMetadata rec; };
            static AnyMetaHolder* h = []() -> AnyMetaHolder* {
                auto* holder = static_cast<AnyMetaHolder*>(
                    bir::low_alloc(sizeof(AnyMetaHolder), alignof(AnyMetaHolder)));
                if (!holder) return nullptr;
                memset(holder, 0, sizeof(AnyMetaHolder));
                bir::init_mangled_vwt(holder->rec.owned_vwt, 32u, 32u, 7u);
                holder->rec.value_witnesses = &holder->rec.owned_vwt;
                holder->rec.kind = 0x303u;  // kMetadataKindExistential
                holder->rec.descriptor = "Any";
                return holder;
            }();
            if (h) return static_cast<void*>(h);
        }
    }
    // 接受可选的单个前导 '_'
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (s[0] != '$' || s[1] != 's') return nullptr;
    return bir::resolve_swift_stdlib_mangled_impl(s);
}
