// 洁净室 Swift 5/6 标准库修饰名（mangled）符号实现与结构化 Metadata / Witness 解析：
// 覆盖 String / Array / Dictionary / Set / 数值类型高频 stdlib 操作（按 16 字节 String
// 与 SwiftArrayStorage 既有内存表示直接实现），以及 stdlib 前缀的 Nominal Type Descriptor、
// Metadata Accessor、Value Witness Table、Protocol Witness / Conformance Table 与
// Protocol Descriptor 的结构化解析缓存。
#include "bir/objc.h"

#include <math.h>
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
constexpr uint64_t kSwiftArrayMagic  = 0x4249524152524159ull; // "BIRARRAY"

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

// 尾分配连续数组缓冲存储对象（与 swift_collections_bridge.cc 严格同构）
struct alignas(16) SwiftArrayStorage {
    SwiftHeapObject header;
    uint64_t        magic;
    uint64_t        count;
    uint64_t        capacity;
    const void*     element_type;
    uint64_t        element_stride;
};

// 受 alignas(16) 约束：字段 56 字节 + 8 字节尾部对齐填充 = 64 字节；
// 与 swift_collections_bridge.cc 的 allocator 头部公式一致（任何 <=64 的对齐都落在 64 偏移）。
static_assert(sizeof(SwiftArrayStorage) == 64u, "SwiftArrayStorage header must be 64 bytes");
static_assert(sizeof(SwiftArrayStorage) % 16u == 0u,
              "SwiftArrayStorage must preserve 16-byte element alignment");

// ============================================================================
// 第二部分：Metadata / Witness 静态记录结构
// ============================================================================

constexpr uintptr_t kMetadataKindClass    = 0x000u;
constexpr uintptr_t kMetadataKindStruct   = 0x200u;
constexpr uintptr_t kMetadataKindEnum     = 0x201u;
constexpr uintptr_t kMetadataKindProtocol = 0x400u;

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

void mangled_vwt_noop_destroy(void*, const void*) {}

void* mangled_vwt_copy_init(void* dest, void* src, const void* meta) {
    const size_t sz = mangled_vwt_size_of(meta);
    if (dest && src && sz > 0u) memcpy(dest, src, sz);
    return dest;
}

void* mangled_vwt_copy_assign(void* dest, void* src, const void* meta) {
    const size_t sz = mangled_vwt_size_of(meta);
    if (dest && src && sz > 0u) memmove(dest, src, sz);
    return dest;
}

uint32_t mangled_vwt_get_tag_sp(const void*, uint32_t, const void*) { return 0u; }
void     mangled_vwt_store_tag_sp(void*, uint32_t, uint32_t, const void*) {}

void init_mangled_vwt(SwiftMangledVWT& vwt,
                      size_t           size,
                      size_t           stride,
                      uint32_t         align_mask) {
    vwt.initialize_buffer_with_copy   = mangled_vwt_copy_init;
    vwt.destroy                       = mangled_vwt_noop_destroy;
    vwt.initialize_with_copy          = mangled_vwt_copy_init;
    vwt.assign_with_copy              = mangled_vwt_copy_assign;
    vwt.initialize_with_take          = mangled_vwt_copy_init;
    vwt.assign_with_take              = mangled_vwt_copy_assign;
    vwt.get_enum_tag_single_payload   = mangled_vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = mangled_vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = align_mask & 0xFFu;
    vwt.layout.extra_inhabitant_count = 0u;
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
            return {16u, 16u, 15u, kMetadataKindStruct, "Swift.String"};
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
            return {16u, 16u, 15u, kMetadataKindStruct, "Swift.Range"};
        case StdlibPrefix::ClosedRange:
            return {16u, 16u, 15u, kMetadataKindStruct, "Swift.ClosedRange"};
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
        auto* t = new Table();
        for (size_t i = 0u; i < kStdlibPrefixCount; ++i) {
            const StdlibTypeSpec sp = spec_for_prefix(static_cast<StdlibPrefix>(i));
            SwiftMangledFullMetadata& rec = t->recs[i];
            init_mangled_vwt(rec.owned_vwt, sp.size, sp.stride, sp.align_mask);
            rec.value_witnesses = &rec.owned_vwt;
            rec.kind            = sp.kind;
            rec.descriptor      = sp.name;
            rec.generic_arg0    = nullptr;
            rec.flags           = 0u;
            rec.reserved        = 0u;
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
        auto* holder = new Holder();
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
        auto* holder = new Holder();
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
    if (hdr->kind == 1u && (!hdr->isa || hdr->isa->name != "NSConstantString")) {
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
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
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
    if (!decode_swift_string_local(*self, lhs)) return;
    if (!decode_swift_string_local(other, rhs)) return;
    lhs += rhs;
    const BirSwiftString combined = make_heap_from_std_string(lhs);
    if (combined.object) {
        // 旧存储可能被其他 String 值共享（COW），此处不递减引用计数以保证安全
        *self = combined;
    }
}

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

BirSwiftString mangled_string_description(BirSwiftString self) {
    std::string decoded;
    if (!decode_swift_string_local(self, decoded)) return make_heap_swift_string("", 0u, true);
    return make_heap_from_std_string(decoded);
}

// ---- Swift.Array ----

const SwiftArrayStorage* valid_array_storage(const void* ptr) {
    if (!is_valid_user_ptr(ptr)) return nullptr;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(ptr);
    if ((bits & 0xFu) != 0u) return nullptr;
    const auto* storage = static_cast<const SwiftArrayStorage*>(ptr);
    if (storage->magic != kSwiftArrayMagic) return nullptr;
    if (storage->count > kMaxSafeArrayElements) return nullptr;
    return storage;
}

int64_t mangled_array_count(const void* self) {
    const SwiftArrayStorage* storage = valid_array_storage(self);
    return storage ? static_cast<int64_t>(storage->count) : 0;
}

bool mangled_array_is_empty(const void* self) {
    return mangled_array_count(self) == 0;
}

int64_t mangled_array_start_index(const void*) { return 0; }

int64_t mangled_array_end_index(const void* self) { return mangled_array_count(self); }

// Array.append(_ newElement: Element)（安全受限实现）：
// 仅在自有 SwiftArrayStorage 且元素步长恰为 8 字节（对齐头部 64 字节）时写入；
// 其余步长 / 非自有存储一律安全返回，避免未知泛型元素布局导致越界。
void mangled_array_append(void** self_slot, uint64_t element_word) {
    if (!self_slot) return;
    const uintptr_t slot_bits = reinterpret_cast<uintptr_t>(self_slot);
    if (slot_bits < 0x10000u || (slot_bits & 0x7u) != 0u) return;

    const void* storage = *self_slot;
    const SwiftArrayStorage* st = valid_array_storage(storage);
    if (!st || st->element_stride != 8u) return;

    const size_t count = static_cast<size_t>(st->count);
    size_t capacity = (st->capacity <= kMaxSafeArrayElements)
                          ? static_cast<size_t>(st->capacity)
                          : count;

    // 元素缓冲区紧随 64 字节对齐头部（sizeof(SwiftArrayStorage) 已含对齐填充）
    const uint8_t* base = reinterpret_cast<const uint8_t*>(storage) + sizeof(SwiftArrayStorage);

    if (count < capacity) {
        auto* mutable_storage = const_cast<SwiftArrayStorage*>(st);
        auto* elem_slot = reinterpret_cast<uint64_t*>(
            const_cast<uint8_t*>(base) + count * sizeof(uint64_t));
        *elem_slot = element_word;
        mutable_storage->count = static_cast<uint64_t>(count + 1u);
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

    const size_t total_bytes = sizeof(SwiftArrayStorage) + new_capacity * sizeof(uint64_t);
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) return;
    memset(mem, 0, total_bytes);

    auto* ns = static_cast<SwiftArrayStorage*>(mem);
    ns->header.metadata = array_storage_metadata();
    ns->header.refcount.store(1, std::memory_order_relaxed);
    ns->magic          = kSwiftArrayMagic;
    ns->count          = static_cast<uint64_t>(count + 1u);
    ns->capacity       = static_cast<uint64_t>(new_capacity);
    ns->element_type   = st->element_type;
    ns->element_stride = 8u;

    auto* new_base = static_cast<uint8_t*>(mem) + sizeof(SwiftArrayStorage);
    if (count > 0u) memcpy(new_base, base, count * sizeof(uint64_t));
    reinterpret_cast<uint64_t*>(new_base)[count] = element_word;

    // 旧缓冲区可能被其他 Array 值共享（COW），此处不释放仅替换当前槽
    *self_slot = mem;
}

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
    if (count < 0 || static_cast<uint64_t>(count) > kMaxSafeArrayElements) {
        return {bir_swift_empty_array_storage(), nullptr};
    }
    if (count == 0) {
        return {bir_swift_empty_array_storage(), nullptr};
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
    const size_t data_offset =
        (sizeof(SwiftArrayStorage) + elem_align - 1u) & ~(elem_align - 1u);
    const size_t total_bytes = data_offset + static_cast<size_t>(count) * stride;
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
        return {bir_swift_empty_array_storage(), nullptr};
    }
    memset(mem, 0, total_bytes);
    auto* st = static_cast<SwiftArrayStorage*>(mem);
    st->header.metadata = array_storage_metadata();
    st->header.refcount.store(1, std::memory_order_relaxed);
    st->magic = kSwiftArrayMagic;
    st->count = static_cast<uint64_t>(count);
    st->capacity = static_cast<uint64_t>(count);
    st->element_type = element_type;
    st->element_stride = stride;
    return {mem, static_cast<uint8_t*>(mem) + data_offset};
}

// Swift.Dictionary.init(dictionaryLiteral: (Key, Value)...)
// 当前运行时未建立非空 Dictionary 存储：空字面量返回空字典单例，其余同样返回空单例。
void* mangled_dict_dictionary_literal(void*, void*, void*, void*, void*, void*) {
    return bir_swift_empty_dictionary_storage();
}

// ---- Swift.Dictionary / Swift.Set ----
// 当前运行时未建立自有 Dictionary/Set 非空存储：空单例（payload 全零）、null 与
// 未知外部存储均按安全语义返回 0 计数 / isEmpty=true。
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
    char* copy = static_cast<char*>(malloc(n + 1u));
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
    if (posix_memalign(&mem, kSwiftMinAlign, bytes) != 0 || !mem) return nullptr;
    memset(mem, 0, bytes);
    return mem;
}

void* nominal_descriptor_for(const char* sym, StdlibPrefix prefix) {
    std::lock_guard<std::mutex> lk(g_mangled_meta_mu);
    const std::string key(sym);
    auto it = g_nominal_desc_cache.find(key);
    if (it != g_nominal_desc_cache.end()) return it->second;

    void* mem = alloc_zeroed_aligned(sizeof(SwiftMangledNominalDescriptor));
    if (!mem) return nullptr;
    auto* desc = static_cast<SwiftMangledNominalDescriptor*>(mem);
    desc->kind = (prefix == StdlibPrefix::Optional) ? kMetadataKindEnum : kMetadataKindStruct;
    desc->flags = 0u;
    desc->name  = dup_cstr(sym);
    desc->metadata = type_metadata_for(prefix);
    desc->value_witnesses = vwt_for_prefix(prefix);
    g_nominal_desc_cache.emplace(key, mem);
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
        auto* t = new Table();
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

void* accessor_for_prefix(StdlibPrefix p) {
    switch (p) {
        case StdlibPrefix::String:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::String>);
        case StdlibPrefix::Array:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Array>);
        case StdlibPrefix::Dictionary:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Dictionary>);
        case StdlibPrefix::Set:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Set>);
        case StdlibPrefix::Optional:
            return reinterpret_cast<void*>(&metadata_accessor_thunk<StdlibPrefix::Optional>);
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
    // Metadata Accessor（Ma / Mf / Mm / Mn）：返回可调用的 accessor 函数指针，
    // 调用后按 SwiftMetadataResponse (x0=Metadata*, x1=Complete) 返回类型 metadata
    if (str_ends_with(s, "Ma") || str_ends_with(s, "Mf") ||
        str_ends_with(s, "Mm") || str_ends_with(s, "Mn")) {
        return accessor_for_prefix(prefix);
    }
    // Nominal Type Descriptor（...N）：64 字节静态记录，首字 struct=0x200 / enum=0x201
    if (str_ends_with(s, "N")) {
        return nominal_descriptor_for(s, prefix);
    }
    return nullptr;
}

// ============================================================================
// 第七部分：具体实现注册表（table-driven）
// ============================================================================

struct ConcreteEntry {
    const char* symbol;
    void*       fn;
};

const ConcreteEntry kConcreteTable[] = {
    // Swift.String
    {"$sSS5countSivg",       reinterpret_cast<void*>(&mangled_string_count)},
    {"$sSS7isEmptySbvg",     reinterpret_cast<void*>(&mangled_string_is_empty)},
    {"$sSS6appendyySSF",     reinterpret_cast<void*>(&mangled_string_append)},
    {"$sSS8lowercasedSSyF",  reinterpret_cast<void*>(&mangled_string_lowercased)},
    {"$sSS8uppercasedSSyF",  reinterpret_cast<void*>(&mangled_string_uppercased)},
    {"$sSS10hasPrefixSbSSF", reinterpret_cast<void*>(&mangled_string_has_prefix)},
    {"$sSS10hasSuffixSbSSF", reinterpret_cast<void*>(&mangled_string_has_suffix)},
    {"$sSS11descriptionSSvg", reinterpret_cast<void*>(&mangled_string_description)},
    // Swift.Array
    {"$sSa5countSivg",       reinterpret_cast<void*>(&mangled_array_count)},
    {"$sSa7isEmptySbvg",     reinterpret_cast<void*>(&mangled_array_is_empty)},
    {"$sSa10startIndexSivg", reinterpret_cast<void*>(&mangled_array_start_index)},
    {"$sSa8endIndexSivg",    reinterpret_cast<void*>(&mangled_array_end_index)},
    {"$sSa6appendyyxF",      reinterpret_cast<void*>(&mangled_array_append)},
    {"$sSa22_allocateUninitializedySayxG_SpyxGtSiFZ",
                             reinterpret_cast<void*>(&mangled_array_allocate_uninitialized)},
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

void* resolve_swift_stdlib_mangled_impl(const char* s) {
    // 1. 具体实现精确匹配
    for (const ConcreteEntry& entry : kConcreteTable) {
        if (strcmp(s, entry.symbol) == 0) {
            return entry.fn;
        }
    }

    // 2. 仅处理 stdlib 类型前缀下的结构化元数据 / 见证符号
    StdlibPrefix prefix = StdlibPrefix::String;
    if (!identify_stdlib_prefix(s, prefix)) return nullptr;
    return resolve_structural(s, prefix);
}

size_t swift_stdlib_mangled_concrete_count() {
    return kConcreteCount;
}

} // namespace bir

extern "C" void* bir_resolve_swift_stdlib_mangled(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    // 接受可选的单个前导 '_'
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (s[0] != '$' || s[1] != 's') return nullptr;
    return bir::resolve_swift_stdlib_mangled_impl(s);
}
