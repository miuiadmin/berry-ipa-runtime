// 洁净室 Swift 5/6 ARM64 stdlib 集合、字符串字面量、Foundation NSString 双向桥接与复合 Metadata ABI：
// 覆盖 16 字节 ARM64 String 表示（x0/x1）、_builtinStringLiteral 初始化、_bridgeToObjectiveC /
// _unconditionallyBridgeFromObjectiveC、Swift.print、_allocateUninitializedArray、_assertionFailure，
// 以及 Tuple / Function / Existential / Foreign Type Metadata 规范化构造器。
#include "bir/objc.h"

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
constexpr uint64_t kSwiftArrayMagic  = 0x4249524152524159ull; // "BIRARRAY"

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

// 尾分配连续数组缓冲存储对象（首部为 SwiftHeapObject，支持 swift_retain/swift_release）
struct alignas(16) SwiftArrayStorage {
    SwiftHeapObject header;
    uint64_t        magic;
    uint64_t        count;
    uint64_t        capacity;
    const void*     element_type;
    uint64_t        element_stride;
};

static_assert(sizeof(SwiftArrayStorage) % 16u == 0u,
              "SwiftArrayStorage must preserve 16-byte element alignment");

// ============================================================================
// 第二部分：Swift 5/6 Metadata & Value Witness Table 布局与缓存
// ============================================================================

constexpr uintptr_t kMetadataKindClass       = 0x000u;
constexpr uintptr_t kMetadataKindStruct      = 0x200u;
constexpr uintptr_t kMetadataKindTuple       = 0x301u;
constexpr uintptr_t kMetadataKindFunction    = 0x302u;
constexpr uintptr_t kMetadataKindExistential = 0x303u;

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

void vwt_noop_destroy(void*, const void*) {}

void* vwt_copy_init(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_layout_size_of(meta);
    if (dest && src && sz > 0u) memcpy(dest, src, sz);
    return dest;
}

void* vwt_copy_assign(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_layout_size_of(meta);
    if (dest && src && sz > 0u) memmove(dest, src, sz);
    return dest;
}

uint32_t vwt_get_tag_sp(const void*, uint32_t, const void*) { return 0u; }
void     vwt_store_tag_sp(void*, uint32_t, uint32_t, const void*) {}

void init_vwt(SwiftValueWitnessTable& vwt, size_t size, size_t stride, uint32_t align_mask) {
    vwt.initialize_buffer_with_copy   = vwt_copy_init;
    vwt.destroy                       = vwt_noop_destroy;
    vwt.initialize_with_copy          = vwt_copy_init;
    vwt.assign_with_copy              = vwt_copy_assign;
    vwt.initialize_with_take          = vwt_copy_init;
    vwt.assign_with_take              = vwt_copy_assign;
    vwt.get_enum_tag_single_payload   = vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = align_mask & 0xFFu;
    vwt.layout.extra_inhabitant_count = 0u;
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
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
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
    return bits >= 0x10000u && (bits & 0x7u) == 0u && (bits & 0xF000000000000000ull) == 0u;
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
    if (hdr->kind == 1u && (!hdr->isa || hdr->isa->name != "NSConstantString")) {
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
    decode_swift_string(self, utf8);
    return create_live_nsstring(utf8);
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
        const auto* arr = static_cast<const SwiftArrayStorage*>(items_array);
        if (arr->magic == kSwiftArrayMagic) {
            const size_t n = (arr->count > 1024u) ? 1024u : static_cast<size_t>(arr->count);
            const size_t stride =
                (arr->element_stride > 0u && arr->element_stride <= kMaxSafeElementStride)
                    ? static_cast<size_t>(arr->element_stride)
                    : kDefaultArrayStride;
            const auto* base = reinterpret_cast<const uint8_t*>(arr + 1);
            for (size_t i = 0u; i < n; ++i) {
                if (i > 0u) line += sep;
                line += format_any_element(base + i * stride, stride);
            }
        } else {
            const auto* hdr = static_cast<const ObjcObject*>(items_array);
            if (hdr->kind == 1u) {
                extract_nsstring_utf8(items_array, line);
            }
        }
    }

    if (!term.empty() && term.back() == '\n') {
        fprintf(stderr, "[Swift.print] %s%s", line.c_str(), term.c_str());
    } else {
        fprintf(stderr, "[Swift.print] %s%s\n", line.c_str(), term.c_str());
    }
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
    const size_t payload_bytes = count * elem_stride;
    const size_t header_bytes  =
        (sizeof(SwiftArrayStorage) + elem_align - 1u) & ~(elem_align - 1u);
    const size_t total_bytes   = header_bytes + ((payload_bytes == 0u) ? 16u : payload_bytes);

    void* mem = nullptr;
    if (posix_memalign(&mem, elem_align, total_bytes) != 0 || !mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, total_bytes);

    auto* storage = static_cast<SwiftArrayStorage*>(mem);
    storage->header.metadata = swift_array_storage_metadata();
    storage->header.refcount.store(1, std::memory_order_relaxed);
    storage->magic          = kSwiftArrayMagic;
    storage->count          = static_cast<uint64_t>(count);
    storage->capacity       = static_cast<uint64_t>(count);
    storage->element_type   = element_type;
    storage->element_stride = static_cast<uint64_t>(elem_stride);

    void* elem_ptr = static_cast<uint8_t*>(mem) + header_bytes;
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
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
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
    for (size_t i = 0u; i < num_elements; ++i) {
        const void* elt_type = elements ? elements[i] : nullptr;
        size_t elt_size  = sizeof(void*);
        size_t elt_align = alignof(void*);
        SwiftTypeLayout elt_layout{};
        if (query_managed_layout_unlocked(elt_type, elt_layout)) {
            elt_size  = elt_layout.size;
            const size_t a = static_cast<size_t>(elt_layout.flags & 0xFFu) + 1u;
            if (a > 0u && a <= 64u && (a & (a - 1u)) == 0u) {
                elt_align = a;
            }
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
    rec->value_witnesses = proposed_witnesses
                               ? static_cast<const SwiftValueWitnessTable*>(proposed_witnesses)
                               : vwt;
    rec->kind         = kMetadataKindTuple;
    rec->num_elements = num_elements;
    rec->labels       = owned_labels;

    const void* addr_point = &rec->kind;
    g_tuple_meta_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    g_managed_layouts[addr_point] = {total_size, total_stride, align_mask, 0u};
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
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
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
    if (posix_memalign(&mem, kSwiftMinAlign, total_bytes) != 0 || !mem) {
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
} // namespace bir

extern "C" void* bir_resolve_swift_stdlib_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // Swift 5/6 String 字面量构造与 Foundation NSString 双向桥接
    if (strcmp(s, "$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_init_builtin_literal);
    }
    if (strcmp(s, "$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_bridge_to_objc);
    }
    if (strcmp(s, "$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ") == 0) {
        return reinterpret_cast<void*>(bir::rt_swift_string_unconditionally_bridge_from_objc);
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
