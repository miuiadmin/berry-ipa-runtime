// 洁净室 Swift 5/6 ARM64 完整运行时 ABI 垫片（libswiftCore / libswift_Concurrency 商业应用全量符号）：
// 覆盖空集合单例锚点、_swift_FORCE_LOAD_$_* 链接锚点、Box/Error/Array 值见证、
// 计数缩放 ARC / Weak / Unowned、泛型/不透明/关联/函数/元组 Metadata、动态类型转换、
// 单/多负载 Enum 布局与标签编解码、KeyPath、Continuation/Coroutine/Task 并发运行时与 CSPRNG。
#include "bir/diag.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"
#include "bir/swift_value_refcount.h"

#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" const void* bir_get_generic_metadata_for_desc(const void* description);
extern "C" const char* bir_debug_class_name_for_isa(const void* isa);
extern "C" int bir_synthetic_descriptor_layout(const void* p, size_t* size,
                                               size_t* stride, size_t* align, int* extra);
extern "C" int bir_stdlib_descriptor_layout(const void* desc, size_t* size,
                                            size_t* stride, size_t* align, int* extra);
extern "C" void bir_collect_class_vtable_export(const void* desc, uintptr_t* out, size_t count);

namespace bir {
void* bir_tuple_metadata_for_runtime_full(size_t num_elements, const void* const* elements);
extern "C" const void* bir_make_optional_metadata(const void* element_meta);
namespace {
const void* rt_swift_getTypeByMangledNameInContext(const char* type_name_start,
                                                   size_t type_name_length,
                                                   const void* context,
                                                   const void* const* generic_args);

// ============================================================================
// 第一部分：Swift 5/6 ARM64 核心对象布局与安全辅助原语
// ============================================================================

// 与 swift_runtime.cc / swift_stdlib_ext.cc / swift_collections_bridge.cc 严格一致的 16 字节头部
struct SwiftHeapObject {
    const void*          metadata;
    std::atomic<int64_t> refcount;
};

static_assert(sizeof(SwiftHeapObject) == 16u, "SwiftHeapObject must be 16 bytes");
static_assert(offsetof(SwiftHeapObject, metadata) == 0u, "metadata must be at offset 0");
static_assert(offsetof(SwiftHeapObject, refcount) == 8u, "refcount must be at offset 8");
static_assert(std::is_trivially_destructible_v<SwiftHeapObject>,
              "SwiftHeapObject must be trivially destructible for free()");

// 与 swift_runtime.cc 严格一致的 8 字节弱引用/无主引用槽
struct SwiftWeakReference {
    std::atomic<SwiftHeapObject*> ptr;
};

struct SwiftUnownedReference {
    std::atomic<void*> ptr;
};

static_assert(sizeof(SwiftWeakReference) == sizeof(void*),
              "SwiftWeakReference must be pointer-sized");
static_assert(sizeof(SwiftUnownedReference) == sizeof(void*),
              "SwiftUnownedReference must be pointer-sized");

// Swift 5/6 Metadata Kind 常量
constexpr uintptr_t kMetadataKindClass            = 0x000u;
constexpr uintptr_t kMetadataKindStruct           = 0x200u;
constexpr uintptr_t kMetadataKindEnum             = 0x201u;
constexpr uintptr_t kMetadataKindOptional         = 0x202u;
constexpr uintptr_t kMetadataKindOpaque           = 0x300u;
constexpr uintptr_t kMetadataKindTuple            = 0x301u;
constexpr uintptr_t kMetadataKindFunction         = 0x302u;
constexpr uintptr_t kMetadataKindExistential      = 0x303u;
constexpr uintptr_t kMetadataKindMetatype         = 0x304u;
constexpr uintptr_t kMetadataKindObjCClassWrapper = 0x305u;
constexpr uintptr_t kMetadataKindHeapLocalVar     = 0x400u;

constexpr size_t kMetadataStateComplete = 0u;

// 永生对象引用计数哨兵：避免 swift_retain/swift_release 将静态单例或正在析构对象减至 0 触发 free()
constexpr int64_t kImmortalRefcount  = (1ll << 50);
constexpr int64_t kImmortalThreshold = (1ll << 48);

// Swift 5/6 BridgeObject 高位标记位
constexpr uint64_t kBridgeObjBitSmall    = 1ull << 61;
constexpr uint64_t kBridgeObjBitCocoa    = 1ull << 62;
constexpr uint64_t kBridgeObjBitImmortal = 1ull << 63;
constexpr uint64_t kBridgeObjPtrMask     = 0x0000FFFFFFFFFFFFull;

// DynamicCast 标志位（对齐 Swift Casting.h）
constexpr size_t kCastFlagUnconditional    = 0x1u;
constexpr size_t kCastFlagTakeOnSuccess    = 0x2u;
constexpr size_t kCastFlagDestroyOnFailure = 0x4u;

constexpr size_t   kSwiftDefaultAlign  = 16u;
constexpr size_t   kSwiftMaxAlign      = 1u << 16; // 64 KiB 对齐上限
constexpr size_t   kSwiftMaxAllocBytes = 1u << 28; // 256 MiB 安全上限
constexpr uint64_t kSwiftErrorMagic    = 0x4249524552524F52ull; // "BIRERROR"
constexpr uint64_t kSwiftKeyPathMagic  = 0x4249524B50415448ull; // "BIRKPATH"
constexpr uint64_t kSwiftBoxMetaMagic  = 0x424952424F584D54ull; // "BIRBOXMT"

struct SwiftMetadataResponse {
    const void* value;
    size_t      state;
};

static_assert(sizeof(SwiftMetadataResponse) == 2u * sizeof(void*),
              "SwiftMetadataResponse must return in (x0, x1)");

struct SwiftMetadataDependency {
    const void* metadata;
    size_t      requirement;
};

static_assert(sizeof(SwiftMetadataDependency) == 2u * sizeof(void*),
              "SwiftMetadataDependency must return in (x0, x1)");

struct SwiftBoxPair {
    SwiftHeapObject* object;
    void*            buffer;
};

static_assert(sizeof(SwiftBoxPair) == 2u * sizeof(void*),
              "SwiftBoxPair must return in (x0, x1)");

struct SwiftOffsetPair {
    size_t first;
    size_t second;
};

static_assert(sizeof(SwiftOffsetPair) == 2u * sizeof(size_t),
              "SwiftOffsetPair must return in (x0, x1)");

struct SwiftErrorValueResult {
    const void* value;
    const void* type;
    const void* error_conformance;
};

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
    // Swift ABI 在 layout 之后还有 3 个 enum 相关 witness：
    uint32_t (*get_enum_tag)(const void*, const void*);
    void     (*destructive_project_enum_data)(void*, const void*);
    void     (*destructive_inject_enum_tag)(void*, uint32_t, const void*);
};

struct alignas(16) SwiftFullMetadata {
    const SwiftValueWitnessTable* value_witnesses; // 位于 address point 之前 -8 字节
    uintptr_t                     kind;            // Metadata* address point
    const void*                   descriptor;
    const void*                   generic_arg0;
    uint32_t                      flags;
    uint32_t                      reserved;
    // Swift ABI 扩展区：metadata 地址点 = 结构内 0x08，故 abi_extra[0] = metadata+0x20。
    // 泛型实参元数据在 metadata+0x50（abi_extra+0x30）；字段偏移向量位置由类描述符给出。
    uint8_t                       abi_extra[0x100];
    SwiftValueWitnessTable        owned_vwt;
};
static_assert(offsetof(SwiftFullMetadata, abi_extra) == 0x28u,
              "abi_extra must start at metadata + 0x20");

struct alignas(16) SwiftMetatypeMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;          // kMetadataKindMetatype
    const void*                   instance_type; // +8: Swift ABI MetatypeMetadata::InstanceType
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftFunctionMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;        // kMetadataKindFunction
    size_t                        flags;       // +8: FunctionTypeFlags
    const void*                   result_type; // +16: ResultType
    const void*                   params[4];   // +24: 最多内联 4 个参数类型指针
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftBoxMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind; // kMetadataKindHeapLocalVar
    uint64_t                      magic;
    const void*                   element_type;
    size_t                        value_offset;
    size_t                        value_size;
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftErrorObject {
    SwiftHeapObject header;
    uint64_t        magic;
    const void*     type;
    const void*     error_conformance;
    size_t          value_offset;
    size_t          value_size;
    uint64_t        reserved;
};

static_assert(sizeof(SwiftErrorObject) % 16u == 0u,
              "SwiftErrorObject must preserve 16-byte alignment");

struct alignas(16) SwiftKeyPathObject {
    SwiftHeapObject header;
    uint64_t        magic;
    const void*     pattern;
    const void*     arguments;
    size_t          byte_offset;
    uint64_t        has_offset;
};

struct SwiftWitnessTableRecord {
    static constexpr size_t kSlotCount = 32u;
    const void* slots[kSlotCount]{};
};

struct SwiftEnumLayoutInfo {
    size_t   payload_size      = 0u;
    size_t   extra_tag_bytes   = 0u;
    uint32_t extra_inhabitants = 0u;
    uint32_t empty_cases       = 0u;
    uint32_t payload_cases     = 0u;
    size_t   total_size        = 0u;
    size_t   total_stride      = 1u;
    size_t   alignment         = 1u;
};

struct SwiftEmptyCollectionStorage {
    SwiftHeapObject header;
    uint64_t        zero_payload[16]; // 128 字节零初始化（count=0, capacity=0, scale=0 等）
};

static_assert(offsetof(SwiftEmptyCollectionStorage, header) == 0u,
              "Empty storage must start with SwiftHeapObject");

// ============================================================================
// 第二部分：静态单例、Force-Load 锚点与全局状态表
// ============================================================================

static uintptr_t g_swift_force_load_anchor        = 0u;
static uint64_t  g_swift_async_extended_fp_flags  = 0u;

alignas(16) static SwiftEmptyCollectionStorage g_empty_array_storage{};
alignas(16) static SwiftEmptyCollectionStorage g_empty_dictionary_singleton{};
alignas(16) static SwiftEmptyCollectionStorage g_empty_set_singleton{};

std::mutex                                          g_full_meta_mu;
std::unordered_set<const void*>                     g_managed_metadata;
std::unordered_map<const void*, const void*>        g_class_superclass;
std::unordered_map<const void*, SwiftFullMetadata*> g_singleton_metadata;
std::unordered_map<const void*, const void*> g_singleton_class_metadata_ptrs;
std::unordered_map<const void*, const void*>        g_metatype_metadata;
std::unordered_map<std::string, const void*>        g_opaque_metadata;
std::unordered_map<std::string, const void*>        g_opaque_conformances;
std::unordered_map<std::string, const void*>        g_assoc_type_cache;
std::unordered_map<std::string, const void*>        g_assoc_conf_cache;
std::unordered_map<std::string, const void*>        g_mangled_type_cache;
std::unordered_map<std::string, const void*>        g_func_meta_cache;
std::unordered_map<const void*, SwiftEnumLayoutInfo> g_enum_layouts;
std::unordered_map<const void*, SwiftBoxMetadataRecord*> g_box_meta_cache;
std::unordered_map<const void*, SwiftKeyPathObject*> g_keypath_cache;

std::mutex                                          g_arc_state_mu;
std::unordered_map<const void*, int64_t>            g_unowned_counts;
std::unordered_set<const void*>                     g_deallocating_objects;

struct SwiftContinuationState {
    void*  context   = nullptr;
    size_t flags     = 0u;
    bool   resumed   = false;
    bool   has_error = false;
    void*  error_obj = nullptr;
};

struct SwiftCancellationHandlerNode {
    SwiftCancellationHandlerNode* next = nullptr;
    void (*handler)(void*)             = nullptr;
    void* context                      = nullptr;
};

std::mutex                                           g_concurrency_mu;
std::unordered_map<void*, SwiftContinuationState>    g_continuations;
std::unordered_set<SwiftCancellationHandlerNode*>    g_live_cancel_handlers;
// 使用平凡指针 thread_local，避免 Android Bionic 下非平凡 TLS 析构依赖
thread_local SwiftCancellationHandlerNode*           g_tls_cancel_head = nullptr;
thread_local void*                                   g_tls_executor_id = nullptr;

// ============================================================================
// 第三部分：通用工具函数（指针合法性、对齐、Value Witness 读取）
// ============================================================================

inline bool is_valid_user_ptr(const void* p) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    if (addr < 0x10000u) return false;
    if ((addr & (1ull << 63)) == 0u) return true;
    // Android scudo 堆指针带 top-byte 0xB4（bit63 置位），属于合法对象指针。
    return (addr >> 56) == 0xB4u && (addr & 0x7u) == 0u;
}

inline bool is_tagged_or_null(const void* p) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(p);
    if (bits == 0u) return true;
    if ((bits >> 56) == 0xB4u) return (bits & 0x7u) != 0u;
    return (bits & (1ull << 63)) != 0u || (bits & 0x7u) != 0u;
}

inline bool is_static_singleton(const void* p) {
    return p == &g_empty_array_storage ||
           p == &g_empty_dictionary_singleton ||
           p == &g_empty_set_singleton;
}

inline size_t align_up(size_t value, size_t alignment) {
    if (alignment <= 1u) return value;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

size_t sanitize_align_from_mask(size_t align_mask) {
    if (align_mask == 0u || align_mask == ~static_cast<size_t>(0)) {
        return kSwiftDefaultAlign;
    }
    if (align_mask >= kSwiftMaxAlign) {
        return kSwiftDefaultAlign;
    }
    const size_t desired = align_mask + 1u;
    size_t pow2 = sizeof(void*);
    while (pow2 < desired && pow2 < kSwiftMaxAlign) {
        pow2 <<= 1u;
    }
    return pow2;
}

size_t sanitize_element_align_from_flags(uint32_t flags) {
    const size_t raw = static_cast<size_t>(flags & 0xFFu) + 1u;
    if (raw == 0u || (raw & (raw - 1u)) != 0u || raw > 64u) {
        return alignof(void*);
    }
    return raw;
}

void append_raw_u64(std::string& out, uint64_t v) {
    out.append(reinterpret_cast<const char*>(&v), sizeof(v));
}

#if defined(__ANDROID__) || defined(__linux__)
bool pointer_readable(const void* p) {
    if (!p) return false;
    uintptr_t a = reinterpret_cast<uintptr_t>(p);
    if ((a >> 56) != 0u) a &= 0x00FFFFFFFFFFFFFFull;
    if (a < 0x1000u) return false;
    struct Range { uintptr_t lo, hi; };
    static std::mutex mu;
    static std::vector<Range> ranges;
    static bool loaded = false;
    auto contains = [&a](const std::vector<Range>& rs) {
        for (const auto& r : rs) {
            if (a >= r.lo && a < r.hi) return true;
        }
        return false;
    };
    for (;;) {
        bool need_reload = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!loaded) {
                loaded = true;
                FILE* f = fopen("/proc/self/maps", "r");
                if (f) {
                    char line[512];
                    while (fgets(line, sizeof(line), f)) {
                        unsigned long lo = 0, hi = 0;
                        char perms[8] = {};
                        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && perms[0] == 'r') {
                            ranges.push_back({static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi)});
                        }
                    }
                    fclose(f);
                }
            }
            if (contains(ranges)) return true;
            need_reload = true;
        }
        if (!need_reload) break;
        // 映射可能在上次缓存后新增（如 scudo 堆区）：刷新一次再判断
        std::vector<Range> fresh;
        FILE* f = fopen("/proc/self/maps", "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                unsigned long lo = 0, hi = 0;
                char perms[8] = {};
                if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && perms[0] == 'r') {
                    fresh.push_back({static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi)});
                }
            }
            fclose(f);
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            ranges.swap(fresh);
        }
        std::lock_guard<std::mutex> lk(mu);
        if (contains(ranges)) return true;
        break;
    }
    return false;
}

#else
bool pointer_readable(const void* p) {
    return p != nullptr && reinterpret_cast<uintptr_t>(p) >= 0x1000u;
}
#endif

// 静态 Swift 值类型元数据索引（struct/enum）：从已映射 __DATA,__const 节中扫描
// kind+descriptor 记录，避免对非泛型值类型重新推导布局而与编译器静态 VWT 不一致。
struct StaticMetaSectionRange {
    uintptr_t start;
    size_t    size;
};
std::mutex g_static_meta_sections_mu;
std::vector<StaticMetaSectionRange> g_static_meta_sections;
std::unordered_map<const void*, const void*> g_static_desc_to_meta;
bool g_static_meta_scanned = false;

const void* static_value_metadata_for_descriptor_locked(const void* descriptor) {
    if (!descriptor) return nullptr;
    if (!g_static_meta_scanned) {
        for (const auto& r : g_static_meta_sections) {
            if (!r.start || r.size < 24u) continue;
            uintptr_t a = (r.start + 7u) & ~static_cast<uintptr_t>(7u);
            const uintptr_t end = r.start + r.size;
            for (; a + 16u <= end; a += 8u) {
                uint64_t kind = 0u;
                memcpy(&kind, reinterpret_cast<const void*>(a), sizeof(kind));
                if (kind != kMetadataKindStruct && kind != kMetadataKindEnum) continue;
                uintptr_t desc = 0u;
                memcpy(&desc, reinterpret_cast<const void*>(a + 8u), sizeof(desc));
                if (!desc || !bir_diag_is_module_address(reinterpret_cast<const void*>(desc))) continue;
                if (!pointer_readable(reinterpret_cast<const void*>(desc + 0x1cu))) continue;
                uint32_t df = 0u;
                memcpy(&df, reinterpret_cast<const void*>(desc), sizeof(df));
                const uint32_t dk = df & 0x1Fu;
                if (dk != 0x11u && dk != 0x12u) continue;
                uintptr_t vwt = 0u;
                memcpy(&vwt, reinterpret_cast<const void*>(a - 8u), sizeof(vwt));
                if (vwt < 0x10000u || !pointer_readable(reinterpret_cast<const void*>(vwt + 0x58u))) continue;
                uint64_t vsize = 0u, vstride = 0u;
                memcpy(&vsize, reinterpret_cast<const void*>(vwt + 0x40u), sizeof(vsize));
                memcpy(&vstride, reinterpret_cast<const void*>(vwt + 0x48u), sizeof(vstride));
                if (vsize > 65536u || vstride < vsize || vstride > 131072u) continue;
                g_static_desc_to_meta[reinterpret_cast<const void*>(desc)] = reinterpret_cast<const void*>(a);
            }
        }
        g_static_meta_scanned = true;
    }
    auto it = g_static_desc_to_meta.find(descriptor);
    return (it == g_static_desc_to_meta.end()) ? nullptr : it->second;
}

const void* static_value_metadata_for_descriptor(const void* descriptor) {
    if (!descriptor) return nullptr;
    std::lock_guard<std::mutex> lk(g_static_meta_sections_mu);
    return static_value_metadata_for_descriptor_locked(descriptor);
}

extern "C" void bir_register_static_metadata_section(uintptr_t start, size_t size) {
    if (!start || size < 16u) return;
    std::lock_guard<std::mutex> lk(g_static_meta_sections_mu);
    for (const auto& r : g_static_meta_sections) {
        if (r.start == start && r.size == size) return;
    }
    g_static_meta_sections.push_back({start, size});
    g_static_meta_scanned = false;
}

bool static_vwt_layout_for_descriptor(const void* descriptor, size_t& osz, size_t& oal, bool& extra) {
    const void* sm = static_value_metadata_for_descriptor(descriptor);
    if (!sm) return false;
    const uintptr_t* vwt = reinterpret_cast<const uintptr_t* const*>(sm)[-1];
    if (!vwt || !pointer_readable(vwt)) return false;
    const uint8_t* vb = reinterpret_cast<const uint8_t*>(vwt);
    uint64_t vsize = 0u, vstride = 0u;
    uint32_t vflags = 0u, vextra = 0u;
    memcpy(&vsize, vb + 0x40u, sizeof(vsize));
    memcpy(&vstride, vb + 0x48u, sizeof(vstride));
    memcpy(&vflags, vb + 0x50u, sizeof(vflags));
    memcpy(&vextra, vb + 0x54u, sizeof(vextra));
    if (vsize == 0u || vsize > 65536u) return false;
    size_t al = static_cast<size_t>(vflags & 0xFFu) + 1u;
    if (al == 0u || (al & (al - 1u)) != 0u || al > 64u) al = 8u;
    osz = static_cast<size_t>(vsize);
    oal = al;
    extra = (vextra != 0u);
    return true;
}



const SwiftValueWitnessTable* try_get_vwt(const void* meta) {
    if (!is_valid_user_ptr(meta)) return nullptr;
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    if (!is_valid_user_ptr(vwt)) return nullptr;
    if (vwt->layout.size > kSwiftMaxAllocBytes || vwt->layout.stride > kSwiftMaxAllocBytes) {
        return nullptr;
    }
    return vwt;
}

void read_type_layout_from_metadata(const void* meta,
                                    size_t& out_size,
                                    size_t& out_stride,
                                    size_t& out_align,
                                    uint32_t& out_xi) {
    out_size   = sizeof(void*);
    out_stride = sizeof(void*);
    out_align  = alignof(void*);
    out_xi     = 0u;
    const SwiftValueWitnessTable* vwt = try_get_vwt(meta);
    if (!vwt) return;
    out_size   = vwt->layout.size;
    out_stride = (vwt->layout.stride == 0u && vwt->layout.size > 0u)
                     ? vwt->layout.size
                     : vwt->layout.stride;
    out_align  = sanitize_element_align_from_flags(vwt->layout.flags);
    out_xi     = vwt->layout.extra_inhabitant_count;
}

void read_type_layout_ptr(const void* layout_ptr,
                          size_t& out_size,
                          size_t& out_stride,
                          size_t& out_align,
                          uint32_t& out_xi,
                          uint32_t& out_flags) {
    out_size   = sizeof(void*);
    out_stride = sizeof(void*);
    out_align  = alignof(void*);
    out_xi     = 0u;
    out_flags  = static_cast<uint32_t>(alignof(void*) - 1u);
    if (!is_valid_user_ptr(layout_ptr)) return;

    const auto* tl = static_cast<const SwiftTypeLayout*>(layout_ptr);
    if (tl->size <= kSwiftMaxAllocBytes) {
        out_size = tl->size;
    }
    if (tl->stride <= kSwiftMaxAllocBytes) {
        out_stride = (tl->stride == 0u && out_size > 0u) ? out_size : tl->stride;
    } else {
        out_stride = out_size;
    }
    out_align = sanitize_element_align_from_flags(tl->flags);
    out_xi    = tl->extra_inhabitant_count;
    out_flags = tl->flags;
}

// 默认 Value Witness Table 回调
size_t vwt_size_of(const void* meta) {
    const SwiftValueWitnessTable* vwt = try_get_vwt(meta);
    return vwt ? vwt->layout.size : sizeof(void*);
}

void vwt_noop_destroy(void*, const void*) {}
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
    const size_t sz = vwt_size_of(meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* vwt_copy_assign(void* dest, void* src, const void* meta) {
    if (!dest || !src || dest == src) return dest;
    const size_t sz = vwt_size_of(meta);
    if (meta) swift_refcount::release_value(dest, meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}

void* vwt_copy_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = vwt_size_of(meta);
        if (sz > 0u && dest != src) memcpy(dest, src, sz);
    }
    return dest;
}

void* vwt_assign_take(void* dest, void* src, const void* meta) {
    if (dest && src) {
        const size_t sz = vwt_size_of(meta);
        if (sz > 0u && dest != src) memmove(dest, src, sz);
    }
    return dest;
}

static void* fn_vwt_copy_log(char op, void* dest, void* src, const void* meta) {
    unsigned long long v0 = 0, v1 = 0;
    if (src) {
        memcpy(&v0, src, 8);
        memcpy(&v1, reinterpret_cast<const unsigned char*>(src) + 8, 8);
    }
    void* ra = __builtin_return_address(0);
    bir_diag_log(BIR_DIAG_INFO, "fnvwt",
                 "op=%c meta=%p dst=%p src=%p v0=%llx v1=%llx ra=%p",
                 op, meta, dest, src, v0, v1, ra);
    if (!dest || !src) return dest;
    const size_t sz = vwt_size_of(meta);
    if (dest == src) return dest;
    if (op == 'A' && meta) swift_refcount::release_value(dest, meta);
    if (sz > 0u) memcpy(dest, src, sz);
    if (meta) swift_refcount::retain_value(dest, meta);
    return dest;
}
static void* fn_vwt_init_copy(void* dest, void* src, const void* meta) {
    return fn_vwt_copy_log('I', dest, src, meta);
}
static void* fn_vwt_assign_copy(void* dest, void* src, const void* meta) {
    return fn_vwt_copy_log('A', dest, src, meta);
}
static void* fn_vwt_buffer_copy(void* dest, void* src, const void* meta) {
    void* r = fn_vwt_copy_log('B', dest, src, meta);
    return r;
}

uint32_t vwt_get_tag_sp(const void* value, uint32_t num_extra, const void* meta) {
    if (!value || !meta) return 0u;
    const uintptr_t kind = *reinterpret_cast<const uintptr_t*>(meta);
    const void* vwt = reinterpret_cast<const void* const*>(meta)[-1];
    if (!vwt) return 0u;
    const SwiftTypeLayout* lay = reinterpret_cast<const SwiftTypeLayout*>(
        static_cast<const uint8_t*>(vwt) + 0x40u);
    const uint32_t ex = lay->extra_inhabitant_count;
    const size_t sz = lay->size;
    (void)num_extra;
    // 单负载 Optional 用负载类型的额外居民检测 nil（对象/数组/字典/集合/存在类型等零值模式）
    if (ex > 0u && (kind == kMetadataKindClass || kind == 0x302u || kind == 0x303u ||
                    (kind == kMetadataKindStruct && sz == 8u))) {
        uintptr_t v = 0u;
        memcpy(&v, value, (sz < sizeof(v)) ? sz : sizeof(v));
        return (v == 0u) ? 1u : 0u;
    }
    if (kind == kMetadataKindEnum && ex > 0u) {
        const uintptr_t v = *reinterpret_cast<const uintptr_t*>(value);
        if (v == 0xF000000000000007ull) return 1u;
    }
    return 0u;
}
void vwt_store_tag_sp(void* value, uint32_t tag, uint32_t num_extra, const void* meta) {
    if (!value || !meta) return;
    const uintptr_t kind = *reinterpret_cast<const uintptr_t*>(meta);
    const void* vwt = reinterpret_cast<const void* const*>(meta)[-1];
    if (!vwt) return;
    const SwiftTypeLayout* lay = reinterpret_cast<const SwiftTypeLayout*>(
        static_cast<const uint8_t*>(vwt) + 0x40u);
    const uint32_t ex = lay->extra_inhabitant_count;
    const size_t sz = lay->size;
    (void)num_extra;
    if (tag == 0u) {
        if (ex == 0u && sz > 0u && sz <= 4096u) {
            static_cast<uint8_t*>(value)[sz] = 0u;
        }
        return;
    }
    if (ex > 0u && (kind == kMetadataKindClass || kind == 0x302u || kind == 0x303u ||
                    (kind == kMetadataKindStruct && sz == 8u))) {
        const uint64_t v = static_cast<uint64_t>(tag - 1u);
        memcpy(value, &v, (sz < sizeof(v)) ? sz : sizeof(v));
    } else if (kind == kMetadataKindEnum && ex > 0u) {
        if (tag == 1u) {
            memset(value, 0, (sz <= 64u) ? sz : 64u);
        } else {
            const uint64_t nilpat = 0xF000000000000007ull;
            memcpy(value, &nilpat, (sz < sizeof(nilpat)) ? sz : sizeof(nilpat));
        }
    }
}

uint32_t vwt_get_enum_tag_default(const void*, const void*) { return 0u; }
void vwt_destructive_project_enum_data_default(void*, const void*) {}
void vwt_destructive_inject_enum_tag_default(void*, uint32_t, const void*) {}

void init_default_vwt(SwiftValueWitnessTable& vwt,
                      size_t size,
                      size_t stride,
                      uint32_t align_mask,
                      uint32_t extra_inhabitants = 0u) {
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
    vwt.layout.extra_inhabitant_count = extra_inhabitants;
    vwt.get_enum_tag                  = vwt_get_enum_tag_default;
    vwt.destructive_project_enum_data = vwt_destructive_project_enum_data_default;
    vwt.destructive_inject_enum_tag   = vwt_destructive_inject_enum_tag_default;
}

SwiftFullMetadata* alloc_managed_full_metadata(uintptr_t kind,
                                               const void* descriptor,
                                               const void* arg0,
                                               size_t size,
                                               size_t stride,
                                               uint32_t align_mask,
                                               size_t extra_tail_bytes = 0u) {
    const size_t safe_tail = (extra_tail_bytes <= (1u << 20)) ? extra_tail_bytes : 0u;
    const size_t total     = align_up(sizeof(SwiftFullMetadata) + safe_tail, kSwiftDefaultAlign);
    void* mem = nullptr;
    mem = bir::low_alloc(total, kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, total);
    auto* full = static_cast<SwiftFullMetadata*>(mem);
    init_default_vwt(full->owned_vwt, size, stride, align_mask);
    full->value_witnesses = &full->owned_vwt;
    full->kind            = kind;
    full->descriptor      = descriptor;
    full->generic_arg0    = arg0;
    *reinterpret_cast<const void**>(full->abi_extra + 0x30u) = arg0;
    if (reinterpret_cast<uintptr_t>(full) < 0x200002000ull) {
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                     "early alloc full=%p addr=%p kind=%llx vwt=%p arg0=%p",
                     full, &full->kind, (unsigned long long)kind,
                     (void*)full->value_witnesses, arg0);
    }
    return full;
}

// ObjC 类引用（Swift mangling So<len>NameC）转 Swift 可用的 ObjCClassWrapperMetadata。
// 返回结构：地址点 kind=0x305，[addr_point+8]=ObjcClass*，addr_point-8=VWT（size 8）。
std::mutex g_objc_wrapper_meta_mu;
std::unordered_map<const void*, const void*> g_objc_wrapper_meta_cache;
const void* swift_metadata_wrapper_for_objc_class(void* cls) {
    if (!cls) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_objc_wrapper_meta_mu);
        auto it = g_objc_wrapper_meta_cache.find(cls);
        if (it != g_objc_wrapper_meta_cache.end()) return it->second;
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindObjCClassWrapper, nullptr, nullptr,
        sizeof(void*), sizeof(void*), static_cast<uint32_t>(alignof(void*) - 1u), 0x40u);
    if (!full) return nullptr;
    full->kind = kMetadataKindObjCClassWrapper;
    full->descriptor = cls;              // ObjCClassWrapperMetadata::Class (+8)
    full->owned_vwt.layout.extra_inhabitant_count = 0xFFFFu;
    const void* addr = &full->kind;
    {
        std::lock_guard<std::mutex> lk(g_objc_wrapper_meta_mu);
        g_objc_wrapper_meta_cache[cls] = addr;
    }
    {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        g_managed_metadata.insert(addr);
    }
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "objc wrapper meta=%p cls=%p", addr, cls);
    return addr;
}

const void* swift_metadata_wrapper_for_objc_class_name(const char* name) {
    if (!name || !name[0]) return nullptr;
    void* cls = bir::objc_get_class(name);
    if (!cls) return nullptr;
    return swift_metadata_wrapper_for_objc_class(cls);
}

// 静态内置 Metadata 与单例初始化
const void* builtin_singleton_metadata(size_t slot_index) {
    static SwiftFullMetadata s_metas[4]{};
    static std::once_flag    s_once;
    std::call_once(s_once, []() {
        for (size_t i = 0u; i < 4u; ++i) {
            init_default_vwt(s_metas[i].owned_vwt,
                             sizeof(void*),
                             sizeof(void*),
                             static_cast<uint32_t>(alignof(void*) - 1u),
                             0xFFFFu);
            s_metas[i].value_witnesses = &s_metas[i].owned_vwt;
            s_metas[i].kind            = kMetadataKindClass;
        }
    });
    return &s_metas[slot_index & 3u].kind;
}

void ensure_empty_singletons_initialized() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        g_empty_array_storage.header.metadata = builtin_singleton_metadata(0u);
        g_empty_array_storage.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_array_storage.zero_payload, 0, sizeof(g_empty_array_storage.zero_payload));

        g_empty_dictionary_singleton.header.metadata = builtin_singleton_metadata(1u);
        g_empty_dictionary_singleton.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_dictionary_singleton.zero_payload, 0, sizeof(g_empty_dictionary_singleton.zero_payload));

        g_empty_set_singleton.header.metadata = builtin_singleton_metadata(2u);
        g_empty_set_singleton.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_set_singleton.zero_payload, 0, sizeof(g_empty_set_singleton.zero_payload));
    });
}

void* empty_array_storage_addr() {
    ensure_empty_singletons_initialized();
    return &g_empty_array_storage;
}

void* empty_dictionary_storage_addr() {
    ensure_empty_singletons_initialized();
    return &g_empty_dictionary_singleton;
}

// ============================================================================
// 第四部分：内部 ARC 帮助函数（兼容 SwiftHeapObject 与 ObjC 桥接对象）
// ============================================================================

bool is_object_deallocating(const void* obj) {
    if (!obj) return true;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    return g_deallocating_objects.count(obj) != 0u;
}

void release_heap_object_n(SwiftHeapObject* obj, int64_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    const int64_t cur = obj->refcount.load(std::memory_order_acquire);
    if (cur >= kImmortalThreshold) return;
    const int64_t prev = obj->refcount.fetch_sub(n, std::memory_order_acq_rel);
    if (prev <= n) {
        {
            std::lock_guard<std::mutex> lk(g_arc_state_mu);
            g_deallocating_objects.erase(obj);
            g_unowned_counts.erase(obj);
        }
        bir::low_free(obj);
    }
}

void retain_heap_object_n(SwiftHeapObject* obj, int64_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    const int64_t cur = obj->refcount.load(std::memory_order_acquire);
    if (cur >= kImmortalThreshold) return;
    obj->refcount.fetch_add(n, std::memory_order_relaxed);
}

void retain_objc_object_n(void* obj, int64_t n) {
    if (!obj || n <= 0) return;
    auto fn = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
    if (!fn) return;
    for (int64_t i = 0; i < n; ++i) fn(obj);
}

void release_objc_object_n(void* obj, int64_t n) {
    if (!obj || n <= 0) return;
    auto fn = reinterpret_cast<void (*)(void*)>(bir_resolve_objc_symbol("objc_release"));
    if (!fn) return;
    for (int64_t i = 0; i < n; ++i) fn(obj);
}

// 区分 SwiftHeapObject 与 ObjC 堆对象（objc_runtime.cc 注册类 hdr.refcount == 1000000）
bool looks_like_objc_class(const void* cls_ptr) {
    if (!is_valid_user_ptr(cls_ptr)) return false;
    {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        if (g_managed_metadata.count(cls_ptr) != 0u) return false;
    }
    // guest Swift/ObjC 类原始 metadata、运行时 ObjcClass 包装类均已在 objc 运行时登记
    if (objc_class_from_pointer(const_cast<void*>(cls_ptr)) != nullptr) return true;
    // 合成 ObjCClassWrapperMetadata（kind 0x305）
    const uintptr_t first_word = *static_cast<const uintptr_t*>(cls_ptr);
    if (first_word == kMetadataKindObjCClassWrapper) return true;
    const auto* obj = static_cast<const ObjcObject*>(cls_ptr);
    return is_valid_user_ptr(obj->isa) && obj->refcount == 1000000;
}

bool looks_like_objc_instance(const void* obj_ptr) {
    if (!is_valid_user_ptr(obj_ptr)) return false;
    const auto* hdr = static_cast<const ObjcObject*>(obj_ptr);
    ObjcClass* cls = objc_class_from_isa(hdr->isa);
    if (!cls) return false;
    if (cls->guest_layout) {
        // guest Swift/ObjC 类既可能由 objc_alloc_object 分配（guest 对象），
        // 也可能由 swift_allocObject 分配（Swift 原生堆对象）；以旁路登记表区分。
        return bir_objc_is_tracked_guest_object(obj_ptr) != 0;
    }
    return true;
}

// ============================================================================
// 第五部分：Heap / Box / Error / Array Value Witness 实现
// ============================================================================

const SwiftBoxMetadataRecord* get_or_create_box_metadata(const void* elem_type,
                                                         size_t value_offset,
                                                         size_t value_size) {
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_box_meta_cache.find(elem_type);
    if (it != g_box_meta_cache.end()) {
        return it->second;
    }
    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftBoxMetadataRecord), kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftBoxMetadataRecord));
    auto* rec = static_cast<SwiftBoxMetadataRecord*>(mem);
    init_default_vwt(rec->owned_vwt,
                     sizeof(void*),
                     sizeof(void*),
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindHeapLocalVar;
    rec->magic           = kSwiftBoxMetaMagic;
    rec->element_type    = elem_type;
    rec->value_offset    = value_offset;
    rec->value_size      = value_size;
    g_managed_metadata.insert(&rec->kind);
    g_box_meta_cache[elem_type] = rec;
    return rec;
}

SwiftBoxPair alloc_box_internal(const void* type, size_t align_mask_hint) {
    size_t   val_size   = 64u;
    size_t   val_stride = 64u;
    size_t   val_align  = kSwiftDefaultAlign;
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
        if (val_size == 0u) val_size = 1u;
    }
    if (align_mask_hint != 0u && align_mask_hint < kSwiftMaxAlign) {
        const size_t hint_align = sanitize_align_from_mask(align_mask_hint);
        if (hint_align > val_align) val_align = hint_align;
    }
    if (val_align < alignof(void*)) val_align = alignof(void*);

    const size_t val_offset  = align_up(sizeof(SwiftHeapObject), val_align);
    const size_t alloc_align = (val_align < kSwiftDefaultAlign) ? kSwiftDefaultAlign : val_align;
    const size_t total_size  = align_up(val_offset + val_size, alloc_align);

    void* mem = nullptr;
    mem = bir::low_alloc(total_size, alloc_align);
    if (!mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, total_size);

    const SwiftBoxMetadataRecord* box_meta =
        get_or_create_box_metadata(type, val_offset, val_size);
    auto* obj = static_cast<SwiftHeapObject*>(mem);
    obj->metadata = box_meta ? static_cast<const void*>(&box_meta->kind)
                             : builtin_singleton_metadata(3u);
    obj->refcount.store(1, std::memory_order_relaxed);
    void* buf = static_cast<uint8_t*>(mem) + val_offset;
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                 "allocbox obj=%p buf=%p type=%p vwoff=%zu valsize=%zu ra=%p",
                 obj, buf, type, val_offset, val_size, __builtin_return_address(0));
    return {obj, buf};
}

SwiftBoxPair rt_swift_allocBox(const void* type) {
    return alloc_box_internal(type, 0u);
}

void* rt_swift_projectBox(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return nullptr;
    size_t val_offset = sizeof(SwiftHeapObject);
    if (is_valid_user_ptr(obj->metadata)) {
        const auto* rec = reinterpret_cast<const SwiftBoxMetadataRecord*>(
            static_cast<const uint8_t*>(obj->metadata) -
            offsetof(SwiftBoxMetadataRecord, kind));
        bool managed = false;
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            managed = (g_managed_metadata.count(obj->metadata) != 0u);
        }
        if (managed && rec->magic == kSwiftBoxMetaMagic && rec->value_offset >= sizeof(SwiftHeapObject)) {
            val_offset = rec->value_offset;
        }
    }
    return reinterpret_cast<uint8_t*>(obj) + val_offset;
}

void rt_swift_deallocBox(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.erase(obj);
        g_unowned_counts.erase(obj);
    }
    bir::low_free(obj);
}

SwiftBoxPair rt_swift_makeBoxUnique(void* buffer, const void* type, size_t align_mask) {
    if (!buffer) {
        return alloc_box_internal(type, align_mask);
    }
    auto** box_slot = reinterpret_cast<SwiftHeapObject**>(buffer);
    SwiftHeapObject* old_box = *box_slot;
    if (!old_box || is_tagged_or_null(old_box)) {
        SwiftBoxPair fresh = alloc_box_internal(type, align_mask);
        *box_slot = fresh.object;
        return fresh;
    }

    size_t   val_size   = sizeof(void*);
    size_t   val_stride = sizeof(void*);
    size_t   val_align  = alignof(void*);
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
    }
    if (align_mask != 0u && align_mask < kSwiftMaxAlign) {
        const size_t hint_align = sanitize_align_from_mask(align_mask);
        if (hint_align > val_align) val_align = hint_align;
    }
    const size_t val_offset = align_up(sizeof(SwiftHeapObject), val_align);
    void* old_buf = reinterpret_cast<uint8_t*>(old_box) + val_offset;

    if (!is_static_singleton(old_box) &&
        old_box->refcount.load(std::memory_order_acquire) == 1) {
        return {old_box, old_buf};
    }

    SwiftBoxPair fresh = alloc_box_internal(type, align_mask);
    if (!fresh.object || !fresh.buffer) {
        return {old_box, old_buf};
    }

    const SwiftValueWitnessTable* vwt = try_get_vwt(type);
    if (vwt && vwt->initialize_with_copy) {
        vwt->initialize_with_copy(fresh.buffer, old_buf, type);
    } else if (val_size > 0u) {
        memcpy(fresh.buffer, old_buf, val_size);
    }

    release_heap_object_n(old_box, 1);
    *box_slot = fresh.object;
    return fresh;
}

SwiftBoxPair rt_swift_allocError(const void* type,
                                 const void* error_conformance,
                                 void* initial_value,
                                 bool is_take) {
    size_t   val_size   = 32u;
    size_t   val_stride = 32u;
    size_t   val_align  = kSwiftDefaultAlign;
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
        if (val_size == 0u) val_size = 1u;
    }
    const size_t val_offset  = align_up(sizeof(SwiftErrorObject), val_align);
    const size_t alloc_align = (val_align < kSwiftDefaultAlign) ? kSwiftDefaultAlign : val_align;
    const size_t total_size  = align_up(val_offset + val_size, alloc_align);

    void* mem = nullptr;
    mem = bir::low_alloc(total_size, alloc_align);
    if (!mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, total_size);

    auto* err = static_cast<SwiftErrorObject*>(mem);
    err->header.metadata = builtin_singleton_metadata(3u);
    err->header.refcount.store(1, std::memory_order_relaxed);
    err->magic             = kSwiftErrorMagic;
    err->type              = type;
    err->error_conformance = error_conformance;
    err->value_offset      = val_offset;
    err->value_size        = val_size;

    void* val_buf = static_cast<uint8_t*>(mem) + val_offset;
    if (initial_value) {
        const SwiftValueWitnessTable* vwt = try_get_vwt(type);
        if (is_take && vwt && vwt->initialize_with_take) {
            vwt->initialize_with_take(val_buf, initial_value, type);
        } else if (!is_take && vwt && vwt->initialize_with_copy) {
            vwt->initialize_with_copy(val_buf, initial_value, type);
        } else {
            memcpy(val_buf, initial_value, val_size);
        }
    }
    return {&err->header, val_buf};
}

void rt_swift_getErrorValue(const SwiftHeapObject* error_object,
                            void** scratch,
                            SwiftErrorValueResult* out) {
    if (!out) return;
    out->value             = nullptr;
    out->type              = nullptr;
    out->error_conformance = nullptr;
    if (!error_object || is_tagged_or_null(error_object)) return;

    const auto* err = reinterpret_cast<const SwiftErrorObject*>(error_object);
    if (err->magic == kSwiftErrorMagic && err->value_offset >= sizeof(SwiftErrorObject)) {
        out->value             = reinterpret_cast<const uint8_t*>(err) + err->value_offset;
        out->type              = err->type;
        out->error_conformance = err->error_conformance;
        return;
    }

    // 兼容桥接 NSError* 等外部 Error 对象
    if (scratch) {
        *scratch   = const_cast<SwiftHeapObject*>(error_object);
        out->value = scratch;
    } else {
        out->value = error_object;
    }
    out->type              = error_object->metadata;
    out->error_conformance = nullptr;
}

void rt_swift_willThrowTypedImpl(void*, const void*, const void*) {}

void rt_swift_unexpectedError(void* error,
                              const char* filename_start,
                              intptr_t filename_length,
                              bool,
                              uintptr_t line) {
    if (filename_start && filename_length > 0 && filename_length < 4096) {
        fprintf(stderr,
                "[bir/swift] swift_unexpectedError at %.*s:%lu (error=%p)\n",
                static_cast<int>(filename_length),
                filename_start,
                static_cast<unsigned long>(line),
                error);
    } else {
        fprintf(stderr,
                "[bir/swift] swift_unexpectedError at line %lu (error=%p)\n",
                static_cast<unsigned long>(line),
                error);
    }
    if (error && !is_tagged_or_null(error)) {
        release_heap_object_n(static_cast<SwiftHeapObject*>(error), 1);
    }
}

void rt_swift_errorInMain(void* error) {
    fprintf(stderr, "[bir/swift] swift_errorInMain (error=%p)\n", error);
    if (error && !is_tagged_or_null(error)) {
        release_heap_object_n(static_cast<SwiftHeapObject*>(error), 1);
    }
}

void rt_swift_deletedMethodError() {
    fprintf(stderr, "[bir/swift] swift_deletedMethodError invoked\n");
}

SwiftHeapObject* rt_swift_initStackObject(const void* metadata, SwiftHeapObject* object) {
    if (!object) return nullptr;
    object->metadata = metadata;
    object->refcount.store(1, std::memory_order_relaxed);
    return object;
}

SwiftHeapObject* rt_swift_initStaticObject(const void* metadata, SwiftHeapObject* object) {
    if (!object) return nullptr;
    object->metadata = metadata;
    object->refcount.store(kImmortalRefcount, std::memory_order_release);
    return object;
}

void rt_swift_setDeallocating(SwiftHeapObject* object) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.insert(object);
    }
    // 将引用计数提升为永生哨兵，防止 deinit 期间偶发 retain/release 重入 free()
    object->refcount.store(kImmortalRefcount, std::memory_order_release);
}

void rt_swift_deallocPartialClassInstance(SwiftHeapObject* object,
                                          const void*,
                                          size_t,
                                          size_t) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.erase(object);
        g_unowned_counts.erase(object);
    }
    bir::low_free(object);
}

void rt_swift_arrayDestroy(void* begin, size_t count, const void* self) {
    if (!begin || count == 0u || !self) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    if (!vwt || !vwt->destroy || vwt->destroy == vwt_noop_destroy) return;
    const size_t stride = (vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride;
    auto* base = static_cast<uint8_t*>(begin);
    for (size_t i = 0u; i < count; ++i) {
        vwt->destroy(base + i * stride, self);
    }
}

void rt_swift_arrayInitWithCopy(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_copy && vwt->initialize_with_copy != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = 0u; i < count; ++i) {
            vwt->initialize_with_copy(d + i * stride, s + i * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memcpy(dest, src, count * stride);
    }
}

void rt_swift_arrayInitWithTakeFrontToBack(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || dest == src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_take && vwt->initialize_with_take != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = 0u; i < count; ++i) {
            vwt->initialize_with_take(d + i * stride, s + i * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memmove(dest, src, count * stride);
    }
}

void rt_swift_arrayInitWithTakeBackToFront(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || dest == src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_take && vwt->initialize_with_take != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = count; i > 0u; --i) {
            const size_t idx = i - 1u;
            vwt->initialize_with_take(d + idx * stride, s + idx * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memmove(dest, src, count * stride);
    }
}

// ============================================================================
// 第六部分：ARC 计数缩放 / Unowned / Weak / UnknownObject 引用操作
// ============================================================================

void* rt_swift_bridgeObjectRetain_n(void* obj, int32_t n) {
    if (!obj || n <= 0) return obj;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) != 0u || (bits & 0x7u) != 0u) {
        return obj;
    }
    if ((bits & kBridgeObjBitCocoa) != 0u) {
        void* raw = reinterpret_cast<void*>(bits & kBridgeObjPtrMask);
        if (is_valid_user_ptr(raw)) {
            retain_objc_object_n(raw, n);
        }
        return obj;
    }
    retain_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
    return obj;
}

void rt_swift_bridgeObjectRelease_n(void* obj, int32_t n) {
    if (!obj || n <= 0) return;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) != 0u || (bits & 0x7u) != 0u) {
        return;
    }
    if ((bits & kBridgeObjBitCocoa) != 0u) {
        void* raw = reinterpret_cast<void*>(bits & kBridgeObjPtrMask);
        if (is_valid_user_ptr(raw)) {
            release_objc_object_n(raw, n);
        }
        return;
    }
    release_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
}

void* rt_swift_unknownObjectRetain_n(void* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj)) return obj;
    if (looks_like_objc_instance(obj)) {
        retain_objc_object_n(obj, n);
        return obj;
    }
    retain_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
    return obj;
}

void rt_swift_unknownObjectRelease_n(void* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj)) return;
    if (looks_like_objc_instance(obj)) {
        release_objc_object_n(obj, n);
        return;
    }
    release_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
}

SwiftHeapObject* rt_swift_unownedRetain(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return obj;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    g_unowned_counts[obj] += 1;
    return obj;
}

SwiftHeapObject* rt_swift_unownedRetain_n(SwiftHeapObject* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return obj;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    g_unowned_counts[obj] += n;
    return obj;
}

void rt_swift_unownedRelease(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    auto it = g_unowned_counts.find(obj);
    if (it != g_unowned_counts.end()) {
        if (--(it->second) <= 0) {
            g_unowned_counts.erase(it);
        }
    }
}

void rt_swift_unownedRelease_n(SwiftHeapObject* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    auto it = g_unowned_counts.find(obj);
    if (it != g_unowned_counts.end()) {
        it->second -= n;
        if (it->second <= 0) {
            g_unowned_counts.erase(it);
        }
    }
}

SwiftHeapObject* rt_swift_unownedRetainStrong(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return obj;
    if (is_object_deallocating(obj)) return nullptr;
    retain_heap_object_n(obj, 1);
    return obj;
}

void rt_swift_unownedRetainStrongAndRelease(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return;
    if (!is_object_deallocating(obj)) {
        retain_heap_object_n(obj, 1);
    }
    rt_swift_unownedRelease(obj);
}

SwiftWeakReference* rt_swift_weakAssign(SwiftWeakReference* ref, SwiftHeapObject* val) {
    if (ref) ref->ptr.store(val, std::memory_order_release);
    return ref;
}

SwiftWeakReference* rt_swift_weakCopyInit(SwiftWeakReference* dest, SwiftWeakReference* src) {
    SwiftHeapObject* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakCopyAssign(SwiftWeakReference* dest, SwiftWeakReference* src) {
    if (dest == src) return dest;
    SwiftHeapObject* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakTakeInit(SwiftWeakReference* dest, SwiftWeakReference* src) {
    SwiftHeapObject* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakTakeAssign(SwiftWeakReference* dest, SwiftWeakReference* src) {
    if (dest == src) return dest;
    SwiftHeapObject* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedInit(SwiftUnownedReference* ref, void* val) {
    if (ref) ref->ptr.store(val, std::memory_order_release);
    if (val && !is_tagged_or_null(val) && !looks_like_objc_instance(val)) {
        rt_swift_unownedRetain(static_cast<SwiftHeapObject*>(val));
    }
    return ref;
}

void rt_swift_unknownObjectUnownedDestroy(SwiftUnownedReference* ref) {
    if (!ref) return;
    void* old = ref->ptr.exchange(nullptr, std::memory_order_acq_rel);
    if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
        rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
    }
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedAssign(SwiftUnownedReference* ref, void* val) {
    if (!ref) return nullptr;
    void* old = ref->ptr.exchange(val, std::memory_order_acq_rel);
    if (val && !is_tagged_or_null(val) && !looks_like_objc_instance(val)) {
        rt_swift_unownedRetain(static_cast<SwiftHeapObject*>(val));
    }
    if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
        rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
    }
    return ref;
}

void* rt_swift_unknownObjectUnownedLoadStrong(SwiftUnownedReference* ref) {
    if (!ref) return nullptr;
    void* p = ref->ptr.load(std::memory_order_acquire);
    if (!p) return nullptr;
    if (!is_tagged_or_null(p) && is_object_deallocating(p)) return nullptr;
    return rt_swift_unknownObjectRetain_n(p, 1);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedCopyInit(SwiftUnownedReference* dest,
                                                             SwiftUnownedReference* src) {
    void* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    return rt_swift_unknownObjectUnownedInit(dest, v);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedCopyAssign(SwiftUnownedReference* dest,
                                                               SwiftUnownedReference* src) {
    if (dest == src) return dest;
    void* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    return rt_swift_unknownObjectUnownedAssign(dest, v);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedTakeInit(SwiftUnownedReference* dest,
                                                             SwiftUnownedReference* src) {
    void* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedTakeAssign(SwiftUnownedReference* dest,
                                                               SwiftUnownedReference* src) {
    if (dest == src) return dest;
    void* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) {
        void* old = dest->ptr.exchange(v, std::memory_order_acq_rel);
        if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
            rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
        }
    }
    return dest;
}

SwiftWeakReference* rt_swift_unknownObjectWeakInit(SwiftWeakReference* ref, void* val) {
    if (ref) ref->ptr.store(static_cast<SwiftHeapObject*>(val), std::memory_order_release);
    return ref;
}

void rt_swift_unknownObjectWeakDestroy(SwiftWeakReference* ref) {
    if (ref) ref->ptr.store(nullptr, std::memory_order_release);
}

SwiftWeakReference* rt_swift_unknownObjectWeakAssign(SwiftWeakReference* ref, void* val) {
    if (ref) ref->ptr.store(static_cast<SwiftHeapObject*>(val), std::memory_order_release);
    return ref;
}

void* rt_swift_unknownObjectWeakLoadStrong(SwiftWeakReference* ref) {
    if (!ref) return nullptr;
    void* p = ref->ptr.load(std::memory_order_acquire);
    if (!p) return nullptr;
    if (!is_tagged_or_null(p) && is_object_deallocating(p)) return nullptr;
    return rt_swift_unknownObjectRetain_n(p, 1);
}

SwiftWeakReference* rt_swift_unknownObjectWeakCopyInit(SwiftWeakReference* dest,
                                                       SwiftWeakReference* src) {
    return rt_swift_weakCopyInit(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakCopyAssign(SwiftWeakReference* dest,
                                                         SwiftWeakReference* src) {
    return rt_swift_weakCopyAssign(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakTakeInit(SwiftWeakReference* dest,
                                                       SwiftWeakReference* src) {
    return rt_swift_weakTakeInit(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakTakeAssign(SwiftWeakReference* dest,
                                                         SwiftWeakReference* src) {
    return rt_swift_weakTakeAssign(dest, src);
}

// ============================================================================
// 第七部分：Metadata 分配、泛型/单例/不透明/关联/函数/元组与动态替换
// ============================================================================

void* rt_swift_allocateGenericClassMetadata(const void* description,
                                            const void* const* arguments,
                                            const void*) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    // 额外尾分配 512 字节用于通用类字段偏移表、vtable 槽与泛型参数
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindClass,
        description,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        512u);
    if (!full) return nullptr;
    const void* addr_point = &full->kind;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_managed_metadata.insert(addr_point);
    return const_cast<void*>(addr_point);
}

void* rt_swift_allocateGenericValueMetadata(const void* description,
                                            const void* const* arguments,
                                            const void*,
                                            size_t extra_data_size) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    const size_t tail = (extra_data_size < 128u) ? 128u : extra_data_size;
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        description,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        tail);
    if (!full) return nullptr;
    const void* addr_point = &full->kind;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_managed_metadata.insert(addr_point);
    return const_cast<void*>(addr_point);
}

SwiftMetadataDependency rt_swift_updateClassMetadata2(void* self,
                                                      size_t,
                                                      size_t num_fields,
                                                      const void* const* field_types,
                                                      size_t* field_offsets) {
    size_t offset    = sizeof(SwiftHeapObject);
    size_t max_align = alignof(void*);
    for (size_t i = 0u; i < num_fields; ++i) {
        size_t   f_size   = sizeof(void*);
        size_t   f_stride = sizeof(void*);
        size_t   f_align  = alignof(void*);
        uint32_t f_xi     = 0u;
        uint32_t f_flags  = 0u;
        read_type_layout_ptr(
            field_types ? field_types[i] : nullptr, f_size, f_stride, f_align, f_xi, f_flags);
        offset = align_up(offset, f_align);
        if (field_offsets) {
            field_offsets[i] = offset;
        }
        offset += f_size;
        if (f_align > max_align) max_align = f_align;
    }
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                 "updateClassMetadata2 self=%p num_fields=%zu field_off_words=%zu",
                 self, num_fields, static_cast<size_t>(0));
    if (self) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        if (g_managed_metadata.count(self) != 0u) {
            auto* full = reinterpret_cast<SwiftFullMetadata*>(
                static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
            full->owned_vwt.layout.size   = sizeof(void*);
            full->owned_vwt.layout.stride = sizeof(void*);
            full->owned_vwt.layout.flags  = static_cast<uint32_t>(alignof(void*) - 1u);
        }
    }
    return {nullptr, 0u};
}

SwiftMetadataResponse rt_swift_getSingletonMetadata(size_t, const void* description) {
    if (!description) {
        return {nullptr, kMetadataStateComplete};
    }
    // Swift 类描述符：按描述符字段布局合成完整类元数据（含 +0x30 实例大小与 vtable）
    uint32_t desc_flags = 0u;
    memcpy(&desc_flags, description, sizeof(desc_flags));
    if ((desc_flags & 0x1Fu) == 0x10u) {
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            auto cit = g_singleton_class_metadata_ptrs.find(description);
            if (cit != g_singleton_class_metadata_ptrs.end()) {
                return {cit->second, kMetadataStateComplete};
            }
        }
        if (const void* synthesized = bir_get_generic_metadata_for_desc(description)) {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            g_singleton_class_metadata_ptrs[description] = synthesized;
            return {synthesized, kMetadataStateComplete};
        }
    }
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_singleton_metadata.find(description);
    if (it != g_singleton_metadata.end()) {
        return {&it->second->kind, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        description,
        nullptr,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        128u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_singleton_metadata[description] = full;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getMetatypeMetadata(const void* instance_type) {
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_metatype_metadata.find(instance_type);
    if (it != g_metatype_metadata.end()) {
        return it->second;
    }
    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftMetatypeMetadataRecord), kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftMetatypeMetadataRecord));
    auto* rec = static_cast<SwiftMetatypeMetadataRecord*>(mem);
    init_default_vwt(rec->owned_vwt,
                     sizeof(void*),
                     sizeof(void*),
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindMetatype;
    rec->instance_type   = instance_type;
    const void* addr_point = &rec->kind;
    g_metatype_metadata[instance_type] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getObjCClassFromMetadata(const void* metadata) {
    if (!metadata || !is_valid_user_ptr(metadata)) return nullptr;
    const uintptr_t first_word = *static_cast<const uintptr_t*>(metadata);
    if (first_word == kMetadataKindObjCClassWrapper) {
        // ObjCClassWrapperMetadata: +0 kind (0x305), +8 Class
        return reinterpret_cast<const void* const*>(metadata)[1];
    }
    return metadata;
}

SwiftMetadataResponse rt_swift_getOpaqueTypeMetadata(size_t,
                                                     const void* const* arguments,
                                                     const void* descriptor,
                                                     unsigned index) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    std::string key;
    key.reserve(24u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(descriptor));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(arg0));
    append_raw_u64(key, static_cast<uint64_t>(index));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_opaque_metadata.find(key);
    if (it != g_opaque_metadata.end()) {
        return {it->second, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindOpaque,
        descriptor,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        64u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_opaque_metadata[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getOpaqueTypeConformance(const void* const* arguments,
                                              const void* descriptor,
                                              unsigned index) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    std::string key;
    key.reserve(24u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(descriptor));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(arg0));
    append_raw_u64(key, static_cast<uint64_t>(index));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_opaque_conformances.find(key);
    if (it != g_opaque_conformances.end()) {
        return it->second;
    }
    auto* rec = new SwiftWitnessTableRecord();
    rec->slots[0] = descriptor;
    rec->slots[1] = arg0;
    g_opaque_conformances[key] = rec->slots;
    return rec->slots;
}

SwiftMetadataResponse rt_swift_getAssociatedTypeWitness(size_t,
                                                        const void* wtable,
                                                        const void* conforming_type,
                                                        const void* req_base,
                                                        const void* assoc_type) {
    std::string key;
    key.reserve(32u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(wtable));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(conforming_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(req_base));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_type));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_assoc_type_cache.find(key);
    if (it != g_assoc_type_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        assoc_type,
        conforming_type,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        64u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_assoc_type_cache[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getAssociatedConformanceWitness(const void* wtable,
                                                     const void* conforming_type,
                                                     const void* assoc_type,
                                                     const void* req_base,
                                                     const void* assoc_conformance) {
    std::string key;
    key.reserve(40u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(wtable));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(conforming_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(req_base));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_conformance));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_assoc_conf_cache.find(key);
    if (it != g_assoc_conf_cache.end()) {
        return it->second;
    }
    auto* rec = new SwiftWitnessTableRecord();
    rec->slots[0] = assoc_conformance;
    rec->slots[1] = assoc_type;
    rec->slots[2] = conforming_type;
    g_assoc_conf_cache[key] = rec->slots;
    return rec->slots;
}

void builtin_mangled_layout(const std::string& name,
                            uintptr_t& out_kind,
                            size_t& out_size,
                            size_t& out_stride,
                            uint32_t& out_align_mask) {
    out_kind       = kMetadataKindStruct;
    out_size       = sizeof(void*);
    out_stride     = sizeof(void*);
    out_align_mask = static_cast<uint32_t>(alignof(void*) - 1u);

    if (name == "Sb" || name == "s4Int8V" || name == "s5UInt8V") {
        out_size = 1u; out_stride = 1u; out_align_mask = 0u;
    } else if (name == "s5Int16V" || name == "s6UInt16V") {
        out_size = 2u; out_stride = 2u; out_align_mask = 1u;
    } else if (name == "Sf" || name == "s5Int32V" || name == "s6UInt32V") {
        out_size = 4u; out_stride = 4u; out_align_mask = 3u;
    } else if (name == "Si" || name == "Su" || name == "Sd" ||
               name == "s5Int64V" || name == "s6UInt64V") {
        out_size = 8u; out_stride = 8u; out_align_mask = 7u;
    } else if (name == "SS") {
        out_size = 16u; out_stride = 16u; out_align_mask = 7u;
    } else if (name == "yt") {
        out_kind = kMetadataKindTuple;
        out_size = 0u; out_stride = 1u; out_align_mask = 0u;
    } else if (name == "yp" || name == "ypSg" || name == "ypSgSg") {
        out_kind = (name == "yp") ? kMetadataKindExistential : kMetadataKindOptional;
        out_size = 32u; out_stride = 32u; out_align_mask = 7u;
    } else if (name == "SSSg" || name == "SSSgSg" ||
               (name.size() >= 4u && name.compare(0, 2, "SS") == 0 &&
                name.compare(name.size() - 2, 2, "Sg") == 0)) {
        out_kind = kMetadataKindOptional;
        out_size = 16u; out_stride = 16u; out_align_mask = 7u;
    } else if (name == "yXl") {
        out_kind = kMetadataKindExistential;
        out_size = 8u; out_stride = 8u; out_align_mask = 7u;
    }
}

static size_t swift_parse_type_extent(const char* s, size_t n) {
    if (!s || n == 0u) return 0u;
    size_t len = 0u;
    if (s[0] == 'y') {
        if (n >= 2u && s[1] == 'p') {
            len = 2u;
        } else if (n >= 3u && s[1] == 'X' && s[2] == 'l') {
            len = 3u;
        } else {
            int depth = 0;
            size_t i = 0;
            while (i < n) {
                if (s[i] == 'y') ++depth;
                else if (s[i] == 'G') {
                    if (depth > 0) --depth;
                    if (depth == 0) { i += 1u; break; }
                }
                ++i;
            }
            len = i;
        }
    } else if ((s[0] == 'S' || s[0] == 's') && n >= 2u) {
        if (s[0] == 'S' && s[1] == 'S') len = 2u;
        else if (s[0] == 'S' && (s[1] == 'i' || s[1] == 'b' || s[1] == 'd' ||
                                 s[1] == 'f' || s[1] == 'u' || s[1] == 'q' ||
                                 s[1] == 'o' || s[1] == 'c' || s[1] == 'h' ||
                                 s[1] == 'j' || s[1] == 'p')) len = 2u;
        else len = 1u;
    } else if (n >= 2u && s[0] == 'X' && (s[1] == 'l' || s[1] == 'e' || s[1] == 'x')) {
        len = 2u;
    } else {
        len = 1u;
    }
    // Optional suffix Sg / implicitly unwrapped Sq? (Sq is base type; Sg is suffix)
    while (len + 1u < n && s[len] == 'S' && s[len + 1u] == 'g') len += 2u;
    return len;
}


static bool type_char_is_letter(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool type_char_is_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static const void* dummy_substitution_metadata() {
    static const void* cached = nullptr;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!cached) {
        SwiftFullMetadata* f = alloc_managed_full_metadata(
            kMetadataKindStruct, nullptr, nullptr, sizeof(void*), sizeof(void*),
            static_cast<uint32_t>(alignof(void*) - 1u), 0u);
        if (f) cached = &f->kind;
    }
    return cached;
}

static const void* dummy_existential_metadata() {
    static const void* cached = nullptr;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!cached) {
        SwiftFullMetadata* f = alloc_managed_full_metadata(
            kMetadataKindExistential, nullptr, nullptr, 40u, 40u, 7u, 0u);
        if (f) cached = &f->kind;
    }
    return cached;
}

static const void* dummy_void_metadata() {
    static const void* cached = nullptr;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!cached) {
        SwiftFullMetadata* f = alloc_managed_full_metadata(
            kMetadataKindTuple, nullptr, nullptr, 0u, 1u, 0u, 0u);
        if (f) cached = &f->kind;
    }
    return cached;
}

static const void* dummy_function_metadata() {
    static const void* cached = nullptr;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!cached) {
        SwiftFullMetadata* f = alloc_managed_full_metadata(
            kMetadataKindFunction, nullptr, nullptr, 2u * sizeof(void*),
            2u * sizeof(void*), static_cast<uint32_t>(alignof(void*) - 1u), 0u);
        if (f) {
            f->owned_vwt.initialize_buffer_with_copy = fn_vwt_buffer_copy;
            f->owned_vwt.initialize_with_copy = fn_vwt_init_copy;
            f->owned_vwt.assign_with_copy = fn_vwt_assign_copy;
            f->owned_vwt.initialize_with_take = fn_vwt_init_copy;
            f->owned_vwt.assign_with_take = fn_vwt_assign_copy;
            cached = &f->kind;
        }
    }
    return cached;
}

static bool function_flag_start(unsigned char c) {
    return c == 'c' || c == 'X' || c == 'Y' || c == 'K' || c == 'T' || c == 'H';
}

static bool parse_function_flags(const char* s, size_t limit, size_t& pos) {
    const size_t start = pos;
    while (pos < limit) {
        const unsigned char c = static_cast<unsigned char>(s[pos]);
        if (c == 'c') { ++pos; break; }
        if ((c == 'X' || c == 'Y') && pos + 1u < limit &&
            type_char_is_letter(static_cast<unsigned char>(s[pos + 1u]))) {
            pos += 2u;
            continue;
        }
        if (c == 'K' || c == 'T' || c == 'H') { ++pos; continue; }
        break;
    }
    return pos > start;
}

static bool try_parse_function_tail(const char* s, size_t limit, size_t p,
                                    const void* context, int depth, size_t& out_end);

static void skip_tuple_label(const char* s, size_t limit, size_t& pos) {
    if (pos >= limit || !type_char_is_digit(static_cast<unsigned char>(s[pos]))) return;
    size_t len = 0u;
    size_t p = pos;
    while (p < limit && type_char_is_digit(static_cast<unsigned char>(s[p]))) {
        len = len * 10u + static_cast<size_t>(s[p] - '0');
        ++p;
        if (len > limit) return;
    }
    if (p + len <= limit) pos = p + len;
}

static bool parse_runtime_type_at(const char* s, size_t limit, size_t& pos,
                                  const void* context, const void*& out_meta, int depth);

static bool parse_runtime_generic_args(const char* suffix, size_t limit,
                                       const void* context,
                                       const void** out_args, size_t max_args,
                                       size_t& out_nargs, size_t& out_end_after_g) {
    if (!suffix || limit < 2u || suffix[0] != 'y') return false;
    size_t p = 1u;
    size_t n = 0u;
    while (p < limit && suffix[p] != 'G') {
        size_t np = p;
        const void* am = nullptr;
        if (!parse_runtime_type_at(suffix, limit, np, context, am, 1)) return false;
        if (np <= p) return false;
        if (out_args && n < max_args) out_args[n] = am;
        ++n;
        p = np;
    }
    if (p >= limit || suffix[p] != 'G') return false;
    out_nargs = n;
    out_end_after_g = p + 1u;
    return true;
}

static bool try_parse_function_tail(const char* s, size_t limit, size_t p,
                                    const void* context, int depth, size_t& out_end) {
    if (p >= limit) return false;
    // 空参数列表：y + function flags
    if (s[p] == 'y' && p + 1u < limit &&
        function_flag_start(static_cast<unsigned char>(s[p + 1u]))) {
        size_t q = p + 1u;
        if (!parse_function_flags(s, limit, q)) return false;
        out_end = q;
        return true;
    }
    size_t q = p;
    const void* pm = nullptr;
    if (!parse_runtime_type_at(s, limit, q, context, pm, depth + 1)) return false;
    if (q <= p) return false;
    if (q < limit && s[q] == '_') {
        ++q;
        while (q < limit && s[q] != 't') {
            size_t np = q;
            const void* em = nullptr;
            if (!parse_runtime_type_at(s, limit, np, context, em, depth + 1)) return false;
            if (np <= q) return false;
            q = np;
            skip_tuple_label(s, limit, q);
        }
        if (q >= limit || s[q] != 't') return false;
        ++q;
    }
    size_t f = q;
    if (!parse_function_flags(s, limit, f)) return false;
    out_end = f;
    return true;
}

static bool parse_runtime_type_at(const char* s, size_t limit, size_t& pos,
                                  const void* context, const void*& out_meta, int depth) {
    out_meta = nullptr;
    if (!s || pos >= limit || depth > 24) return false;
    const size_t start = pos;
    size_t p = pos;
    const unsigned char c0 = static_cast<unsigned char>(s[p]);
    const void* meta = nullptr;
    bool need_tuple_check = true;

    auto apply_optional_suffixes = [&](size_t& q, const void*& m) -> bool {
        while (q + 1u < limit && s[q] == 'S' && (s[q + 1u] == 'g' || s[q + 1u] == 'q')) {
            const void* wrapped = bir_make_optional_metadata(m);
            if (!wrapped) return false;
            m = wrapped;
            q += 2u;
        }
        return true;
    };

    if (c0 == 0x01u || c0 == 0x02u) {
        if (limit - p < 5u) return false;
        p += 5u;
        if (p + 1u < limit && s[p] == '_' && s[p + 1u] == 'p') {
            const size_t e = p + 2u;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else if (p < limit && s[p] == 'y') {
            size_t gpos = p + 1u;
            while (gpos < limit && s[gpos] != 'G') {
                size_t np = gpos;
                const void* am = nullptr;
                if (!parse_runtime_type_at(s, limit, np, context, am, depth + 1)) return false;
                if (np <= gpos) return false;
                gpos = np;
            }
            if (gpos >= limit) return false;
            const size_t e = gpos + 1u;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else {
            meta = rt_swift_getTypeByMangledNameInContext(s + start, 5u, context, nullptr);
            if (!meta) return false;
        }
        if (!apply_optional_suffixes(p, meta)) return false;
    } else if (c0 == 'S' && p + 1u < limit &&
               type_char_is_digit(static_cast<unsigned char>(s[p + 1u]))) {
        // Swift 6 type-list substitution（如 S2S = String,String、S2i = Int,Int）。
        size_t q = p + 1u;
        while (q < limit && type_char_is_digit(static_cast<unsigned char>(s[q]))) ++q;
        if (q >= limit) return false;
        const size_t e = q + 1u; // 吃掉被重复的类型码（S/i 等）
        meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
        if (!meta) return false;
        p = e;
        if (!apply_optional_suffixes(p, meta)) return false;
    } else if (c0 == 'S' && p + 1u < limit) {
        const unsigned char c1 = static_cast<unsigned char>(s[p + 1u]);
        if ((c1 == 'a' || c1 == 'D' || c1 == 'h' || c1 == 'n') && p + 2u < limit && s[p + 2u] == 'y') {
            size_t gpos = p + 3u;
            while (gpos < limit && s[gpos] != 'G') {
                size_t np = gpos;
                const void* am = nullptr;
                if (!parse_runtime_type_at(s, limit, np, context, am, depth + 1)) return false;
                if (np <= gpos) return false;
                gpos = np;
            }
            if (gpos >= limit) return false;
            const size_t e = gpos + 1u;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else if (c1 == 'o') {
            // Objective-C 类引用：So<len><ClassName>C（如 So16UIViewControllerC）
            size_t q = p + 2u;
            size_t nlen = 0u;
            while (q < limit && s[q] >= '0' && s[q] <= '9') {
                nlen = nlen * 10u + static_cast<size_t>(s[q] - '0');
                ++q;
                if (nlen > 4096u) return false;
            }
            if (nlen == 0u || q + nlen >= limit) return false;
            if (s[q + nlen] != 'C') return false;
            const std::string cls_name(s + q, nlen);
            meta = swift_metadata_wrapper_for_objc_class_name(cls_name.c_str());
            if (!meta) return false;
            p = q + nlen + 1u;
        } else if (c1 == 'b' || c1 == 'i' || c1 == 'd' || c1 == 'f' ||
                   c1 == 'u' || c1 == 'q' || c1 == 'c' ||
                   c1 == 'h' || c1 == 'j' || c1 == 'p' || c1 == 'S' ||
                   c1 == 'a' || c1 == 'D' || c1 == 'h' || c1 == 'X') {
            const size_t e = p + 2u;
            if (e > limit) return false;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else {
            return false;
        }
        if (!apply_optional_suffixes(p, meta)) return false;
    } else if (c0 == 'y') {
        // yp = Swift.Any existential（32B）；yXl = AnyObject 等；yt = 空 tuple；
        // 单独的 y 为 Void（函数 return/空参数）。
        if (p + 1u < limit && s[p + 1u] == 'p') {
            const size_t e = p + 2u;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else if (p + 2u < limit && s[p + 1u] == 'X' && s[p + 2u] == 'l') {
            const size_t e = p + 3u;
            meta = rt_swift_getTypeByMangledNameInContext(s + start, e - start, context, nullptr);
            if (!meta) return false;
            p = e;
        } else if (p + 1u < limit && s[p + 1u] == 't') {
            p += 2u;
            meta = dummy_void_metadata();
        } else {
            p += 1u;
            meta = dummy_void_metadata();
        }
        if (!meta) return false;
        if (!apply_optional_suffixes(p, meta)) return false;
    } else if (c0 >= 'A' && c0 <= 'Z') {
        // Swift substitution code（仅大写字母开头；小写 t/G/y 等是语法终止符/标记）。
        // Swift 6 符号化名字里常见：
        //   AD      = 重复/普通替换（A + 替换字母）
        //   A2D     = 重复 2 次的替换
        //   AC / AA = 两字母替换码
        // 运行时只需要布局：普通替换类型按 8 字节占位，协议替换后 _p 走 existential。
        size_t q = p;
        if (c0 == 'A') {
            size_t r = p + 1u;
            while (r < limit && s[r] >= '0' && s[r] <= '9') ++r;
            if (r < limit && s[r] >= 'A' && s[r] <= 'Z') {
                q = r + 1u;
            } else {
                q = p + 1u;
            }
        } else if (c0 >= 'A' && c0 <= 'Z') {
            q = p + 1u;
            if (q < limit && s[q] >= 'A' && s[q] <= 'Z') {
                // 避免吞掉标准替换（如 Sb / SS）
                const bool next_is_std = (s[q] == 'S') && (q + 1u < limit) &&
                    ((s[q + 1u] >= 'a' && s[q + 1u] <= 'z') ||
                     (s[q + 1u] >= 'A' && s[q + 1u] <= 'Z'));
                if (!next_is_std) q += 1u;
            }
        } else {
            q = p + 1u;
        }
        if (q == p) return false;
        p = q;
        if (p < limit && s[p] == 'y') {
            size_t gpos = p + 1u;
            while (gpos < limit && s[gpos] != 'G') {
                size_t np = gpos;
                const void* am = nullptr;
                if (!parse_runtime_type_at(s, limit, np, context, am, depth + 1)) return false;
                if (np <= gpos) return false;
                gpos = np;
            }
            if (gpos >= limit || s[gpos] != 'G') return false;
            p = gpos + 1u;
            meta = dummy_substitution_metadata();
        } else if (p + 1u < limit && s[p] == '_' && s[p + 1u] == 'p') {
            p += 2u;
            meta = dummy_existential_metadata();
        } else {
            meta = dummy_substitution_metadata();
        }
        if (!meta) return false;
        if (!apply_optional_suffixes(p, meta)) return false;
    } else {
        return false;
    }

    // function type：return-type 后接参数列表与 flags（c / XE / YbXE ...）。
    if (p < limit) {
        size_t fn_end = 0u;
        if (try_parse_function_tail(s, limit, p, context, depth, fn_end)) {
            meta = dummy_function_metadata();
            if (!meta) return false;
            p = fn_end;
            if (!apply_optional_suffixes(p, meta)) return false;
        }
    }

    // tuple 标签（长度前缀 + 名称）出现在元素类型之后。
    skip_tuple_label(s, limit, p);

    // tuple 可能嵌套：例如 ((A, B)?, [C])? 在关闭内层 tuple 并吞掉 ? 后，
    // 紧接的 '_' 表示把它作为外层 tuple 的首元素继续包装。
    while (need_tuple_check && p < limit && s[p] == '_') {
        ++p;
        const void* elems[32];
        size_t ne = 0u;
        elems[ne++] = meta;
        bool closed = false;
        while (p < limit) {
            if (s[p] == 't') {
                ++p;
                if (ne >= 2u) {
                    meta = bir_tuple_metadata_for_runtime_full(ne, elems);
                    if (!meta) return false;
                }
                if (!apply_optional_suffixes(p, meta)) return false;
                closed = true;
                break;
            }
            size_t np = p;
            const void* em = nullptr;
            if (!parse_runtime_type_at(s, limit, np, context, em, depth + 1)) return false;
            if (np <= p) return false;
            if (ne < 32u) elems[ne] = em;
            ++ne;
            p = np;
            skip_tuple_label(s, limit, p);
        }
        if (!closed) return false;
        skip_tuple_label(s, limit, p);
    }

    pos = p;
    out_meta = meta;
    return true;
}

const void* rt_swift_getTypeByMangledNameInContext(const char* type_name_start,
                                                   size_t type_name_length,
                                                   const void* context,
                                                   const void* const* generic_args) {
    static thread_local int s_type_call_depth = 0;
    struct TypeDepthScope {
        int& d;
        explicit TypeDepthScope(int& x) : d(x) { ++d; }
        ~TypeDepthScope() { --d; }
    } type_depth_scope(s_type_call_depth);
    if (s_type_call_depth > 64) {
        unsigned char head[12] = {};
        if (type_name_start && type_name_length > 0u) {
            const size_t n = (type_name_length < 12u) ? type_name_length : 12u;
            memcpy(head, type_name_start, n);
        }
        bir_diag_log(BIR_DIAG_WARN, "swiftmeta",
                     "DEEP depth=%d ptr=%p len=%zu hex=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                     s_type_call_depth, type_name_start, type_name_length,
                     head[0], head[1], head[2], head[3], head[4], head[5],
                     head[6], head[7], head[8], head[9], head[10], head[11]);
        return builtin_singleton_metadata(0u);
    }
    if (!type_name_start || type_name_length == 0u || type_name_length > 65536u) {
        bir_diag_log(BIR_DIAG_WARN, "swiftmeta", "early fallback ptr=%p len=%zu readable=%d",
                     type_name_start, type_name_length,
                     pointer_readable(type_name_start) ? 1 : 0);
        return builtin_singleton_metadata(0u);
    }
    if (!pointer_readable(type_name_start)) {
        bir_diag_log(BIR_DIAG_WARN, "swiftmeta", "entry unreadable ptr=%p len=%zu",
                     type_name_start, type_name_length);
        return builtin_singleton_metadata(0u);
    }
    const void* arg0 = generic_args ? generic_args[0] : nullptr;

    // Swift 6 相对封装名（__swift5_typeref 中的 symbolic reference）：
    // [0x02][int32 相对偏移 -> GOT 槽（值为类型描述符指针）][余下为标准 mangling 后缀，如 ySbG]
    const unsigned char sym_tag = static_cast<unsigned char>(type_name_start[0]);
    static thread_local const void* s_forced_sym_target = nullptr;
    if (type_name_length >= 5 && (sym_tag == 0x01u || sym_tag == 0x02u)) {
        int32_t rel = 0;
        memcpy(&rel, type_name_start + 1, sizeof(rel));
        const uint8_t* cell_addr = reinterpret_cast<const uint8_t*>(type_name_start) + 1 + rel;
        const void* target = nullptr;
        if (sym_tag == 0x01u) {
            target = cell_addr;
        } else if (s_forced_sym_target) {
            target = s_forced_sym_target;
        } else {
            memcpy(&target, cell_addr, sizeof(target));
        }
        const char* suffix = type_name_start + 5;
        const size_t suffix_len = type_name_length - 5u;

        size_t synth_size = 0u, synth_stride = 0u, synth_align = 8u;
        int synth_extra = 0;
        const bool target_is_synth =
            target && (bir_synthetic_descriptor_layout(target, &synth_size, &synth_stride,
                                                       &synth_align, &synth_extra) != 0 ||
                       bir_stdlib_descriptor_layout(target, &synth_size, &synth_stride,
                                                    &synth_align, &synth_extra) != 0);
        const bool target_is_module = target && bir_diag_is_module_address(target) != 0;

        // Swift 6 符号化 typeref 的元组后缀：target 描述符给出首元素类型，后缀形如
        // [Sg|Sq...] <label?> (_ | 数字标签) <后续元素类型...> t
        // 例：`Account` + "Sg7primary_Say...G8accounts" + "t" => (primary: Account?, accounts: [Account])
        if (target && (target_is_module || target_is_synth) && suffix_len >= 3u &&
            suffix[suffix_len - 1u] == 't') {
            size_t mpos = 0u;
            while (mpos + 2u <= suffix_len && suffix[mpos] == 'S' &&
                   (suffix[mpos + 1u] == 'g' || suffix[mpos + 1u] == 'q')) {
                mpos += 2u;
            }
            const bool starts_elem = (mpos < suffix_len) &&
                (suffix[mpos] == '_' || (suffix[mpos] >= '0' && suffix[mpos] <= '9'));
            if (starts_elem) {
                // 先递归解析 target 描述符本身（用线程局部 target 覆盖，避免本地头相对位移越界）
                const unsigned char hdr[5] = {0x02u, 0u, 0u, 0u, 0u};
                const void* saved_forced = s_forced_sym_target;
                s_forced_sym_target = target;
                const void* first_meta =
                    rt_swift_getTypeByMangledNameInContext(
                        reinterpret_cast<const char*>(hdr), 5u, context, generic_args);
                s_forced_sym_target = saved_forced;
                if (first_meta) {
                    size_t mp = 0u;
                    while (mp + 2u <= suffix_len && suffix[mp] == 'S' &&
                           (suffix[mp + 1u] == 'g' || suffix[mp + 1u] == 'q')) {
                        const void* om = bir_make_optional_metadata(first_meta);
                        if (om) first_meta = om;
                        mp += 2u;
                    }
                    bool ok = true;
                    const void* elems[32];
                    size_t ne = 0u;
                    elems[ne++] = first_meta;
                    auto consume_label = [&](size_t& q) -> bool {
                        if (q >= suffix_len) return false;
                        if (suffix[q] == '_') { ++q; return true; }
                        if (suffix[q] < '0' || suffix[q] > '9') return false;
                        uint32_t lab_len = 0u;
                        while (q < suffix_len && suffix[q] >= '0' && suffix[q] <= '9') {
                            lab_len = lab_len * 10u + static_cast<uint32_t>(suffix[q] - '0');
                            if (lab_len > 4096u) return false;
                            ++q;
                        }
                        if (q + lab_len > suffix_len) return false;
                        q += lab_len;
                        if (q >= suffix_len || suffix[q] != '_') return false;
                        ++q;
                        return true;
                    };
                    auto skip_label_no_sep = [&](size_t& q) -> bool {
                        if (q >= suffix_len) return false;
                        if (suffix[q] == '_') return false; // unexpected separator
                        if (suffix[q] >= '0' && suffix[q] <= '9') {
                            uint32_t lab_len = 0u;
                            while (q < suffix_len && suffix[q] >= '0' && suffix[q] <= '9') {
                                lab_len = lab_len * 10u + static_cast<uint32_t>(suffix[q] - '0');
                                if (lab_len > 4096u) return false;
                                ++q;
                            }
                            if (q + lab_len > suffix_len) return false;
                            q += lab_len;
                        }
                        return true;
                    };
                    // 首元素标签 + '_' 分隔符
                    if (!consume_label(mp)) ok = false;
                    while (ok && mp < suffix_len) {
                        if (suffix[mp] == 't') { ++mp; break; }
                        size_t consumed = 0u;
                        const void* em = nullptr;
                        if (!parse_runtime_type_at(suffix + mp, suffix_len - mp, consumed,
                                                   context, em, 0) ||
                            consumed == 0u || !em) {
                            ok = false;
                            break;
                        }
                        mp += consumed;
                        if (ne < 32u) elems[ne++] = em;
                        // 该元素可选标签（无分隔符）；随后可能是 '_' 或 't'
                        if (mp < suffix_len && suffix[mp] != 't' && suffix[mp] != '_') {
                            if (!skip_label_no_sep(mp)) { ok = false; break; }
                        }
                        if (mp >= suffix_len) { ok = false; break; }
                        if (suffix[mp] == 't') { ++mp; break; }
                        if (suffix[mp] == '_') { ++mp; continue; }
                        ok = false;
                        break;
                    }
                    if (ok && mp == suffix_len && ne >= 1u) {
                        const void* tmeta = (ne == 1u)
                            ? elems[0]
                            : bir_tuple_metadata_for_runtime_full(ne, elems);
                        if (tmeta) {
                            bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                                         "rel sym-tuple meta=%p n=%zu", tmeta, ne);
                            return tmeta;
                        }
                    }
                }
            }
        }

        const void* generic0 = arg0;
        const void* generic_extra[4] = {nullptr, nullptr, nullptr, nullptr};

        // 统一处理复合后缀（tuple / existential / labeled tuple / bound generic）。
        uint32_t early_flags = 0u;
        const bool early_target_ok = target && (target_is_module || target_is_synth) &&
                                     pointer_readable(target) &&
                                     pointer_readable(static_cast<const uint8_t*>(target) + 0x30u - 1u);
        if (early_target_ok) memcpy(&early_flags, target, sizeof(early_flags));
        const uint32_t early_kind = early_flags & 0x1Fu;
        bool suffix_direct = false;
        if (suffix_len == 0u) {
            suffix_direct = true;
        } else if (suffix[0] == 'y') {
            const void* parsed_args[4] = {nullptr, nullptr, nullptr, nullptr};
            size_t nargs = 0u, after_g = 0u;
            if (parse_runtime_generic_args(suffix, suffix_len, context,
                                           parsed_args, 4u, nargs, after_g) &&
                after_g == suffix_len) {
                suffix_direct = true;
                for (size_t i = 0u; i < 4u; ++i) {
                    generic_extra[i] = (i < nargs) ? parsed_args[i] : nullptr;
                }
                if (nargs > 0u && parsed_args[0]) generic0 = parsed_args[0];
            }
        } else if (suffix_len == 2u && suffix[0] == '_' && suffix[1] == 'p') {
            suffix_direct = true;
        } else {
            size_t q = 0u;
            while (q + 1u < suffix_len && suffix[q] == 'S' &&
                   (suffix[q + 1u] == 'g' || suffix[q + 1u] == 'q')) q += 2u;
            if (q == suffix_len) suffix_direct = true;
        }
        if (!suffix_direct) {
            size_t parsed_pos = 0u;
            const void* parsed_meta = nullptr;
            if (parse_runtime_type_at(type_name_start, type_name_length, parsed_pos,
                                      context, parsed_meta, 0) &&
                parsed_pos == type_name_length && parsed_meta) {
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                             "rel composite meta=%p suffix_len=%zu", parsed_meta, suffix_len);
                return parsed_meta;
            }
        }

        uint32_t desc_flags = 0u;
        const bool target_readable = target && pointer_readable(target) &&
                                     pointer_readable(static_cast<const uint8_t*>(target) + 0x30u - 1u);
        if (target_readable) memcpy(&desc_flags, target, sizeof(desc_flags));
        const uint32_t desc_kind = desc_flags & 0x1Fu;
        const bool desc_looks_context = (desc_kind >= 0x10u && desc_kind <= 0x12u);
        const bool target_ok = target_readable &&
                               (target_is_module || target_is_synth || desc_looks_context);
        if (target && !target_ok) {
            char hexbuf2[80] = {};
            static const char* hd2 = "0123456789abcdef";
            const size_t hn2 = (suffix_len < 24u) ? suffix_len : 24u;
            for (size_t i = 0; i < hn2; ++i) {
                const unsigned char c = static_cast<unsigned char>(suffix[i]);
                hexbuf2[i * 2] = hd2[c >> 4];
                hexbuf2[i * 2 + 1] = hd2[c & 15];
            }
            const char* dbg_cls_name = bir_debug_class_name_for_isa(target);
            ObjcClass* dbg_cls = objc_class_from_pointer(const_cast<void*>(target));
            bir_diag_log(BIR_DIAG_WARN, "swiftmeta",
                         "rel BAD target=%p cell=%p suffix_len=%zu hex=%s len=%zu cls=%p clsname=%s raw=%p",
                         target, cell_addr, suffix_len, hexbuf2, type_name_length,
                         (void*)dbg_cls, dbg_cls_name ? dbg_cls_name : "(null)",
                         (dbg_cls ? dbg_cls->raw_class_obj : nullptr));
        }
        uintptr_t kind = kMetadataKindStruct;
        if (desc_kind == 0x10u) kind = kMetadataKindClass;
        else if (desc_kind == 0x12u) kind = kMetadataKindEnum;
        else if (desc_kind == 0x11u) kind = kMetadataKindStruct;
        const bool target_is_context_descriptor = target_ok && (desc_kind >= 0x10u && desc_kind <= 0x12u);

        {
            char hexbuf[80] = {};
            const size_t hn = (suffix_len < 28u) ? suffix_len : 28u;
            static const char* hd = "0123456789abcdef";
            for (size_t i = 0; i < hn; ++i) {
                const unsigned char c = static_cast<unsigned char>(suffix[i]);
                hexbuf[i * 2] = hd[c >> 4];
                hexbuf[i * 2 + 1] = hd[c & 15];
            }
            bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                         "rel target=%p flags=%08x kind=%u generic0=%p suffix_len=%zu hex=%s",
                         target, desc_flags, desc_kind, generic0, suffix_len, hexbuf);
        }
        std::string cache_key("rel:");
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(target));
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(generic0));
        append_raw_u64(cache_key, static_cast<uint64_t>(kind));
        cache_key.append(suffix, suffix_len);
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            auto it = g_mangled_type_cache.find(cache_key);
            if (it != g_mangled_type_cache.end()) return it->second;
        }
        if (target_is_context_descriptor && (desc_kind == 0x11u || desc_kind == 0x12u) &&
            generic0 == nullptr && suffix_len == 0u) {
            if (const void* sm = static_value_metadata_for_descriptor(target)) {
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                             "static value meta=%p desc=%p kind=%u", sm, target, desc_kind);
                std::lock_guard<std::mutex> lk(g_full_meta_mu);
                g_mangled_type_cache[cache_key] = sm;
                return sm;
            }
        }
        if (target_is_context_descriptor && (desc_kind == 0x11u || desc_kind == 0x12u) &&
            generic0 == nullptr && suffix_len == 2u &&
            suffix[0] == 'S' && (suffix[1] == 'g' || suffix[1] == 'q')) {
            if (const void* sm = static_value_metadata_for_descriptor(target)) {
                const void* om = bir_make_optional_metadata(sm);
                if (om) {
                    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                                 "static optional meta=%p elem=%p desc=%p", om, sm, target);
                    std::lock_guard<std::mutex> lk(g_full_meta_mu);
                    g_mangled_type_cache[cache_key] = om;
                    return om;
                }
            }
        }
        const bool is_protocol_desc = target_ok && desc_kind == 0x03u && bir_diag_is_module_address(target) != 0;
        const bool suffix_is_optional =
            (suffix_len >= 2u && suffix[0] == 'S' && suffix[1] == 'g') ||
            (suffix_len >= 4u && suffix[0] == '_' && suffix[1] == 'p' &&
             suffix[2] == 'S' && suffix[3] == 'g');
        const bool suffix_is_proto_existential =
            suffix_len >= 2u && suffix[0] == '_' && suffix[1] == 'p';

        uintptr_t final_kind = kind;
        size_t final_size = sizeof(void*);
        size_t final_stride = sizeof(void*);
        size_t final_align = alignof(void*);
        bool target_has_extra = false;
        if (suffix_is_proto_existential) {
            const bool cb = (desc_kind == 0x03u) && ((desc_flags & 0x10000u) == 0u);
            final_size = cb ? 16u : 40u;
            final_stride = final_size;
            final_align = 8u;
            final_kind = suffix_is_optional ? kMetadataKindOptional : kMetadataKindExistential;
        }

        SwiftFullMetadata* full = alloc_managed_full_metadata(
            final_kind, target, generic0, final_size, final_stride,
            static_cast<uint32_t>(final_align - 1u), 0x100u);
        if (!full) return builtin_singleton_metadata(0u);
        for (size_t gi = 1u; gi < 4u; ++gi) {
            if (generic_extra[gi]) {
                *reinterpret_cast<const void**>(full->abi_extra + 0x30u + gi * 8u) =
                    generic_extra[gi];
            }
        }

        // 解析字段类型布局：tag 0x01/0x02 为相对/间接类型描述符引用，其余为内联 mangling。
        std::function<void(const uint8_t*, size_t&, size_t&, int, bool*)> desc_layout;
        desc_layout = [&](const uint8_t* d, size_t& osz, size_t& oal, int depth, bool* extra_out) {
            osz = sizeof(void*); oal = alignof(void*);
            if (extra_out) *extra_out = false;
            if (!d || depth > 12 || !pointer_readable(d + 0x1c)) return;
            {
                size_t ssz = 0u, sst = 0u, sal = 8u; int sex = 0;
                if (bir_synthetic_descriptor_layout(d, &ssz, &sst, &sal, &sex)) {
                    osz = ssz; oal = (sal < 1u) ? 1u : sal;
                    if (extra_out) *extra_out = (sex != 0);
                    return;
                }
            }
            const uint32_t flags = *reinterpret_cast<const uint32_t*>(d);
            const uint32_t kind = flags & 0x1Fu;
            if (kind == 0x10u) { // class reference value
                osz = sizeof(void*); oal = alignof(void*);
                if (extra_out) *extra_out = true;
                return;
            }
            if (kind == 0x03u) { // protocol existential payload
                const bool class_bound = (flags & 0x10000u) == 0u;
                osz = class_bound ? 16u : 40u;
                oal = alignof(void*);
                if (extra_out) *extra_out = true;
                return;
            }
            if (kind != 0x11u && kind != 0x12u) return;
            const int32_t fields_rel = *reinterpret_cast<const int32_t*>(d + 0x10u);
            const uint8_t* fp = d + 0x10u + fields_rel;
            if (!pointer_readable(fp + 16)) return;
            uint16_t rec_size = 0u; uint32_t num_fields = 0u;
            memcpy(&rec_size, fp + 10u, sizeof(rec_size));
            memcpy(&num_fields, fp + 12u, sizeof(num_fields));
            if (rec_size < 8u || rec_size > 256u || num_fields > 256u) return;
            if (kind == 0x11u) { // struct
                size_t off = 0u, max_al = 1u;
                bool any_extra = false;
                for (uint32_t i = 0u; i < num_fields; ++i) {
                    const uint8_t* rec = fp + 16u + static_cast<size_t>(i) * rec_size;
                    if (!pointer_readable(rec + 8)) break;
                    int32_t trel = 0; memcpy(&trel, rec + 4u, sizeof(trel));
                    const uint8_t* tptr = rec + 4u + trel;
                    size_t fsz = sizeof(void*), fal = alignof(void*);
                    bool fextra = false;
                    const uint8_t tag = tptr[0];
                    if (tag == 0x01u || tag == 0x02u) {
                        int32_t r2 = 0; memcpy(&r2, tptr + 1u, sizeof(r2));
                        const uint8_t* cell = tptr + 1u + r2;
                        const uint8_t* fdesc = cell;
                        if (tag == 0x02u) { const void* p = nullptr; memcpy(&p, cell, sizeof(p)); fdesc = static_cast<const uint8_t*>(p); }
                        if (!static_vwt_layout_for_descriptor(fdesc, fsz, fal, fextra)) {
                            desc_layout(fdesc, fsz, fal, depth + 1, &fextra);
                        }
                    } else if (tptr[0] == 'S' && tptr[1] == 'S') {
                        fsz = 16u; fal = 8u; fextra = true;
                    } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sb") == 0) {
                        fsz = 1u; fal = 1u;
                    } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sd") == 0 ||
                               strcmp(reinterpret_cast<const char*>(tptr), "Si") == 0 ||
                               strcmp(reinterpret_cast<const char*>(tptr), "Sq") == 0) {
                        fsz = 8u; fal = 8u;
                    } else if (tag == 'S') {
                        fextra = true;
                    }
                    any_extra = any_extra || fextra;
                    off = (off + fal - 1u) & ~(fal - 1u);
                    off += fsz;
                    if (fal > max_al) max_al = fal;
                }
                osz = (off + max_al - 1u) & ~(max_al - 1u);
                oal = max_al;
                if (extra_out) *extra_out = any_extra;
                return;
            }
            // enum
            uint32_t payload_cases = 0u, empty_cases = 0u;
            memcpy(&payload_cases, d + 0x14u, sizeof(payload_cases));
            payload_cases &= 0x00FFFFFFu;
            memcpy(&empty_cases, d + 0x18u, sizeof(empty_cases));
            size_t max_payload = 0u, max_al = 1u;
            bool payload_extra = false;
            for (uint32_t i = 0u; i < num_fields; ++i) {
                const uint8_t* rec = fp + 16u + static_cast<size_t>(i) * rec_size;
                if (!pointer_readable(rec + 8)) break;
                int32_t trel = 0; memcpy(&trel, rec + 4u, sizeof(trel));
                const uint8_t* tptr = rec + 4u + trel;
                size_t fsz = sizeof(void*), fal = alignof(void*);
                bool fextra = false;
                const uint8_t tag = tptr[0];
                if (tag == 0x01u || tag == 0x02u) {
                    int32_t r2 = 0; memcpy(&r2, tptr + 1u, sizeof(r2));
                    const uint8_t* cell = tptr + 1u + r2;
                    const uint8_t* fdesc = cell;
                    if (tag == 0x02u) { const void* p = nullptr; memcpy(&p, cell, sizeof(p)); fdesc = static_cast<const uint8_t*>(p); }
                    if (!static_vwt_layout_for_descriptor(fdesc, fsz, fal, fextra)) {
                        desc_layout(fdesc, fsz, fal, depth + 1, &fextra);
                    }
                } else if (tptr[0] == 'S' && tptr[1] == 'S') {
                    fsz = 16u; fal = 8u; fextra = true;
                } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sb") == 0) {
                    fsz = 1u; fal = 1u;
                }
                if (fsz > max_payload) max_payload = fsz;
                if (fal > max_al) max_al = fal;
                payload_extra = payload_extra || fextra;
            }
            if (max_al < 1u) max_al = 1u;
            const uint32_t total_cases = payload_cases + empty_cases;
            if (payload_cases == 0u) {
                osz = (total_cases > 1u) ? 1u : 0u;
                oal = 1u;
            } else if (payload_cases == 1u) {
                osz = max_payload;
                if (total_cases > 1u && !payload_extra) osz += 1u;
                if (osz == 0u) osz = 1u;
                oal = max_al;
            } else {
                osz = max_payload;
                if (total_cases > 1u && !payload_extra) osz += 1u;
                if (osz == 0u) osz = 1u;
                oal = max_al;
            }
            if (extra_out) *extra_out = (payload_cases > 0u) && payload_extra;
        };
        std::function<void(const char*, size_t&, size_t&, int)> field_type_layout;
        field_type_layout = [&](const char* type_ptr, size_t& out_size, size_t& out_align, int depth) {
            out_size = sizeof(void*);
            out_align = alignof(void*);
            if (!type_ptr || depth > 12) return;
            if (!pointer_readable(type_ptr)) return;
            const uint8_t* tp = reinterpret_cast<const uint8_t*>(type_ptr);
            const uint8_t tag = tp[0];
            if (tag == 0x01u || tag == 0x02u) {
                int32_t rel = 0;
                memcpy(&rel, tp + 1, sizeof(rel));
                const uint8_t* slot = tp + 1 + rel;
                const void* fdesc = nullptr;
                if (tag == 0x01u) {
                    fdesc = slot;
                } else {
                    memcpy(&fdesc, slot, sizeof(fdesc));
                }
                if (!fdesc) return;
                {
                    size_t ssz = 0u, sst = 0u, sal = 8u; int sex = 0;
                    if (bir_synthetic_descriptor_layout(static_cast<const void*>(fdesc),
                                                        &ssz, &sst, &sal, &sex)) {
                        out_size = ssz; out_align = (sal < 1u) ? 1u : sal; return;
                    }
                }
                {
                    size_t ssz = 0u, sal = 8u; bool sextra = false;
                    if (static_vwt_layout_for_descriptor(fdesc, ssz, sal, sextra)) {
                        out_size = ssz; out_align = sal; return;
                    }
                }
                uint32_t fflags = 0u;
                memcpy(&fflags, fdesc, sizeof(fflags));
                const uint32_t fkind = fflags & 0x1Fu;
                if (fkind == 0x10u) { out_size = sizeof(void*); out_align = alignof(void*); return; }
                if (fkind == 0x03u) {
                    out_size = ((fflags & 0x10000u) == 0u) ? 16u : 40u;
                    out_align = alignof(void*);
                    return;
                }
                if (fkind == 0x11u || fkind == 0x12u) {
                    if (fkind == 0x11u) {
                        const int32_t name_rel = *reinterpret_cast<const int32_t*>(
                            static_cast<const uint8_t*>(fdesc) + 8);
                        const char* fname = reinterpret_cast<const char*>(
                            static_cast<const uint8_t*>(fdesc) + 8) + name_rel;
                        if (fname && strstr(fname, "opaque_pthread_mutex_t")) {
                            out_size = 64u; out_align = 8u; return;
                        }
                        if (fname && strstr(fname, "opaque_pthread_cond_t")) {
                            out_size = 48u; out_align = 8u; return;
                        }
                    }
                    desc_layout(static_cast<const uint8_t*>(fdesc), out_size, out_align, depth + 1, nullptr);
                    return;
                }
                if (fkind == 0x03u) {
                    out_size = ((fflags & 0x10000u) != 0u) ? 40u : 16u;
                    out_align = 8u;
                    return;
                }
                out_size = sizeof(void*); out_align = alignof(void*);
                return;
            }
            if (type_ptr[0] == 'x' && type_ptr[1] == '\0' && generic0 &&
                reinterpret_cast<uintptr_t>(generic0) >= 0x10000u) {
                const void* const* gm = static_cast<const void* const*>(generic0);
                const void* vwt = nullptr;
                if (pointer_readable(gm - 1)) memcpy(&vwt, gm - 1, sizeof(vwt));
                if (vwt && pointer_readable(vwt)) {
                    const SwiftTypeLayout* lay = reinterpret_cast<const SwiftTypeLayout*>(
                        static_cast<const uint8_t*>(vwt) + 0x40u);
                    if (lay->size > 0u && lay->size <= 4096u) {
                        out_size = lay->size;
                        out_align = (lay->flags >= 1u) ? (static_cast<size_t>(lay->flags) + 1u) : 1u;
                        if (out_align > 8u) out_align = 8u;
                        return;
                    }
                }
            }
            if (type_ptr[0] == 'S' && type_ptr[1] == 'S') {
                out_size = 16u; out_align = 8u; return;
            }
            if (strcmp(type_ptr, "Sb") == 0 || strcmp(type_ptr, "s4BoolV") == 0) {
                out_size = 1u; out_align = 1u; return;
            }
            if (strstr(type_ptr, "yyyyc") || strcmp(type_ptr, "yycSg") == 0) {
                out_size = 16u; out_align = 8u; return;
            }
            if (strcmp(type_ptr, "xSg") == 0 || strcmp(type_ptr, "SbSg") == 0) {
                // Optional<T>：额外居民类型（class/function/Bool/enum with extra）size==T，否则 size==T+1
                size_t arg_size = sizeof(void*);
                uint32_t arg_flags = 7u;
                uint32_t arg_extra = 0u;
                uintptr_t tkind = 0u;
                if (generic0 && reinterpret_cast<uintptr_t>(generic0) >= 0x10000u) {
                    tkind = *reinterpret_cast<const uintptr_t*>(generic0);
                    const void* const* gm = static_cast<const void* const*>(generic0);
                    const void* vwt = gm[-1];
                    if (vwt && reinterpret_cast<uintptr_t>(vwt) >= 0x10000u) {
                        const SwiftTypeLayout* lay = reinterpret_cast<const SwiftTypeLayout*>(
                            static_cast<const uint8_t*>(vwt) + 0x40u);
                        if (lay->size > 0u && lay->size <= 4096u) {
                            arg_size = lay->size;
                            arg_flags = lay->flags;
                            arg_extra = lay->extra_inhabitant_count;
                        }
                    }
                }
                const bool extra = (strcmp(type_ptr, "SbSg") == 0) || tkind == 0u || tkind == 0x302u ||
                                   tkind == 0x303u || arg_extra > 0u || (arg_size == 1u);
                out_size = extra ? arg_size : (arg_size + 1u);
                const size_t arg_align = (static_cast<size_t>(arg_flags & 0xFFu) + 1u);
                out_align = (arg_align >= 1u && arg_align <= 8u &&
                             (arg_align & (arg_align - 1u)) == 0u) ? arg_align : 8u;
                return;
            }
        };

        // 按类描述符的字段偏移向量位置写入每字段偏移（Swift 对象头 16 字节起）。
        // 仅对真正的 Swift context descriptor（class/struct/enum）解析字段；对已合成的
        // 运行时 metadata / nominal descriptor 记录跳过，避免把自定义字段误读为相对偏移。
        if (target_is_synth && desc_kind >= 0x10u && desc_kind <= 0x12u) {
            final_size = synth_size;
            final_stride = synth_stride;
            final_align = (synth_align < 1u) ? 1u : synth_align;
            target_has_extra = (synth_extra != 0);
            if (desc_kind == 0x10u) final_kind = kMetadataKindClass;
            else if (desc_kind == 0x12u) final_kind = kMetadataKindEnum;
            else final_kind = kMetadataKindStruct;
        } else if (target_is_context_descriptor) {
            const uint8_t* desc = static_cast<const uint8_t*>(target);
            if (desc_kind == 0x10u) {
                target_has_extra = true;
            }
            if (desc_kind == 0x12u) {
                size_t esz = 0u, eal = 1u;
                bool eextra = false;
                desc_layout(desc, esz, eal, 0, &eextra);
                target_has_extra = eextra;
                if (esz > 0u) {
                    final_size = esz;
                    final_stride = (esz + eal - 1u) & ~(eal - 1u);
                    final_align = eal;
                }
                final_kind = kMetadataKindEnum;
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                             "enum layout desc=%p size=%zu stride=%zu align=%zu",
                             desc, esz, final_stride, eal);
            }
            if (desc_kind == 0x11u) {
                size_t ss = 0u, sa = 1u; bool sx = false;
                desc_layout(desc, ss, sa, 0, &sx);
                target_has_extra = sx;
            }
            uint32_t num_fields = 0u, field_off_words = 0u;
            if (desc_kind == 0x10u) { // class
                memcpy(&num_fields, desc + 0x24, sizeof(num_fields));
                memcpy(&field_off_words, desc + 0x28, sizeof(field_off_words));
            } else if (desc_kind == 0x11u) { // struct
                memcpy(&num_fields, desc + 0x14, sizeof(num_fields));
                memcpy(&field_off_words, desc + 0x18, sizeof(field_off_words));
            }
            int32_t fields_rel = 0;
            memcpy(&fields_rel, desc + 0x10, sizeof(fields_rel));
            const uint8_t* fields = desc + 0x10 + fields_rel;
            uint16_t rec_size = 0u;
            if (pointer_readable(fields) && pointer_readable(fields + 11)) {
                memcpy(&rec_size, fields + 10, sizeof(rec_size));
            }
            if (rec_size >= 12u && num_fields > 0u && num_fields <= 64u &&
                field_off_words >= 2u) {
                size_t offset = (desc_kind == 0x11u) ? 0u : (sizeof(void*) * 2u);
                size_t max_align = 1u;
                for (uint32_t i = 0u; i < num_fields; ++i) {
                    const uint8_t* rec = fields + 16u + static_cast<size_t>(i) * rec_size;
                    if (!pointer_readable(rec) || !pointer_readable(rec + 8)) break;
                    int32_t type_rel = 0;
                    memcpy(&type_rel, rec + 4, sizeof(type_rel));
                    const char* type_name = reinterpret_cast<const char*>(rec + 4) + type_rel;
                    size_t f_size = sizeof(void*), f_align = alignof(void*);
                    field_type_layout(type_name, f_size, f_align, 0);
                    offset = (offset + f_align - 1u) & ~(f_align - 1u);
                    const size_t meta_off = static_cast<size_t>(field_off_words) * sizeof(void*) +
                                            static_cast<size_t>(i) * sizeof(void*);
                    if (meta_off >= 0x10u && meta_off + sizeof(void*) <= 0x120u) {
                        uint64_t val = static_cast<uint64_t>(offset);
                        memcpy(reinterpret_cast<uint8_t*>(&full->kind) + meta_off, &val, sizeof(val));
                    }
                    if (f_align > max_align) max_align = f_align;
                    offset += f_size;
                }
                if (desc_kind == 0x11u) {
                    final_size = align_up(offset, max_align);
                    final_stride = align_up(final_size, max_align);
                    final_align = max_align;
                    final_kind = kMetadataKindStruct;
                } else if (desc_kind == 0x10u) {
                    final_size = align_up(offset, max_align);
                    final_stride = align_up(final_size, max_align);
                    final_align = max_align;
                    final_kind = kMetadataKindClass;
                    const uint32_t inst_size = static_cast<uint32_t>(final_size);
                    const uint16_t inst_align_mask = static_cast<uint16_t>(
                        (max_align >= 1u) ? (max_align - 1u) : 0u);
                    memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x30u,
                           &inst_size, sizeof(inst_size));
                    memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x34u,
                           &inst_align_mask, sizeof(inst_align_mask));
                }
                if (num_fields > 0u) {
                    bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                                 "fields meta=%p offw=%u num=%u size=%zu",
                                 reinterpret_cast<void*>(&full->kind), field_off_words,
                                 num_fields, final_size);
                }
            } else {
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                             "fields SKIP meta=%p rec_size=%u num=%u offw=%u",
                             reinterpret_cast<void*>(&full->kind), rec_size, num_fields,
                             field_off_words);
            }
        }

        if (!suffix_is_proto_existential && suffix_is_optional) {
            if (desc_kind == 0x10u) {
                final_size = sizeof(void*);
                final_stride = sizeof(void*);
                final_align = alignof(void*);
            } else {
                const size_t payload_size = (final_size > 0u) ? final_size : sizeof(void*);
                const size_t opt_align = (final_align < 1u) ? 1u : final_align;
                if (target_has_extra) {
                    final_size = payload_size;
                } else {
                    final_size = payload_size + 1u;
                }
                final_stride = align_up(final_size, opt_align);
                final_align = opt_align;
            }
            final_kind = kMetadataKindOptional;
        }
        full->kind = final_kind;
        if (final_kind == kMetadataKindClass) {
            init_default_vwt(full->owned_vwt, sizeof(void*), sizeof(void*),
                             static_cast<uint32_t>(alignof(void*) - 1u), 0xFFFFu);
        } else {
            init_default_vwt(full->owned_vwt, final_size, final_stride,
                             static_cast<uint32_t>(final_align - 1u));
        }
        if (target_has_extra || suffix_is_proto_existential) {
            full->owned_vwt.layout.extra_inhabitant_count = 0x7FFFFFFFu;
        }
        {
            // Swift Array/Set 的内联存储类是 class metadata；guest 会从 metadata+0x30/0x34
            // 读取实例大小与对齐，用于 swift_allocObject(metadataSize + capacity*8)。
            // 对 stdlib 泛型存储类的相对元数据（后缀形如 y...G）补齐 class layout。
            bool looks_storage_class = false;
            if (suffix_len >= 3u && suffix[0] == 'y' && suffix[suffix_len - 1u] == 'G') {
                looks_storage_class = true;
            }
            if (!target_ok && suffix_len >= 3u && suffix[0] == 'y') {
                looks_storage_class = true;
            }
            if (looks_storage_class) {
                const uint32_t inst_size = 0x20u;
                const uint16_t inst_align_mask = 0x7u;
                memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x30u, &inst_size, sizeof(inst_size));
                memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x34u, &inst_align_mask, sizeof(inst_align_mask));
            }
        }
        if (final_kind == kMetadataKindClass && target_is_context_descriptor) {
            uintptr_t cls_vtable[64] = {};
            bir_collect_class_vtable_export(target, cls_vtable, 64u);
            for (size_t slot = 0u; slot < 64u; ++slot) {
                if (cls_vtable[slot] != 0u) {
                    const uintptr_t impl = cls_vtable[slot];
                    memcpy(reinterpret_cast<uint8_t*>(&full->kind) + slot * 8u,
                           &impl, sizeof(impl));
                    if (slot < 32u) {
                        bir_diag_log(BIR_DIAG_INFO, "vtab",
                                     "relfill desc=%p meta=%p slot=%zu impl=%p",
                                     target, &full->kind, slot, reinterpret_cast<void*>(impl));
                    }
                }
            }
        }
        const void* addr_point = &full->kind;
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            g_mangled_type_cache[cache_key] = addr_point;
            g_managed_metadata.insert(addr_point);
        }
        const void* slot50 = nullptr;
        memcpy(&slot50, static_cast<const uint8_t*>(addr_point) + 0x50, sizeof(slot50));
        {
            char tname[48] = {};
            if (target_is_context_descriptor) {
                const int32_t nrel = *reinterpret_cast<const int32_t*>(
                    static_cast<const uint8_t*>(target) + 8);
                const char* np = static_cast<const char*>(target) + 8 + nrel;
                if (np && pointer_readable(np) && np[0]) {
                    for (size_t i = 0; i < 40; ++i) {
                        const char c = np[i];
                        if (!c) break;
                        tname[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
                    }
                }
            }
            bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                         "rel alloc name=%s meta=%p kind=%x gen0=%p slot50=%p",
                         tname, addr_point, static_cast<unsigned>(desc_kind), generic0, slot50);
        }
        return addr_point;
    }

    const std::string mangled(type_name_start, type_name_length);
    {
        std::string printable;
        const size_t maxn = (mangled.size() < 120u) ? mangled.size() : 120u;
        for (size_t i = 0; i < maxn; ++i) {
            const unsigned char c = static_cast<unsigned char>(mangled[i]);
            printable.push_back((c >= 0x20u && c < 0x7fu) ? static_cast<char>(c) : '.');
        }
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "plain len=%zu name=%s arg0=%p context=%p",
                     type_name_length, printable.c_str(), arg0, context);
    }

    // Objective-C 类引用（plain 路径）：So<len><ClassName>C
    if (mangled.size() >= 4u && mangled[0] == 'S' && mangled[1] == 'o') {
        size_t q = 2u, nlen = 0u;
        while (q < mangled.size() && mangled[q] >= '0' && mangled[q] <= '9') {
            nlen = nlen * 10u + static_cast<size_t>(mangled[q] - '0');
            ++q;
            if (nlen > 4096u) break;
        }
        if (nlen > 0u && q + nlen == mangled.size() - 1u && mangled[q + nlen] == 'C') {
            const std::string cls_name = mangled.substr(q, nlen);
            if (const void* sm = swift_metadata_wrapper_for_objc_class_name(cls_name.c_str())) {
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                             "plain objc-class name=%s meta=%p", cls_name.c_str(), sm);
                return sm;
            }
        }
    }

    // 解析常见复合泛型名称：Array<Element>（Say<Element>G / Sa<Element>G）
    const void* effective_arg0 = arg0;
    const bool is_array_mangled =
        mangled.size() >= 4u && mangled[0] == 'S' && mangled[1] == 'a' &&
        mangled.back() == 'G' &&
        (mangled[2] == 'y' ? mangled.size() >= 5u : true);
    if (is_array_mangled && !effective_arg0) {
        const size_t begin = (mangled[2] == 'y') ? 3u : 2u;
        const size_t len = mangled.size() - begin - 1u;
        if (len > 0u) {
            // 必须在持有 g_full_meta_mu 之前递归解析，避免死锁
            const void* elem_meta = rt_swift_getTypeByMangledNameInContext(
                type_name_start + begin, len, context, nullptr);
            if (elem_meta) effective_arg0 = elem_meta;
        }
    }

    std::string cache_key = mangled;
    cache_key.push_back('\0');
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(context));
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(effective_arg0));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_mangled_type_cache.find(cache_key);
    if (it != g_mangled_type_cache.end()) {
        return it->second;
    }

    uintptr_t kind       = kMetadataKindStruct;
    size_t    size       = sizeof(void*);
    size_t    stride     = sizeof(void*);
    uint32_t  align_mask = static_cast<uint32_t>(alignof(void*) - 1u);
    builtin_mangled_layout(mangled, kind, size, stride, align_mask);

    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kind, context, effective_arg0, size, stride, align_mask, 64u);
    if (!full) {
        return builtin_singleton_metadata(0u);
    }
    if (is_array_mangled) {
        const uint32_t inst_size = 0x20u;
        const uint16_t inst_align_mask = 0x7u;
        memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x30u, &inst_size, sizeof(inst_size));
        memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x34u, &inst_align_mask, sizeof(inst_align_mask));
        full->owned_vwt.layout.extra_inhabitant_count = 0x7FFFFFFFu;
        const uint32_t marker = swift_refcount::kRefStorageMarker;
        memcpy(reinterpret_cast<uint8_t*>(&full->kind) + 0x1Cu, &marker, sizeof(marker));
    }
    if (mangled.size() >= 4u && mangled[0] == 'S' && mangled.back() == 'G' &&
        (mangled[1] == 'D' || mangled[1] == 'h')) {
        // Dictionary / Set 的存储指针也可用 0 表示空，具备额外居民
        full->owned_vwt.layout.extra_inhabitant_count = 0x7FFFFFFFu;
    }
    const void* addr_point = &full->kind;
    bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "plain alloc meta=%p desc_ctx=%p arg0=%p",
                 addr_point, context, effective_arg0);
    g_mangled_type_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getTypeByMangledNameInContextInMetadataState(
    size_t,
    const char* type_name_start,
    size_t type_name_length,
    const void* context,
    const void* const* generic_args) {
    return rt_swift_getTypeByMangledNameInContext(
        type_name_start, type_name_length, context, generic_args);
}

const void* get_function_metadata_impl(size_t flags,
                                       size_t num_params,
                                       const void* const* params,
                                       const void* result_type) {
    std::string key;
    key.reserve((3u + num_params) * sizeof(uint64_t));
    append_raw_u64(key, static_cast<uint64_t>(flags));
    append_raw_u64(key, static_cast<uint64_t>(num_params));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(result_type));
    for (size_t i = 0u; i < num_params; ++i) {
        append_raw_u64(key, reinterpret_cast<uintptr_t>(params ? params[i] : nullptr));
    }

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_func_meta_cache.find(key);
    if (it != g_func_meta_cache.end()) {
        return it->second;
    }

    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftFunctionMetadataRecord), kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftFunctionMetadataRecord));
    auto* rec = static_cast<SwiftFunctionMetadataRecord*>(mem);

    // FunctionTypeFlags 约定：convention 位于 bits 16..23（0=Swift 厚闭包 16B，1/2/3=Block/Thin/C 8B）
    const uint32_t convention = static_cast<uint32_t>((flags >> 16u) & 0xFFu);
    const size_t fn_size      = (convention == 0u) ? (2u * sizeof(void*)) : sizeof(void*);
    init_default_vwt(rec->owned_vwt,
                     fn_size,
                     fn_size,
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindFunction;
    rec->flags           = flags;
    rec->result_type     = result_type;
    for (size_t i = 0u; i < num_params && i < 4u; ++i) {
        rec->params[i] = params ? params[i] : nullptr;
    }

    const void* addr_point = &rec->kind;
    g_func_meta_cache[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getFunctionTypeMetadata0(size_t flags, const void* result_type) {
    return get_function_metadata_impl(flags, 0u, nullptr, result_type);
}

const void* rt_swift_getFunctionTypeMetadata1(size_t flags,
                                              const void* arg0,
                                              const void* result_type) {
    const void* params[1] = {arg0};
    return get_function_metadata_impl(flags, 1u, params, result_type);
}

const void* rt_swift_getFunctionTypeMetadata2(size_t flags,
                                              const void* arg0,
                                              const void* arg1,
                                              const void* result_type) {
    const void* params[2] = {arg0, arg1};
    return get_function_metadata_impl(flags, 2u, params, result_type);
}

const void* rt_swift_getFunctionTypeMetadata3(size_t flags,
                                              const void* arg0,
                                              const void* arg1,
                                              const void* arg2,
                                              const void* result_type) {
    const void* params[3] = {arg0, arg1, arg2};
    return get_function_metadata_impl(flags, 3u, params, result_type);
}

size_t rt_swift_getTupleTypeLayout2(SwiftTypeLayout* result,
                                    const SwiftTypeLayout* elt0,
                                    const SwiftTypeLayout* elt1) {
    size_t   s0 = 0u, st0 = 0u, a0 = 1u;
    uint32_t xi0 = 0u, f0 = 0u;
    size_t   s1 = 0u, st1 = 0u, a1 = 1u;
    uint32_t xi1 = 0u, f1 = 0u;
    read_type_layout_ptr(elt0, s0, st0, a0, xi0, f0);
    read_type_layout_ptr(elt1, s1, st1, a1, xi1, f1);

    const size_t offset1    = align_up(s0, a1);
    const size_t total_size = offset1 + s1;
    const size_t max_align  = (a0 > a1) ? a0 : a1;
    const size_t stride     = (total_size == 0u) ? 0u : align_up(total_size, max_align);

    if (result) {
        result->size   = total_size;
        result->stride = stride;
        const uint32_t combined_non_align = (f0 | f1) & ~0xFFu;
        result->flags  = combined_non_align | static_cast<uint32_t>((max_align - 1u) & 0xFFu);
        result->extra_inhabitant_count = (xi0 > xi1) ? xi0 : xi1;
    }
    return offset1;
}

SwiftOffsetPair rt_swift_getTupleTypeLayout3(SwiftTypeLayout* result,
                                             const SwiftTypeLayout* elt0,
                                             const SwiftTypeLayout* elt1,
                                             const SwiftTypeLayout* elt2) {
    SwiftTypeLayout partial{};
    const size_t offset1 = rt_swift_getTupleTypeLayout2(&partial, elt0, elt1);
    const size_t offset2 = rt_swift_getTupleTypeLayout2(result, &partial, elt2);
    return {offset1, offset2};
}

// @_dynamicReplacement 钩子：返回 nullptr 表示无活跃热替换，由调用方直接执行原函数体（避免自递归）
char* rt_swift_getFunctionReplacement(char**, char*) {
    return nullptr;
}

// ============================================================================
// 第八部分：Dynamic Cast 动态类型转换
// ============================================================================

bool is_objc_class_subclass_of(const void* candidate, const void* target) {
    if (!candidate || !target) return false;
    if (candidate == target) return true;
    if (!looks_like_objc_class(candidate)) return false;

    const auto* cur = static_cast<const ObjcClass*>(candidate);
    for (int hop = 0; cur && hop < 64; ++hop) {
        if (cur == target) return true;
        if (cur->superclass == cur) break;
        cur = cur->superclass;
    }
    return false;
}

bool is_swift_or_objc_subclass(const void* sub_meta, const void* target_meta) {
    if (!sub_meta || !target_meta) return false;
    if (sub_meta == target_meta) return true;

    // 检查 Swift 类继承记录
    {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        const void* cur = sub_meta;
        for (int hop = 0; cur && hop < 64; ++hop) {
            if (cur == target_meta) return true;
            auto it = g_class_superclass.find(cur);
            if (it == g_class_superclass.end() || it->second == cur) break;
            cur = it->second;
        }
    }

    // 检查 ObjC 类继承链
    return is_objc_class_subclass_of(sub_meta, target_meta);
}

const void* rt_swift_dynamicCastClass(const void* object, const void* target_type) {
    if (!object) return nullptr;
    if (!target_type) return object;
    if (is_tagged_or_null(object)) return nullptr;

    const void* obj_meta = static_cast<const SwiftHeapObject*>(object)->metadata;
    if (is_swift_or_objc_subclass(obj_meta, target_type)) {
        return object;
    }
    return nullptr;
}

const void* rt_swift_dynamicCastClassUnconditional(const void* object,
                                                   const void* target_type,
                                                   const char* file,
                                                   unsigned line,
                                                   unsigned column) {
    if (const void* hit = rt_swift_dynamicCastClass(object, target_type)) {
        return hit;
    }
    fprintf(stderr,
            "[bir/swift] swift_dynamicCastClassUnconditional fallback at %s:%u:%u (obj=%p, target=%p)\n",
            file ? file : "<unknown>",
            line,
            column,
            object,
            target_type);
    return object;
}

const void* rt_swift_dynamicCastMetatype(const void* source_type, const void* target_type) {
    if (!source_type || !target_type) return nullptr;
    if (is_swift_or_objc_subclass(source_type, target_type)) {
        return source_type;
    }
    return nullptr;
}

const void* rt_swift_dynamicCastObjCClass(const void* object, const void* target_type) {
    if (!object) return nullptr;
    if (!target_type) return object;
    if (is_tagged_or_null(object)) return nullptr;

    const void* obj_isa = static_cast<const SwiftHeapObject*>(object)->metadata;
    if (obj_isa == target_type) return object;
    if (is_objc_class_subclass_of(obj_isa, target_type)) return object;

    // 若注册了 ObjC 目标类名，按继承链类名比对兜底
    if (looks_like_objc_class(obj_isa) && looks_like_objc_class(target_type)) {
        const auto* target_cls = static_cast<const ObjcClass*>(target_type);
        const auto* cur        = static_cast<const ObjcClass*>(obj_isa);
        for (int hop = 0; cur && hop < 64; ++hop) {
            if (cur->name == target_cls->name) return object;
            if (cur->superclass == cur) break;
            cur = cur->superclass;
        }
    }
    return nullptr;
}

const void* rt_swift_dynamicCastObjCClassUnconditional(const void* object,
                                                       const void* target_type,
                                                       const char* file,
                                                       unsigned line,
                                                       unsigned column) {
    if (const void* hit = rt_swift_dynamicCastObjCClass(object, target_type)) {
        return hit;
    }
    fprintf(stderr,
            "[bir/swift] swift_dynamicCastObjCClassUnconditional fallback at %s:%u:%u (obj=%p, target=%p)\n",
            file ? file : "<unknown>",
            line,
            column,
            object,
            target_type);
    return object;
}

const void* rt_swift_dynamicCastObjCProtocolConditional(const void* object,
                                                        size_t num_protocols,
                                                        const void* const* protocols) {
    if (!object) return nullptr;
    if (num_protocols == 0u || !protocols) return object;
    if (void* imp = bir_objc_lookup_imp(const_cast<void*>(object), "conformsToProtocol:")) {
        auto fn = reinterpret_cast<int (*)(void*, const char*, const void*)>(imp);
        for (size_t i = 0u; i < num_protocols; ++i) {
            if (protocols[i] && fn(const_cast<void*>(object), "conformsToProtocol:", protocols[i]) == 0) {
                return nullptr;
            }
        }
    }
    return object;
}

const void* rt_swift_dynamicCastObjCProtocolUnconditional(const void* object,
                                                          size_t num_protocols,
                                                          const void* const* protocols,
                                                          const char*,
                                                          unsigned,
                                                          unsigned) {
    if (const void* hit = rt_swift_dynamicCastObjCProtocolConditional(object, num_protocols, protocols)) {
        return hit;
    }
    return object;
}

void copy_or_take_value(void* dest, void* src, const void* type, bool is_take) {
    const SwiftValueWitnessTable* vwt = try_get_vwt(type);
    if (vwt) {
        if (is_take && vwt->initialize_with_take) {
            vwt->initialize_with_take(dest, src, type);
            return;
        }
        if (!is_take && vwt->initialize_with_copy) {
            vwt->initialize_with_copy(dest, src, type);
            return;
        }
        if (vwt->layout.size > 0u) {
            memcpy(dest, src, vwt->layout.size);
        }
        return;
    }
    memcpy(dest, src, sizeof(void*));
}

bool rt_swift_dynamicCast(void* dest,
                          void* src,
                          const void* src_type,
                          const void* target_type,
                          size_t flags) {
    if (!dest || !src) return false;
    const bool is_take = (flags & kCastFlagTakeOnSuccess) != 0u;

    // 1. 精确类型一致
    if (src_type == target_type) {
        copy_or_take_value(dest, src, target_type, is_take);
        return true;
    }

    const uintptr_t src_kind =
        is_valid_user_ptr(src_type) ? *static_cast<const uintptr_t*>(src_type) : kMetadataKindStruct;
    const uintptr_t dst_kind =
        is_valid_user_ptr(target_type) ? *static_cast<const uintptr_t*>(target_type) : kMetadataKindStruct;

    // 2. Opaque Existential（如 Any）拆箱
    if (src_kind == kMetadataKindExistential) {
        const void* dyn_type = reinterpret_cast<const void* const*>(src)[3];
        if (dyn_type && (dyn_type == target_type || is_swift_or_objc_subclass(dyn_type, target_type))) {
            size_t   d_sz = sizeof(void*), d_st = sizeof(void*), d_al = alignof(void*);
            uint32_t d_xi = 0u;
            read_type_layout_from_metadata(dyn_type, d_sz, d_st, d_al, d_xi);
            if (d_sz <= 3u * sizeof(void*)) {
                copy_or_take_value(dest, src, target_type, is_take);
            } else {
                auto* box = *reinterpret_cast<SwiftHeapObject**>(src);
                void* payload = box ? rt_swift_projectBox(box) : src;
                copy_or_take_value(dest, payload, target_type, is_take);
            }
            return true;
        }
    }

    // 3. 装箱进入 Any（无协议约束的 Existential）
    if (dst_kind == kMetadataKindExistential && is_valid_user_ptr(target_type)) {
        const uint32_t num_protos =
            reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(target_type) + 12u)[0];
        if (num_protos == 0u) {
            memset(dest, 0, 4u * sizeof(void*));
            size_t   s_sz = sizeof(void*), s_st = sizeof(void*), s_al = alignof(void*);
            uint32_t s_xi = 0u;
            read_type_layout_from_metadata(src_type, s_sz, s_st, s_al, s_xi);
            if (s_sz <= 3u * sizeof(void*)) {
                copy_or_take_value(dest, src, src_type, is_take);
            } else {
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "dyncast box dest=%p src=%p src_type=%p target=%p flags=%zx ra=%p",
                             dest, src, src_type, target_type, flags, __builtin_return_address(0));
                SwiftBoxPair boxed = alloc_box_internal(src_type, 0u);
                if (boxed.object && boxed.buffer) {
                    copy_or_take_value(boxed.buffer, src, src_type, is_take);
                    *reinterpret_cast<SwiftHeapObject**>(dest) = boxed.object;
                }
            }
            reinterpret_cast<const void**>(dest)[3] = src_type;
            return true;
        }
    }

    // 4. 类继承层次转换（src 存放对象指针）
    if ((src_kind == kMetadataKindClass || src_kind == kMetadataKindObjCClassWrapper ||
         looks_like_objc_class(src_type)) &&
        (dst_kind == kMetadataKindClass || dst_kind == kMetadataKindObjCClassWrapper ||
         looks_like_objc_class(target_type))) {
        void* obj = *reinterpret_cast<void**>(src);
        if (obj) {
            const void* actual_target = rt_swift_getObjCClassFromMetadata(target_type);
            if (rt_swift_dynamicCastClass(obj, actual_target) ||
                rt_swift_dynamicCastObjCClass(obj, actual_target)) {
                *reinterpret_cast<void**>(dest) = obj;
                if (!is_take) {
                    rt_swift_unknownObjectRetain_n(obj, 1);
                }
                return true;
            }
        }
    }

    // 5. 失败清理
    if ((flags & kCastFlagDestroyOnFailure) != 0u) {
        if (const SwiftValueWitnessTable* vwt = try_get_vwt(src_type)) {
            if (vwt->destroy) vwt->destroy(src, src_type);
        }
    }
    if ((flags & kCastFlagUnconditional) != 0u) {
        fprintf(stderr,
                "[bir/swift] swift_dynamicCast unconditional failure (srcType=%p, targetType=%p)\n",
                src_type,
                target_type);
    }
    return false;
}

// ============================================================================
// 第九部分：单负载 / 多负载 Enum Metadata 布局与 Tag 编解码
// ============================================================================

size_t compute_single_payload_extra_tag_bytes(size_t payload_size,
                                              uint32_t empty_cases,
                                              uint32_t extra_inhabitants) {
    if (empty_cases <= extra_inhabitants) {
        return 0u;
    }
    const uint64_t remaining = static_cast<uint64_t>(empty_cases - extra_inhabitants);
    uint64_t extra_tag_values = 0u;
    if (payload_size == 0u) {
        extra_tag_values = remaining;
    } else if (payload_size >= 4u) {
        extra_tag_values = 1u;
    } else {
        const uint64_t payload_capacity = 1ull << (payload_size * 8u);
        extra_tag_values = (remaining + payload_capacity - 1u) / payload_capacity;
    }
    if (extra_tag_values == 0u) return 0u;
    if (extra_tag_values < 256u) return 1u;
    if (extra_tag_values < 65536u) return 2u;
    return 4u;
}

uint32_t read_le_uint(const uint8_t* p, size_t nbytes) {
    uint32_t v = 0u;
    const size_t n = (nbytes > 4u) ? 4u : nbytes;
    for (size_t i = 0u; i < n; ++i) {
        v |= static_cast<uint32_t>(p[i]) << (i * 8u);
    }
    return v;
}

void write_le_uint(uint8_t* p, size_t nbytes, uint32_t v) {
    const size_t n = (nbytes > 4u) ? 4u : nbytes;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

void rt_swift_initEnumMetadataSinglePayload(void* self,
                                            size_t,
                                            const void* payload_layout,
                                            unsigned empty_cases) {
    size_t   p_size   = 0u;
    size_t   p_stride = 0u;
    size_t   p_align  = 1u;
    uint32_t p_xi     = 0u;
    uint32_t p_flags  = 0u;
    if (payload_layout) {
        read_type_layout_ptr(payload_layout, p_size, p_stride, p_align, p_xi, p_flags);
    }

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(p_size, empty_cases, p_xi);
    const size_t total_size   = p_size + extra_bytes;
    const size_t total_stride =
        (total_size == 0u) ? 1u : align_up(total_size, p_align);

    if (!self) return;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_enum_layouts[self] = SwiftEnumLayoutInfo{
        p_size, extra_bytes, p_xi, empty_cases, 1u, total_size, total_stride, p_align};

    if (g_managed_metadata.count(self) != 0u) {
        auto* full = reinterpret_cast<SwiftFullMetadata*>(
            static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
        full->kind                    = kMetadataKindEnum;
        full->owned_vwt.layout.size   = total_size;
        full->owned_vwt.layout.stride = total_stride;
        full->owned_vwt.layout.flags  = static_cast<uint32_t>(((p_align - 1u) & 0xFFu) | (total_size > 24u ? 0x20000u : 0u));
    }
}

void rt_swift_initEnumMetadataMultiPayload(void* self,
                                           size_t,
                                           unsigned num_payloads,
                                           const void* const* payload_types) {
    size_t max_payload_size = 0u;
    size_t max_align        = 1u;
    for (unsigned i = 0u; i < num_payloads; ++i) {
        size_t   p_size = 0u, p_stride = 0u, p_align = 1u;
        uint32_t p_xi = 0u, p_flags = 0u;
        read_type_layout_ptr(
            payload_types ? payload_types[i] : nullptr, p_size, p_stride, p_align, p_xi, p_flags);
        if (p_size > max_payload_size) max_payload_size = p_size;
        if (p_align > max_align) max_align = p_align;
    }

    size_t extra_bytes = 1u;
    if (num_payloads >= 65535u) {
        extra_bytes = 4u;
    } else if (num_payloads >= 255u) {
        extra_bytes = 2u;
    }

    const size_t total_size   = max_payload_size + extra_bytes;
    const size_t total_stride = (total_size == 0u) ? 1u : align_up(total_size, max_align);

    if (!self) return;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_enum_layouts[self] = SwiftEnumLayoutInfo{
        max_payload_size, extra_bytes, 0u, 0u, num_payloads, total_size, total_stride, max_align};

    if (g_managed_metadata.count(self) != 0u) {
        auto* full = reinterpret_cast<SwiftFullMetadata*>(
            static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
        full->kind                    = kMetadataKindEnum;
        full->owned_vwt.layout.size   = total_size;
        full->owned_vwt.layout.stride = total_stride;
        full->owned_vwt.layout.flags  = static_cast<uint32_t>(((max_align - 1u) & 0xFFu) | (total_size > 24u ? 0x20000u : 0u));
    }
}

using GetExtraInhabitantTagFn =
    unsigned (*)(const void* value, unsigned num_extra_inhabitants, const void* payload_type);
using StoreExtraInhabitantTagFn =
    void (*)(void* value, unsigned which_case, unsigned num_extra_inhabitants, const void* payload_type);

unsigned rt_swift_getEnumTagSinglePayloadGeneric(const void* value,
                                                 unsigned empty_cases,
                                                 const void* payload_type,
                                                 GetExtraInhabitantTagFn get_xi_tag) {
    if (!value) return 0u;
    size_t   payload_size = sizeof(void*), payload_stride = sizeof(void*), payload_align = alignof(void*);
    uint32_t payload_xi   = 0u;
    read_type_layout_from_metadata(payload_type, payload_size, payload_stride, payload_align, payload_xi);

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(payload_size, empty_cases, payload_xi);
    const auto* raw = static_cast<const uint8_t*>(value);

    if (extra_bytes > 0u) {
        const uint32_t extra_tag = read_le_uint(raw + payload_size, extra_bytes);
        if (extra_tag != 0u) {
            uint32_t case_idx = 0u;
            if (payload_size == 0u) {
                case_idx = extra_tag - 1u;
            } else if (payload_size >= 4u) {
                case_idx = read_le_uint(raw, 4u);
            } else {
                const uint32_t payload_idx = read_le_uint(raw, payload_size);
                case_idx = ((extra_tag - 1u) << (payload_size * 8u)) | payload_idx;
            }
            return payload_xi + 1u + case_idx;
        }
    }

    if (payload_xi > 0u && get_xi_tag) {
        return get_xi_tag(value, payload_xi, payload_type);
    }
    return 0u;
}

void rt_swift_storeEnumTagSinglePayloadGeneric(void* value,
                                               unsigned which_case,
                                               unsigned empty_cases,
                                               const void* payload_type,
                                               StoreExtraInhabitantTagFn store_xi_tag) {
    if (!value) return;
    size_t   payload_size = sizeof(void*), payload_stride = sizeof(void*), payload_align = alignof(void*);
    uint32_t payload_xi   = 0u;
    read_type_layout_from_metadata(payload_type, payload_size, payload_stride, payload_align, payload_xi);

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(payload_size, empty_cases, payload_xi);
    auto* raw = static_cast<uint8_t*>(value);

    if (which_case == 0u) {
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 0u);
        }
        return;
    }

    if (which_case <= payload_xi) {
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 0u);
        }
        if (store_xi_tag) {
            store_xi_tag(value, which_case, payload_xi, payload_type);
        }
        return;
    }

    const uint32_t idx = which_case - payload_xi - 1u;
    if (payload_size > 0u) {
        memset(raw, 0, payload_size);
    }

    if (payload_size == 0u) {
        if (extra_bytes > 0u) {
            write_le_uint(raw, extra_bytes, idx + 1u);
        }
    } else if (payload_size >= 4u) {
        write_le_uint(raw, 4u, idx);
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 1u);
        }
    } else {
        const unsigned bits        = static_cast<unsigned>(payload_size * 8u);
        const uint32_t payload_idx = idx & ((1u << bits) - 1u);
        const uint32_t extra_tag   = (idx >> bits) + 1u;
        write_le_uint(raw, payload_size, payload_idx);
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, extra_tag);
        }
    }
}

unsigned rt_swift_getEnumCaseMultiPayload(const void* value, const void* enum_type) {
    if (!value) return 0u;
    const auto* raw = static_cast<const uint8_t*>(value);

    SwiftEnumLayoutInfo info{};
    bool found = false;
    if (enum_type) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_enum_layouts.find(enum_type);
        if (it != g_enum_layouts.end()) {
            info  = it->second;
            found = true;
        }
    }

    if (found && info.extra_tag_bytes > 0u) {
        const uint32_t tag = read_le_uint(raw + info.payload_size, info.extra_tag_bytes);
        if (tag < info.payload_cases || info.payload_size == 0u) {
            return tag;
        }
        const uint32_t empty_idx = read_le_uint(raw, info.payload_size);
        return info.payload_cases + empty_idx;
    }

    if (const SwiftValueWitnessTable* vwt = try_get_vwt(enum_type)) {
        if (vwt->layout.size > 0u) {
            return static_cast<unsigned>(raw[vwt->layout.size - 1u]);
        }
    }
    return 0u;
}

void rt_swift_storeEnumTagMultiPayload(void* value, const void* enum_type, unsigned which_case) {
    if (!value) return;
    auto* raw = static_cast<uint8_t*>(value);

    SwiftEnumLayoutInfo info{};
    bool found = false;
    if (enum_type) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_enum_layouts.find(enum_type);
        if (it != g_enum_layouts.end()) {
            info  = it->second;
            found = true;
        }
    }

    if (found && info.extra_tag_bytes > 0u) {
        if (which_case < info.payload_cases || info.payload_size == 0u) {
            write_le_uint(raw + info.payload_size, info.extra_tag_bytes, which_case);
            return;
        }
        const uint32_t empty_idx = which_case - info.payload_cases;
        memset(raw, 0, info.payload_size);
        write_le_uint(raw, info.payload_size, empty_idx);
        write_le_uint(raw + info.payload_size, info.extra_tag_bytes, info.payload_cases);
        return;
    }

    if (const SwiftValueWitnessTable* vwt = try_get_vwt(enum_type)) {
        if (vwt->layout.size > 0u) {
            raw[vwt->layout.size - 1u] = static_cast<uint8_t>(which_case & 0xFFu);
        }
    }
}

// ============================================================================
// 第十部分：KeyPath 实现
// ============================================================================

void* rt_swift_getKeyPath(const void* pattern, const void* arguments) {
    if (!arguments && pattern) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_keypath_cache.find(pattern);
        if (it != g_keypath_cache.end()) {
            retain_heap_object_n(&it->second->header, 1);
            return it->second;
        }
    }

    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftKeyPathObject), kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftKeyPathObject));
    auto* kp = static_cast<SwiftKeyPathObject*>(mem);
    kp->header.metadata = builtin_singleton_metadata(3u);
    kp->header.refcount.store(1, std::memory_order_relaxed);
    kp->magic       = kSwiftKeyPathMagic;
    kp->pattern     = pattern;
    kp->arguments   = arguments;
    kp->byte_offset = 0u;
    kp->has_offset  = 0u;

    // 解析标准 Swift KeyPath 模版中的首组件存储属性偏移（struct=1 / class=3）
    if (is_valid_user_ptr(pattern)) {
        const auto* words = static_cast<const uint32_t*>(pattern);
        // words[0..2] = kvc/root/leaf 相对偏移，words[3] = buffer header，words[4] = 第一组件头
        const uint32_t buf_hdr  = words[3];
        const uint32_t buf_size = buf_hdr & 0x00FFFFFFu;
        if (buf_size >= 4u && buf_size <= 4096u) {
            const uint32_t comp_hdr  = words[4];
            const uint32_t comp_kind = (comp_hdr >> 24u) & 0x7Fu;
            const uint32_t payload   = comp_hdr & 0x00FFFFFFu;
            if (comp_kind == 1u || comp_kind == 3u) {
                if (payload < 0x00FFFFFEu) {
                    kp->byte_offset = payload;
                    kp->has_offset  = 1u;
                } else if (payload == 0x00FFFFFFu && buf_size >= 8u) {
                    kp->byte_offset = words[5];
                    kp->has_offset  = 1u;
                }
            }
        }
    }

    if (!arguments && pattern) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        g_keypath_cache[pattern] = kp;
        // 缓存持有一份额外引用，调用方持有一份返回引用
        kp->header.refcount.fetch_add(1, std::memory_order_relaxed);
    }
    return kp;
}

void rt_swift_getAtKeyPath(void* result, const void* root, const void* key_path) {
    if (!result || !root) return;
    size_t offset = 0u;
    if (is_valid_user_ptr(key_path)) {
        const auto* kp = static_cast<const SwiftKeyPathObject*>(key_path);
        if (kp->magic == kSwiftKeyPathMagic && kp->has_offset != 0u) {
            offset = kp->byte_offset;
        }
    }
    memcpy(result, static_cast<const uint8_t*>(root) + offset, sizeof(void*));
}

// ============================================================================
// 第十一部分：Concurrency（Continuation / Coroutine / Task 切换与取消）
// ============================================================================

void* rt_swift_continuation_init(void* context, size_t flags) {
    void* current_task = nullptr;
    if (void* fn = bir_resolve_swift_ext_symbol("swift_getCurrentAsyncTask")) {
        current_task = reinterpret_cast<void* (*)()>(fn)();
    }
    void* handle = current_task ? current_task : context;
    if (!handle) {
        handle = &g_swift_force_load_anchor;
    }

    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    SwiftContinuationState state{};
    state.context   = context;
    state.flags     = flags;
    state.resumed   = false;
    state.has_error = false;
    state.error_obj = nullptr;
    g_continuations[handle] = state;
    if (context && context != handle) {
        g_continuations[context] = state;
    }
    return handle;
}

void rt_swift_continuation_await(void* context) {
    if (!context) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto it = g_continuations.find(context);
    if (it != g_continuations.end() && it->second.resumed) {
        g_continuations.erase(it);
    }
}

void rt_swift_continuation_resume(void* task) {
    if (!task) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto& st = g_continuations[task];
    st.resumed   = true;
    st.has_error = false;
    st.error_obj = nullptr;
    if (st.context && st.context != task) {
        auto& ctx_st = g_continuations[st.context];
        ctx_st.resumed   = true;
        ctx_st.has_error = false;
        ctx_st.error_obj = nullptr;
    }
}

void rt_swift_continuation_throwingResume(void* task) {
    rt_swift_continuation_resume(task);
}

void rt_swift_continuation_throwingResumeWithError(void* task, void* error) {
    if (!task) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto& st = g_continuations[task];
    st.resumed   = true;
    st.has_error = true;
    st.error_obj = error;
    if (st.context && st.context != task) {
        auto& ctx_st = g_continuations[st.context];
        ctx_st.resumed   = true;
        ctx_st.has_error = true;
        ctx_st.error_obj = error;
    }
}

void* rt_swift_coroFrameAlloc(size_t size, uint64_t) {
    if (size > kSwiftMaxAllocBytes) return nullptr;
    const size_t alloc_size = (size == 0u) ? kSwiftDefaultAlign : align_up(size, kSwiftDefaultAlign);
    void* mem = nullptr;
    mem = bir::low_alloc(alloc_size, kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, alloc_size);
    return mem;
}

void rt_swift_coroFrameDealloc(void* frame) {
    if (frame) bir::low_free(frame);
}

void rt_swift_task_switch(void*, void*, void* new_executor_identity, void*) {
    g_tls_executor_id = new_executor_identity;
}

void* rt_swift_task_addCancellationHandler(void (*handler)(void*), void* context) {
    auto* node = new SwiftCancellationHandlerNode();
    node->handler = handler;
    node->context = context;
    node->next    = g_tls_cancel_head;
    g_tls_cancel_head = node;
    {
        std::lock_guard<std::mutex> lk(g_concurrency_mu);
        g_live_cancel_handlers.insert(node);
    }
    return node;
}

void rt_swift_task_removeCancellationHandler(void* record) {
    if (!record) return;
    auto* target = static_cast<SwiftCancellationHandlerNode*>(record);
    {
        std::lock_guard<std::mutex> lk(g_concurrency_mu);
        if (g_live_cancel_handlers.erase(target) == 0u) {
            return;
        }
    }
    SwiftCancellationHandlerNode** cur = &g_tls_cancel_head;
    while (*cur) {
        if (*cur == target) {
            *cur = target->next;
            break;
        }
        cur = &((*cur)->next);
    }
    delete target;
}

// ============================================================================
// 第十二部分：唯一引用判定、逃逸闭包检查与密码学随机源
// ============================================================================

bool rt_swift_isUniquelyReferencedNonObjC_nonNull(const void* object) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) {
        return false;
    }
    if (looks_like_objc_instance(object)) {
        return false;
    }
    const auto* heap_obj = static_cast<const SwiftHeapObject*>(object);
    return heap_obj->refcount.load(std::memory_order_acquire) == 1;
}

bool rt_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject(uintptr_t bits) {
    if (bits == 0u) return false;
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitCocoa | kBridgeObjBitSmall)) != 0u) {
        return false;
    }
    if ((bits & 0x7u) != 0u) return false;
    const void* ptr = reinterpret_cast<const void*>(bits);
    return rt_swift_isUniquelyReferencedNonObjC_nonNull(ptr);
}

bool rt_swift_isEscapingClosureAtFileLocation(const void* object,
                                              const char* filename,
                                              int32_t filename_length,
                                              int32_t line,
                                              int32_t column,
                                              unsigned) {
    if (!object || is_tagged_or_null(object)) {
        return false;
    }
    const bool unique = rt_swift_isUniquelyReferencedNonObjC_nonNull(object);
    if (!unique) {
        if (filename && filename_length > 0 && filename_length < 4096) {
            fprintf(stderr,
                    "[bir/swift] escaping closure check triggered at %.*s:%d:%d\n",
                    filename_length,
                    filename,
                    line,
                    column);
        }
        return true;
    }
    return false;
}

void rt_swift_stdlib_random(void* buf, intptr_t nbytes) {
    if (!buf || nbytes <= 0) return;
    const size_t total = static_cast<size_t>(nbytes);
#if defined(__APPLE__) || defined(__ANDROID__)
    arc4random_buf(buf, total);
#else
    auto* out = static_cast<uint8_t*>(buf);
    size_t filled = 0u;
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        while (filled < total) {
            const ssize_t r = read(fd, out + filled, total - filled);
            if (r <= 0) break;
            filled += static_cast<size_t>(r);
        }
        close(fd);
    }
    if (filled < total) {
        static std::atomic<uint64_t> s_fallback_seed{0x9E3779B97F4A7C15ull};
        uint64_t x = s_fallback_seed.fetch_add(0xBF58476D1CE4E5B9ull, std::memory_order_relaxed) ^
                     reinterpret_cast<uintptr_t>(buf);
        while (filled < total) {
            x ^= x >> 12u;
            x ^= x << 25u;
            x ^= x >> 27u;
            const uint64_t r = x * 0x2545F4914F6CDD1Dull;
            const size_t chunk = (total - filled < sizeof(r)) ? (total - filled) : sizeof(r);
            memcpy(out + filled, &r, chunk);
            filled += chunk;
        }
    }
#endif
}

} // namespace
extern "C" void* bir_runtime_make_error_object() {
    SwiftBoxPair p = rt_swift_allocError(nullptr, nullptr, nullptr, false);
    return p.object;
}
} // namespace bir

// ============================================================================
// 统一符号解析入口（支持可选前导 '_' / '__'）
// ============================================================================

extern "C" void* bir_swift_empty_array_storage() {
    return bir::empty_array_storage_addr();
}

extern "C" void* bir_swift_empty_set_storage() {
    bir::ensure_empty_singletons_initialized();
    return &bir::g_empty_set_singleton;
}

extern "C" void* bir_swift_empty_dictionary_storage() {
    void* r = bir::empty_dictionary_storage_addr();
    bir_diag_log(BIR_DIAG_INFO, "dictinit", "empty_dict ptr=%p ra=%p", r, __builtin_return_address(0));
    return r;
}

extern "C" bool bir_swift_isClassType_impl(const void* metadata) {
    if (!metadata) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(metadata);
    const uintptr_t top8 = bits >> 56;
    if (top8 != 0u && top8 != 0xB4u) return false;
    const uintptr_t kind = *reinterpret_cast<const uintptr_t*>(metadata);
    return (kind & 0xFFu) == 0u;
}

static const void* widgetkit_meta_singleton(uintptr_t kind, size_t size) {
    bool* dummy = nullptr; (void)dummy;
    static const void* class_meta = nullptr;
    static const void* info_meta = nullptr;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (kind == 0u) {
        if (!class_meta) {
            bir::SwiftFullMetadata* f = bir::alloc_managed_full_metadata(
                0u, nullptr, nullptr, size, size, 7u, 0x100u);
            if (f) class_meta = &f->kind;
        }
        return class_meta;
    }
    if (!info_meta) {
        bir::SwiftFullMetadata* f = bir::alloc_managed_full_metadata(
            0x200u, nullptr, nullptr, size, size, 7u, 0x100u);
        if (f) info_meta = &f->kind;
    }
    return info_meta;
}

struct WidgetKitDummyObject {
    const void* metadata;
    long long refcount;
};

extern "C" const void* bir_widgetkit_info_meta() {
    return widgetkit_meta_singleton(0x200u, 48u);
}
extern "C" const void* bir_widgetkit_center_meta() {
    return widgetkit_meta_singleton(0u, 16u);
}
extern "C" void* bir_widgetkit_center_shared() {
    static WidgetKitDummyObject obj = {nullptr, (1ll << 50)};
    if (!obj.metadata) obj.metadata = bir_widgetkit_center_meta();
    return &obj;
}
extern "C" void bir_widgetkit_noop_method() {}

extern "C" void* bir_resolve_swift_full_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    const char* no_leading = s;
    while (*no_leading == '_') ++no_leading;

    if (strncmp(no_leading, "$s9WidgetKit", 12u) == 0) {
        if (strcmp(no_leading, "$s9WidgetKit0A4InfoVMa") == 0)
            return reinterpret_cast<void*>(bir_widgetkit_info_meta);
        if (strcmp(no_leading, "$s9WidgetKit0A6CenterCMa") == 0)
            return reinterpret_cast<void*>(bir_widgetkit_center_meta);
        if (strcmp(no_leading, "$s9WidgetKit0A6CenterC6sharedACvgZ") == 0)
            return reinterpret_cast<void*>(bir_widgetkit_center_shared);
        if (strstr(no_leading, "0A6CenterC24getCurrentConfigurations") != nullptr ||
            strstr(no_leading, "0A6CenterC18reloadAllTimelines") != nullptr)
            return reinterpret_cast<void*>(bir_widgetkit_noop_method);
    }

    if (strcmp(no_leading, "swift_isClassType") == 0) {
        return reinterpret_cast<void*>(&bir_swift_isClassType_impl);
    }

    // 1. 单例存储与 _swift_FORCE_LOAD_$_* 链接锚点
    if (strcmp(no_leading, "swiftEmptyArrayStorage") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_array_storage;
    }
    if (strcmp(no_leading, "swiftEmptyDictionarySingleton") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_dictionary_singleton;
    }
    if (strcmp(no_leading, "swiftEmptySetSingleton") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_set_singleton;
    }
    if (strncmp(no_leading, "swift_FORCE_LOAD_$_", 19u) == 0) {
        return &bir::g_swift_force_load_anchor;
    }

    // 2. Heap / Box / Error / Array Value Witness 操作
    if (strcmp(s, "swift_allocBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocBox);
    if (strcmp(s, "swift_projectBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_projectBox);
    if (strcmp(s, "swift_deallocBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deallocBox);
    if (strcmp(s, "swift_makeBoxUnique") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_makeBoxUnique);
    if (strcmp(s, "swift_allocError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocError);
    if (strcmp(s, "swift_getErrorValue") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getErrorValue);
    if (strcmp(s, "swift_willThrowTypedImpl") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_willThrowTypedImpl);
    if (strcmp(s, "swift_unexpectedError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unexpectedError);
    if (strcmp(s, "swift_errorInMain") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_errorInMain);
    if (strcmp(s, "swift_deletedMethodError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deletedMethodError);
    if (strcmp(s, "swift_initStackObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initStackObject);
    if (strcmp(s, "swift_initStaticObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initStaticObject);
    if (strcmp(s, "swift_setDeallocating") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_setDeallocating);
    if (strcmp(s, "swift_deallocPartialClassInstance") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deallocPartialClassInstance);
    if (strcmp(s, "swift_arrayDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayDestroy);
    if (strcmp(s, "swift_arrayInitWithCopy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithCopy);
    if (strcmp(s, "swift_arrayInitWithTakeFrontToBack") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithTakeFrontToBack);
    if (strcmp(s, "swift_arrayInitWithTakeBackToFront") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithTakeBackToFront);

    // 3. ARC 计数缩放 / Unowned / Weak / UnknownObject 引用操作
    if (strcmp(s, "swift_bridgeObjectRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRetain_n);
    if (strcmp(s, "swift_bridgeObjectRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRelease_n);
    if (strcmp(s, "swift_unknownObjectRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectRetain_n);
    if (strcmp(s, "swift_unknownObjectRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectRelease_n);
    if (strcmp(s, "swift_unownedRetain") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetain);
    if (strcmp(s, "swift_unownedRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetain_n);
    if (strcmp(s, "swift_unownedRelease") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRelease);
    if (strcmp(s, "swift_unownedRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRelease_n);
    if (strcmp(s, "swift_unownedRetainStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetainStrong);
    if (strcmp(s, "swift_unownedRetainStrongAndRelease") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetainStrongAndRelease);
    if (strcmp(s, "swift_weakAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakAssign);
    if (strcmp(s, "swift_weakCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakCopyInit);
    if (strcmp(s, "swift_weakCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakCopyAssign);
    if (strcmp(s, "swift_weakTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakTakeInit);
    if (strcmp(s, "swift_weakTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakTakeAssign);
    if (strcmp(s, "swift_unknownObjectUnownedInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedInit);
    if (strcmp(s, "swift_unknownObjectUnownedDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedDestroy);
    if (strcmp(s, "swift_unknownObjectUnownedAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedAssign);
    if (strcmp(s, "swift_unknownObjectUnownedLoadStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedLoadStrong);
    if (strcmp(s, "swift_unknownObjectUnownedCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedCopyInit);
    if (strcmp(s, "swift_unknownObjectUnownedCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedCopyAssign);
    if (strcmp(s, "swift_unknownObjectUnownedTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedTakeInit);
    if (strcmp(s, "swift_unknownObjectUnownedTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedTakeAssign);
    if (strcmp(s, "swift_unknownObjectWeakInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakInit);
    if (strcmp(s, "swift_unknownObjectWeakDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakDestroy);
    if (strcmp(s, "swift_unknownObjectWeakAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakAssign);
    if (strcmp(s, "swift_unknownObjectWeakLoadStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakLoadStrong);
    if (strcmp(s, "swift_unknownObjectWeakCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakCopyInit);
    if (strcmp(s, "swift_unknownObjectWeakCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakCopyAssign);
    if (strcmp(s, "swift_unknownObjectWeakTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakTakeInit);
    if (strcmp(s, "swift_unknownObjectWeakTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakTakeAssign);

    // 4. Metadata 分配与查询
    if (strcmp(s, "swift_allocateGenericClassMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocateGenericClassMetadata);
    if (strcmp(s, "swift_allocateGenericValueMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocateGenericValueMetadata);
    if (strcmp(s, "swift_updateClassMetadata2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_updateClassMetadata2);
    if (strcmp(s, "swift_getSingletonMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getSingletonMetadata);
    if (strcmp(s, "swift_getMetatypeMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getMetatypeMetadata);
    if (strcmp(s, "swift_getObjCClassFromMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getObjCClassFromMetadata);
    if (strcmp(s, "swift_getOpaqueTypeMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getOpaqueTypeMetadata);
    if (strcmp(s, "swift_getOpaqueTypeConformance") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getOpaqueTypeConformance);
    if (strcmp(s, "swift_getAssociatedTypeWitness") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAssociatedTypeWitness);
    if (strcmp(s, "swift_getAssociatedConformanceWitness") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAssociatedConformanceWitness);
    if (strcmp(s, "swift_getTypeByMangledNameInContext") == 0 ||
        strcmp(s, "swift_getTypeByMangledNameInContext2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTypeByMangledNameInContext);
    if (strcmp(s, "swift_getTypeByMangledNameInContextInMetadataState") == 0 ||
        strcmp(s, "swift_getTypeByMangledNameInContextInMetadataState2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTypeByMangledNameInContextInMetadataState);
    if (strcmp(s, "swift_getFunctionTypeMetadata0") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata0);
    if (strcmp(s, "swift_getFunctionTypeMetadata1") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata1);
    if (strcmp(s, "swift_getFunctionTypeMetadata2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata2);
    if (strcmp(s, "swift_getFunctionTypeMetadata3") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata3);
    if (strcmp(s, "swift_getTupleTypeLayout2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeLayout2);
    if (strcmp(s, "swift_getTupleTypeLayout3") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeLayout3);
    if (strcmp(s, "swift_getFunctionReplacement") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionReplacement);

    // 5. Dynamic Cast 动态类型转换
    if (strcmp(s, "swift_dynamicCast") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCast);
    if (strcmp(s, "swift_dynamicCastClass") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastClass);
    if (strcmp(s, "swift_dynamicCastClassUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastClassUnconditional);
    if (strcmp(s, "swift_dynamicCastMetatype") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastMetatype);
    if (strcmp(s, "swift_dynamicCastObjCClass") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCClass);
    if (strcmp(s, "swift_dynamicCastObjCClassUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCClassUnconditional);
    if (strcmp(s, "swift_dynamicCastObjCProtocolConditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCProtocolConditional);
    if (strcmp(s, "swift_dynamicCastObjCProtocolUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCProtocolUnconditional);

    // 6. Enum 布局与标签编解码
    if (strcmp(s, "swift_initEnumMetadataSinglePayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initEnumMetadataSinglePayload);
    if (strcmp(s, "swift_initEnumMetadataMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initEnumMetadataMultiPayload);
    if (strcmp(s, "swift_getEnumTagSinglePayloadGeneric") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getEnumTagSinglePayloadGeneric);
    if (strcmp(s, "swift_storeEnumTagSinglePayloadGeneric") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_storeEnumTagSinglePayloadGeneric);
    if (strcmp(s, "swift_getEnumCaseMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getEnumCaseMultiPayload);
    if (strcmp(s, "swift_storeEnumTagMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_storeEnumTagMultiPayload);

    // 7. KeyPath
    if (strcmp(s, "swift_getKeyPath") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getKeyPath);
    if (strcmp(s, "swift_getAtKeyPath") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAtKeyPath);

    // 8. Concurrency / Continuation / Coroutine / Cancellation
    if (strcmp(s, "swift_continuation_init") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_init);
    if (strcmp(s, "swift_continuation_await") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_await);
    if (strcmp(s, "swift_continuation_resume") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_resume);
    if (strcmp(s, "swift_continuation_throwingResume") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_throwingResume);
    if (strcmp(s, "swift_continuation_throwingResumeWithError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_throwingResumeWithError);
    if (strcmp(s, "swift_coroFrameAlloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_coroFrameAlloc);
    if (strcmp(s, "swift_coroFrameDealloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_coroFrameDealloc);
    if (strcmp(s, "swift_task_switch") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_switch);
    if (strcmp(s, "swift_task_addCancellationHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_addCancellationHandler);
    if (strcmp(s, "swift_task_removeCancellationHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_removeCancellationHandler);
    if (strcmp(s, "swift_async_extendedFramePointerFlags") == 0)
        return &bir::g_swift_async_extended_fp_flags;

    // 9. 唯一引用、逃逸检查与随机数
    if (strcmp(s, "swift_isUniquelyReferencedNonObjC_nonNull") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isUniquelyReferencedNonObjC_nonNull);
    if (strcmp(s, "swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject") == 0 ||
        strcmp(s, "swift_isUniquelyReferenced_nonNull_bridgeObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject);
    if (strcmp(s, "swift_isEscapingClosureAtFileLocation") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isEscapingClosureAtFileLocation);
    if (strcmp(s, "swift_stdlib_random") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_stdlib_random);

    return nullptr;
}
