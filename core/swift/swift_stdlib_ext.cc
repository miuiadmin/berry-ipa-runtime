// 洁净室 Swift 5.5–6.0 Concurrency/Metadata ABI 扩展与 Foundation NSPropertyListSerialization：
// 覆盖 swift_slowAlloc / swift_slowDealloc、swift_task_alloc / swift_task_dealloc / swift_task_create /
// swift_getCurrentAsyncTask、Metadata & Witness Table 实例化与布局引擎、动态类型查询与唯一引用判定，
// 以及基于 bir::parse_plist() 的 NSPropertyListSerialization (+propertyListWithData:options:format:error:)。
#include "bir/diag.h"
#include "bir/asm_sym.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"
#include "bir/plist.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 第一部分：Foundation NSPropertyListSerialization（bplist00 / XML -> ObjC 对象树）
// ============================================================================

constexpr uint64_t kPlistOptMutableContainers          = 1u;
constexpr uint64_t kPlistOptMutableContainersAndLeaves = 2u;

constexpr uint64_t kPlistFormatOpenStep = 1u;
constexpr uint64_t kPlistFormatXmlV1    = 100u;
constexpr uint64_t kPlistFormatBinaryV1 = 200u;

constexpr int64_t kCocoaPlistReadCorruptError = 3840;
constexpr int     kMaxPlistConvertDepth       = 64;

ObjcClass*  g_nsnull_cls       = nullptr;
ObjcObject* g_nsnull_singleton = nullptr;

ObjcClass* lookup_objc_class(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring_obj(const std::string& text, bool prefer_mutable) {
    if (prefer_mutable) {
        if (ObjcClass* mut_cls = lookup_objc_class("NSMutableString")) {
            if (void* imp = bir_objc_lookup_imp(mut_cls, "stringWithUTF8String:")) {
                void* obj = reinterpret_cast<void* (*)(void*, const char*, const char*)>(imp)(
                    mut_cls, "stringWithUTF8String:", text.c_str());
                if (obj) return obj;
            }
        }
    }
    ObjcClass* str_cls = lookup_objc_class("NSString");
    if (!str_cls) return nullptr;
    auto* obj = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (obj) obj->text = text;
    return obj;
}

void* make_nsnumber_bool(bool b) {
    ObjcClass* num_cls = lookup_objc_class("NSNumber");
    if (!num_cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithBool:")) {
        return reinterpret_cast<void* (*)(void*, const char*, int32_t)>(imp)(
            num_cls, "numberWithBool:", b ? 1 : 0);
    }
    return nullptr;
}

void* make_nsnumber_int64(int64_t v) {
    ObjcClass* num_cls = lookup_objc_class("NSNumber");
    if (!num_cls) return nullptr;
    if (v >= static_cast<int64_t>(INT32_MIN) && v <= static_cast<int64_t>(INT32_MAX)) {
        if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithInt:")) {
            return reinterpret_cast<void* (*)(void*, const char*, int32_t)>(imp)(
                num_cls, "numberWithInt:", static_cast<int32_t>(v));
        }
    }
    if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithDouble:")) {
        return reinterpret_cast<void* (*)(void*, const char*, double)>(imp)(
            num_cls, "numberWithDouble:", static_cast<double>(v));
    }
    return nullptr;
}

void* make_nsnumber_double(double v) {
    ObjcClass* num_cls = lookup_objc_class("NSNumber");
    if (!num_cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithDouble:")) {
        return reinterpret_cast<void* (*)(void*, const char*, double)>(imp)(
            num_cls, "numberWithDouble:", v);
    }
    return nullptr;
}

void* make_nsdata_obj(const uint8_t* bytes, size_t len) {
    ObjcClass* data_cls = lookup_objc_class("NSData");
    if (!data_cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(data_cls, "dataWithBytes:length:")) {
        return reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(imp)(
            data_cls, "dataWithBytes:length:", bytes, static_cast<uint64_t>(len));
    }
    return nullptr;
}

void* make_nserror_obj(const char* domain, int64_t code) {
    ObjcClass* err_cls = lookup_objc_class("NSError");
    if (!err_cls) return nullptr;
    void* imp = bir_objc_lookup_imp(err_cls, "errorWithDomain:code:userInfo:");
    if (!imp) return nullptr;
    void* ns_domain = make_nsstring_obj(domain ? domain : "NSCocoaErrorDomain", false);
    return reinterpret_cast<void* (*)(void*, const char*, void*, int64_t, void*)>(imp)(
        err_cls, "errorWithDomain:code:userInfo:", ns_domain, code, nullptr);
}

void* imp_NSNull_null(void*, const char*) {
    return g_nsnull_singleton;
}

void* plist_value_to_objc(const PlistValue& v, uint64_t options, int depth) {
    if (depth > kMaxPlistConvertDepth) return nullptr;
    const bool mutable_leaves = (options & kPlistOptMutableContainersAndLeaves) != 0;
    const bool want_mutable =
        (options & (kPlistOptMutableContainers | kPlistOptMutableContainersAndLeaves)) != 0;

    switch (v.kind) {
        case PlistValue::Kind::Null:
            return g_nsnull_singleton;
        case PlistValue::Kind::Bool:
            return make_nsnumber_bool(v.bool_val);
        case PlistValue::Kind::Int:
            return make_nsnumber_int64(v.int_val);
        case PlistValue::Kind::Real:
            return make_nsnumber_double(v.real_val);
        case PlistValue::Kind::String:
            return make_nsstring_obj(v.str_val, mutable_leaves);
        case PlistValue::Kind::Data:
            return make_nsdata_obj(v.data_val.empty() ? nullptr : v.data_val.data(),
                                   v.data_val.size());
        case PlistValue::Kind::Array: {
            ObjcClass* mut_arr_cls = lookup_objc_class("NSMutableArray");
            if (!mut_arr_cls) return nullptr;
            void* alloc_imp = bir_objc_lookup_imp(mut_arr_cls, "array");
            if (!alloc_imp) return nullptr;
            void* arr = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(
                mut_arr_cls, "array");
            if (!arr) return nullptr;
            void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
            if (add_imp) {
                auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
                for (const auto& elem : v.array_val) {
                    void* child = plist_value_to_objc(elem, options, depth + 1);
                    if (child) add_fn(arr, "addObject:", child);
                }
            }
            // NSMutableArray 继承自 NSArray；不可变模式下可保留 NSArray 语义
            if (!want_mutable) {
                if (ObjcClass* arr_cls = lookup_objc_class("NSArray")) {
                    static_cast<ObjcObject*>(arr)->isa = arr_cls;
                }
            }
            return arr;
        }
        case PlistValue::Kind::Dict: {
            ObjcClass* mut_dict_cls = lookup_objc_class("NSMutableDictionary");
            if (!mut_dict_cls) return nullptr;
            void* alloc_imp = bir_objc_lookup_imp(mut_dict_cls, "dictionary");
            if (!alloc_imp) return nullptr;
            void* dict = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(
                mut_dict_cls, "dictionary");
            if (!dict) return nullptr;
            void* set_imp = bir_objc_lookup_imp(dict, "setObject:forKey:");
            if (set_imp) {
                auto set_fn =
                    reinterpret_cast<void (*)(void*, const char*, void*, void*)>(set_imp);
                for (const auto& kv : v.dict_val) {
                    void* ns_key = make_nsstring_obj(kv.first, false);
                    void* ns_val = plist_value_to_objc(kv.second, options, depth + 1);
                    if (ns_key && ns_val) {
                        set_fn(dict, "setObject:forKey:", ns_val, ns_key);
                    }
                }
            }
            if (!want_mutable) {
                if (ObjcClass* dict_cls = lookup_objc_class("NSDictionary")) {
                    static_cast<ObjcObject*>(dict)->isa = dict_cls;
                }
            }
            return dict;
        }
    }
    return nullptr;
}

void* imp_NSPropertyList_propertyListWithData(void*,
                                              const char*,
                                              void* ns_data,
                                              uint64_t options,
                                              uint64_t* format_out,
                                              void** error_out) {
    if (!ns_data) {
        if (error_out) *error_out = make_nserror_obj("NSCocoaErrorDomain", kCocoaPlistReadCorruptError);
        return nullptr;
    }

    void* bytes_imp = bir_objc_lookup_imp(ns_data, "bytes");
    void* len_imp   = bir_objc_lookup_imp(ns_data, "length");
    if (!bytes_imp || !len_imp) {
        if (error_out) *error_out = make_nserror_obj("NSCocoaErrorDomain", kCocoaPlistReadCorruptError);
        return nullptr;
    }

    const auto* raw = static_cast<const uint8_t*>(
        reinterpret_cast<const void* (*)(void*, const char*)>(bytes_imp)(ns_data, "bytes"));
    const uint64_t raw_len =
        reinterpret_cast<uint64_t (*)(void*, const char*)>(len_imp)(ns_data, "length");

    PlistValue parsed{};
    std::string parse_err;
    if (!raw || raw_len == 0 ||
        !parse_plist(raw, static_cast<size_t>(raw_len), parsed, parse_err)) {
        if (error_out) *error_out = make_nserror_obj("NSCocoaErrorDomain", kCocoaPlistReadCorruptError);
        return nullptr;
    }

    if (format_out) {
        if (raw_len >= 8u && memcmp(raw, "bplist00", 8u) == 0) {
            *format_out = kPlistFormatBinaryV1;
        } else {
            *format_out = kPlistFormatXmlV1;
        }
    }

    void* result = plist_value_to_objc(parsed, options, 0);
    if (!result && error_out) {
        *error_out = make_nserror_obj("NSCocoaErrorDomain", kCocoaPlistReadCorruptError);
    }
    return result;
}

int imp_NSPropertyList_isValidForFormat(void*, const char*, void* plist, uint64_t format) {
    if (!plist) return 0;
    if (format != kPlistFormatOpenStep && format != kPlistFormatXmlV1 &&
        format != kPlistFormatBinaryV1) {
        return 0;
    }
    const auto* hdr = static_cast<const ObjcObject*>(plist);
    if (!hdr->isa) return 0;
    for (const ObjcClass* c = objc_class_from_pointer(hdr->isa); c; c = c->superclass) {
        if (c->name == "NSDictionary" || c->name == "NSArray" || c->name == "NSString" ||
            c->name == "NSNumber" || c->name == "NSData" || c->name == "NSDate") {
            return 1;
        }
    }
    return 0;
}

// ============================================================================
// 第二部分：Swift 5.5–6.0 Allocator & Concurrency Task Memory ABI
// ============================================================================

// 与 swift_runtime.cc 保持严格一致的 16 字节 Swift HeapObject 头部布局
struct SwiftHeapObject {
    const void* metadata;
    std::atomic<int64_t> refcount;
};

static_assert(sizeof(SwiftHeapObject) == 16u, "SwiftHeapObject must be 16 bytes");

constexpr size_t   kSwiftDefaultAlign  = 16u;
constexpr size_t   kSwiftMaxAlign      = 1u << 20; // 1 MiB 上限，防止恶意/未初始化掩码
constexpr size_t   kTaskSlabCapacity   = 16384u;   // 每个 AsyncTask 内联 16 KiB LIFO 栈块
constexpr uint64_t kTaskAllocMagicSlab = 0x5357544B534C4142ull; // "SWTKSLAB"
constexpr uint64_t kTaskAllocMagicHeap = 0x5357544B48454150ull; // "SWTKHEAP"

size_t sanitize_align_from_mask(size_t align_mask) {
    if (align_mask == 0u || align_mask == ~static_cast<size_t>(0)) {
        return kSwiftDefaultAlign;
    }
    if (align_mask >= kSwiftMaxAlign) {
        return kSwiftDefaultAlign;
    }
    size_t align = align_mask + 1u;
    // 确保是 2 的幂且不小于 sizeof(void*)
    size_t pow2 = sizeof(void*);
    while (pow2 < align && pow2 < kSwiftMaxAlign) {
        pow2 <<= 1u;
    }
    return pow2;
}

void* rt_swift_slowAlloc(size_t size, size_t align_mask) {
    const size_t alloc_size = (size == 0u) ? 1u : size;
    const size_t align      = sanitize_align_from_mask(align_mask);
    void* mem = nullptr;
    mem = bir::low_alloc(alloc_size, align);
    if (!mem) {
        return nullptr;
    }
    memset(mem, 0, alloc_size);
    return mem;
}

void rt_swift_slowDealloc(void* ptr, size_t, size_t) {
    if (ptr) bir::low_free(ptr);
}

struct SwiftTaskSlab {
    size_t offset;
    alignas(16) uint8_t storage[kTaskSlabCapacity];
};

struct alignas(16) SwiftTaskAllocHeader {
    uint64_t       magic;
    SwiftTaskSlab* owner_slab;
    size_t         prev_offset;
    size_t         alloc_size;
};

static_assert(sizeof(SwiftTaskAllocHeader) % 16u == 0u,
              "SwiftTaskAllocHeader must preserve 16-byte alignment");

struct alignas(16) SwiftAsyncContext {
    SwiftAsyncContext* parent;
    void*              resume_fn;
    uint64_t           flags;
    uint64_t           reserved;
};

// SwiftAsyncTask 以 SwiftHeapObject 开头，确保 swift_retain / swift_release 可直接管理生命周期
struct alignas(16) SwiftAsyncTask {
    SwiftHeapObject   header;
    uint64_t          task_id;
    size_t            create_flags;
    const void*       options;
    const void*       future_result_type;
    void*             closure_entry;
    void*             closure_context;
    SwiftAsyncTask*   parent_task;
    SwiftAsyncContext initial_context;
    SwiftTaskSlab     slab;
};

struct SwiftAsyncTaskAndContext {
    void* task;
    void* initial_context;
};

static_assert(sizeof(SwiftAsyncTaskAndContext) == 2u * sizeof(void*),
              "SwiftAsyncTaskAndContext must return in register pair (x0, x1)");

// 使用平凡指针 thread_local，避免 Android Bionic 下非平凡 TLS 析构依赖
thread_local SwiftAsyncTask* g_current_async_task = nullptr;
std::atomic<uint64_t>        g_next_async_task_id{1u};

void* rt_swift_task_alloc(size_t size) {
    if (size > (static_cast<size_t>(1) << 40)) return nullptr;
    const size_t aligned_size = ((size == 0u ? 1u : size) + 15u) & ~static_cast<size_t>(15u);
    const size_t total_needed = sizeof(SwiftTaskAllocHeader) + aligned_size;

    SwiftAsyncTask* cur = g_current_async_task;
    if (cur && total_needed <= kTaskSlabCapacity &&
        cur->slab.offset <= kTaskSlabCapacity - total_needed) {
        const size_t prev = cur->slab.offset;
        auto* hdr = reinterpret_cast<SwiftTaskAllocHeader*>(cur->slab.storage + prev);
        hdr->magic       = kTaskAllocMagicSlab;
        hdr->owner_slab  = &cur->slab;
        hdr->prev_offset = prev;
        hdr->alloc_size  = aligned_size;
        cur->slab.offset = prev + total_needed;
        void* user_ptr   = hdr + 1;
        memset(user_ptr, 0, aligned_size);
        return user_ptr;
    }

    void* mem = nullptr;
    mem = bir::low_alloc(total_needed, kSwiftDefaultAlign);
    if (!mem) {
        return nullptr;
    }
    auto* hdr        = static_cast<SwiftTaskAllocHeader*>(mem);
    hdr->magic       = kTaskAllocMagicHeap;
    hdr->owner_slab  = nullptr;
    hdr->prev_offset = 0u;
    hdr->alloc_size  = aligned_size;
    void* user_ptr   = hdr + 1;
    memset(user_ptr, 0, aligned_size);
    return user_ptr;
}

void rt_swift_task_dealloc(void* ptr) {
    if (!ptr) return;
    auto* hdr = reinterpret_cast<SwiftTaskAllocHeader*>(ptr) - 1;
    if (hdr->magic == kTaskAllocMagicSlab) {
        SwiftTaskSlab* slab = hdr->owner_slab;
        const size_t end_off = hdr->prev_offset + sizeof(SwiftTaskAllocHeader) + hdr->alloc_size;
        hdr->magic = 0u;
        if (slab && slab->offset == end_off) {
            slab->offset = hdr->prev_offset;
        }
        return;
    }
    if (hdr->magic == kTaskAllocMagicHeap) {
        hdr->magic = 0u;
        bir::low_free(hdr);
    }
}

// ============================================================================
// 第三部分：Swift 5.5–6.0 Metadata & Witness Table ABI
// ============================================================================

constexpr uintptr_t kMetadataKindClass       = 0x000u;
constexpr uintptr_t kMetadataKindStruct      = 0x200u;
constexpr uintptr_t kMetadataKindEnum        = 0x201u;
constexpr uintptr_t kMetadataKindOptional    = 0x202u;
constexpr uintptr_t kMetadataKindTuple       = 0x301u;
constexpr uintptr_t kMetadataKindFunction    = 0x302u;
constexpr uintptr_t kMetadataKindExistential = 0x303u;
constexpr uintptr_t kMetadataKindMetatype    = 0x304u;

constexpr size_t kMetadataStateComplete = 0u;

struct SwiftMetadataResponse {
    const void* value;
    size_t      state;
};

struct SwiftMetadataDependency {
    const void* metadata;
    size_t      requirement;
};

struct SwiftTypeLayout {
    size_t   size;
    size_t   stride;
    uint32_t flags; // 低 8 位为 alignmentMask
    uint32_t extra_inhabitant_count;
};

struct alignas(16) SwiftValueWitnessTable {
    void* (*initialize_buffer_with_copy)(void*, void*, const void*);
    void  (*destroy)(void*, const void*);
    void* (*initialize_with_copy)(void*, void*, const void*);
    void* (*assign_with_copy)(void*, void*, const void*);
    void* (*initialize_with_take)(void*, void*, const void*);
    void* (*assign_with_take)(void*, void*, const void*);
    uint32_t (*get_enum_tag_single_payload)(const void*, uint32_t, const void*);
    void  (*store_enum_tag_single_payload)(void*, uint32_t, uint32_t, const void*);
    SwiftTypeLayout layout;
    uint32_t (*get_enum_tag)(const void*, const void*);
    void  (*destructive_project_enum_data)(void*, const void*);
    void  (*destructive_inject_enum_tag)(void*, uint32_t, const void*);
};

struct alignas(16) SwiftFullMetadata {
    const SwiftValueWitnessTable* value_witnesses; // 位于 address point 之前 -8 字节
    uintptr_t                     kind;            // Metadata* address point
    const void*                   descriptor;
    const void*                   generic_arg0;
    uint32_t                      flags;
    uint32_t                      reserved;
    uint8_t                       abi_extra[0x100];
    SwiftValueWitnessTable        owned_vwt;
};
static_assert(offsetof(SwiftFullMetadata, abi_extra) == 0x28u,
              "abi_extra must start at metadata + 0x20");

struct SwiftWitnessTableRecord {
    static constexpr size_t kSlotCount = 32u;
    const void* slots[kSlotCount]{};
};

struct SwiftLayoutRecord {
    uintptr_t kind        = kMetadataKindStruct;
    size_t    size        = 0u;
    size_t    stride      = 1u;
    size_t    align_mask  = 0u;
    size_t    field_count = 0u;
};

struct PtrPairKey {
    const void* first;
    const void* second;
    bool operator==(const PtrPairKey& o) const {
        return first == o.first && second == o.second;
    }
};

struct PtrPairHash {
    size_t operator()(const PtrPairKey& k) const {
        uintptr_t a = reinterpret_cast<uintptr_t>(k.first);
        uintptr_t b = reinterpret_cast<uintptr_t>(k.second);
        return static_cast<size_t>((a * 11400714819323198485ull) ^
                                   ((b >> 3) * 14029467366897019727ull));
    }
};

struct GenericMetaKey {
    const void* description;
    const void* args[5];
    bool operator==(const GenericMetaKey& o) const {
        if (description != o.description) return false;
        for (int i = 0; i < 5; ++i) if (args[i] != o.args[i]) return false;
        return true;
    }
};

struct GenericMetaKeyHash {
    size_t operator()(const GenericMetaKey& k) const {
        uintptr_t h = reinterpret_cast<uintptr_t>(k.description) * 11400714819323198485ull;
        for (int i = 0; i < 5; ++i) {
            h ^= (reinterpret_cast<uintptr_t>(k.args[i]) >> 3) *
                 (14029467366897019727ull + static_cast<uintptr_t>(i));
        }
        return static_cast<size_t>(h);
    }
};

std::mutex g_swift_meta_mu;
std::unordered_map<PtrPairKey, SwiftWitnessTableRecord*, PtrPairHash> g_witness_tables;
std::unordered_map<GenericMetaKey, SwiftFullMetadata*, GenericMetaKeyHash> g_generic_metadata;
std::unordered_set<const void*>                                       g_managed_metadata;
std::unordered_map<const void*, SwiftLayoutRecord>                    g_metadata_layouts;

size_t vwt_size_of(const void* meta) {
    if (!meta) return sizeof(void*);
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    return vwt ? vwt->layout.size : sizeof(void*);
}

void vwt_noop_destroy(void*, const void*) {}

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
    return dest;
}

void* vwt_copy_init(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_size_of(meta);
    if (dest && src && sz > 0u) memcpy(dest, src, sz);
    return dest;
}

void* vwt_copy_assign(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_size_of(meta);
    if (dest && src && sz > 0u) memmove(dest, src, sz);
    return dest;
}

uint32_t vwt_get_tag_sp(const void*, uint32_t, const void*) { return 0u; }
void     vwt_store_tag_sp(void*, uint32_t, uint32_t, const void*) {}

uint32_t ext_vwt_get_enum_tag(const void*, const void*) { return 0u; }
void ext_vwt_project_enum(void*, const void*) {}
void ext_vwt_inject_enum(void*, uint32_t, const void*) {}

void init_default_vwt(SwiftValueWitnessTable& vwt, size_t size, size_t stride, uint32_t align_mask,
                      uint32_t extra_inhabitants = 0u) {
    vwt.initialize_buffer_with_copy   = vwt_copy_buffer_init;
    vwt.destroy                       = vwt_noop_destroy;
    vwt.initialize_with_copy          = vwt_copy_init;
    vwt.assign_with_copy              = vwt_copy_assign;
    vwt.initialize_with_take          = vwt_copy_init;
    vwt.assign_with_take              = vwt_copy_assign;
    vwt.get_enum_tag_single_payload   = vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = (align_mask & 0xFFu) | (size > 24u ? 0x20000u : 0u);
    vwt.layout.extra_inhabitant_count = extra_inhabitants;
    vwt.get_enum_tag                  = ext_vwt_get_enum_tag;
    vwt.destructive_project_enum_data = ext_vwt_project_enum;
    vwt.destructive_inject_enum_tag   = ext_vwt_inject_enum;
}

const void* async_task_metadata_addr() {
    static SwiftValueWitnessTable s_vwt = []() {
        SwiftValueWitnessTable vwt{};
        init_default_vwt(vwt, sizeof(void*), sizeof(void*), sizeof(void*) - 1u, 0xFFFFu);
        return vwt;
    }();
    static SwiftFullMetadata s_meta = []() {
        SwiftFullMetadata m{};
        m.value_witnesses = &s_vwt;
        m.kind            = kMetadataKindClass;
        m.owned_vwt       = s_vwt;
        return m;
    }();
    return &s_meta.kind;
}

SwiftAsyncTaskAndContext rt_swift_task_create(size_t task_create_flags,
                                              const void* options,
                                              const void* future_result_type,
                                              void* closure_entry,
                                              void* closure_context) {
    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftAsyncTask), kSwiftDefaultAlign);
    if (!mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, sizeof(SwiftAsyncTask));
    auto* task               = static_cast<SwiftAsyncTask*>(mem);
    task->header.metadata    = async_task_metadata_addr();
    task->header.refcount.store(1, std::memory_order_relaxed);
    task->task_id            = g_next_async_task_id.fetch_add(1u, std::memory_order_relaxed);
    task->create_flags       = task_create_flags;
    task->options            = options;
    task->future_result_type = future_result_type;
    task->closure_entry      = closure_entry;
    task->closure_context    = closure_context;
    task->parent_task        = g_current_async_task;
    task->initial_context.parent    = nullptr;
    task->initial_context.resume_fn = closure_entry;
    task->initial_context.flags     = static_cast<uint64_t>(task_create_flags);
    task->slab.offset        = 0u;

    g_current_async_task = task;
    bir_diag_log(BIR_DIAG_INFO, "swtask", "create flags=%zu entry=%p ctx=%p task=%p",
                 task_create_flags, closure_entry, closure_context, task);
    return {task, &task->initial_context};
}

void* rt_swift_getCurrentAsyncTask() {
    return g_current_async_task;
}

const void* rt_swift_getWitnessTable(const void* conformance,
                                     const void* type,
                                     const void* const* instantiation_args) {
    if (!conformance && !type) return nullptr;
    std::lock_guard<std::mutex> lk(g_swift_meta_mu);
    const PtrPairKey key{conformance, type};
    auto it = g_witness_tables.find(key);
    if (it != g_witness_tables.end()) {
        return it->second->slots;
    }
    auto* rec = new SwiftWitnessTableRecord();
    rec->slots[0] = conformance;
    rec->slots[1] = type;
    if (instantiation_args) {
        const uintptr_t ia = reinterpret_cast<uintptr_t>(instantiation_args);
        if (ia >= 0x10000u && ia < 0x800000000000ull && (ia & 7u) == 0u) {
            rec->slots[2] = instantiation_args[0];
        }
    }
    g_witness_tables[key] = rec;
    return rec->slots;
}

const void* rt_swift_conformsToProtocol(const void* type, const void* protocol) {
    if (!type || !protocol) return nullptr;
    std::lock_guard<std::mutex> lk(g_swift_meta_mu);
    auto it = g_witness_tables.find(PtrPairKey{protocol, type});
    if (it != g_witness_tables.end()) {
        return it->second->slots;
    }
    return nullptr;
}

static const void* bir_normalize_type_metadata_ptr(const void* p) {
    if (!p) return p;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    if ((a & 7u) != 0u || !bir::low_contains(p)) return p;
    if (a < 0x20u) return p;
    const uintptr_t vwt_at_minus8 = *reinterpret_cast<const uintptr_t*>(a - 8u);
    if (vwt_at_minus8 >= 0x10000u && (vwt_at_minus8 & 7u) == 0u) return p;
    const uintptr_t kind_word = vwt_at_minus8;
    const uintptr_t vwt_at_minus16 = *reinterpret_cast<const uintptr_t*>(a - 16u);
    if (kind_word < 0x1000u && vwt_at_minus16 >= 0x10000u && (vwt_at_minus16 & 7u) == 0u) {
        return reinterpret_cast<const void*>(a - 8u);
    }
    return p;
}

struct BirSwiftClassLayout {
    uint32_t flags = 0u;
    uint32_t upper = 0u;
    bool     is_generic = false;
    uint32_t vtable_off = 0u;
    uint32_t vtable_size = 0u;
    const uint8_t* vtable_methods = nullptr;
    uint32_t override_count = 0u;
    const uint8_t* override_entries = nullptr;
};

static int32_t bir_rd_i32(const uint8_t* p) {
    int32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}
static uint32_t bir_rd_u32(const uint8_t* p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}
static uint16_t bir_rd_u16(const uint8_t* p) {
    uint16_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}
static bool bir_ptr_plausible(const void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= 0x10000u && (a >> 56) == 0u;
}
static bool bir_parse_class_layout(const uint8_t* desc, BirSwiftClassLayout& out) {
    if (!bir_ptr_plausible(desc)) return false;
    out = BirSwiftClassLayout{};
    out.flags = bir_rd_u32(desc);
    if ((out.flags & 0x1Fu) != 0x10u) return false;
    out.upper = out.flags >> 16u;
    out.is_generic = (out.flags & 0x80u) != 0u;
    const uint8_t* p = desc + 0x2Cu;
    if (out.is_generic) {
        // TypeGenericContextDescriptorHeader: InstantiationCache + Pattern + Base(4*u16)
        const uint16_t nparams = bir_rd_u16(p + 8u);
        const uint16_t nreqs   = bir_rd_u16(p + 10u);
        p += 16u;
        p += static_cast<size_t>(nparams); // GenericParamDescriptor 1 byte each
        p = reinterpret_cast<const uint8_t*>((reinterpret_cast<uintptr_t>(p) + 3u) & ~static_cast<uintptr_t>(3u));
        p += static_cast<size_t>(nreqs) * 12u; // TargetGenericRequirementDescriptor = 12 bytes
    }
    if ((out.upper & 0x2000u) != 0u) p += 4u; // ResilientSuperclass
    const uint32_t mi = out.upper & 0x3u;
    if (mi == 1u) p += 12u;       // SingletonMetadataInitialization
    else if (mi == 2u) p += 4u;   // ForeignMetadataInitialization
    if ((out.upper & 0x8000u) != 0u) {
        out.vtable_off = bir_rd_u32(p);
        out.vtable_size = bir_rd_u32(p + 4u);
        out.vtable_methods = p + 8u;
        p += 8u + static_cast<size_t>(out.vtable_size) * 8u;
    }
    if ((out.upper & 0x4000u) != 0u) {
        out.override_count = bir_rd_u32(p);
        out.override_entries = p + 4u;
        p += 4u + static_cast<size_t>(out.override_count) * 12u;
    }
    bir_diag_log(BIR_DIAG_INFO, "vtab", "desc=%p flags=%08x gen=%d vt=%u/%u ov=%u",
                 desc, out.flags, out.is_generic ? 1 : 0, out.vtable_off, out.vtable_size,
                 out.override_count);
    return true;
}
static const uint8_t* bir_resolve_class_superclass(const uint8_t* desc) {
    const int32_t rel = bir_rd_i32(desc + 0x14u);
    if (rel == 0) return nullptr;
    const uint8_t* tp = desc + 0x14u + rel;
    if (!bir_ptr_plausible(tp)) return nullptr;
    const uint8_t tag = tp[0];
    if (tag == 0x01u || tag == 0x02u) {
        const int32_t r2 = bir_rd_i32(tp + 1u);
        const uint8_t* cell = tp + 1u + r2;
        if (!bir_ptr_plausible(cell)) return nullptr;
        if (tag == 0x01u) return cell;
        const void* tgt = nullptr;
        memcpy(&tgt, cell, sizeof(tgt));
        bir_diag_log(BIR_DIAG_INFO, "vtab", "super desc=%p tp=%p r2=%d cell=%p tgt=%p",
                     desc, tp, r2, cell, tgt);
        return static_cast<const uint8_t*>(tgt);
    }
    return nullptr;
}
static void bir_collect_class_vtable(const uint8_t* desc, uintptr_t out[64], int depth) {
    if (!desc || depth > 32) return;
    BirSwiftClassLayout lay{};
    if (!bir_parse_class_layout(desc, lay)) return;
    if (const uint8_t* sup = bir_resolve_class_superclass(desc)) {
        if (sup != desc) bir_collect_class_vtable(sup, out, depth + 1);
    }
    if (lay.vtable_methods && lay.vtable_size > 0u) {
        for (uint32_t i = 0u; i < lay.vtable_size; ++i) {
            const uint32_t slot = lay.vtable_off + i;
            if (slot >= 64u) break;
            const uint8_t* entry = lay.vtable_methods + static_cast<size_t>(i) * 8u;
            const int32_t impl_rel = bir_rd_i32(entry + 4u);
            const uint8_t* impl = entry + 4u + impl_rel;
            out[slot] = reinterpret_cast<uintptr_t>(impl);
        }
    }
    if (lay.override_entries && lay.override_count > 0u) {
        for (uint32_t i = 0u; i < lay.override_count; ++i) {
            const uint8_t* e = lay.override_entries + static_cast<size_t>(i) * 12u;
            const uint32_t c_raw = bir_rd_u32(e);
            const uint32_t m_raw = bir_rd_u32(e + 4u);
            const int32_t impl_rel = bir_rd_i32(e + 8u);
            const uint8_t* impl = e + 8u + impl_rel;
            const uint8_t* base_desc = nullptr;
            if (c_raw & 1u) {
                const uint8_t* cell = e + bir_rd_i32(e) - (c_raw & 1u) + 1u; // placeholder replaced below
                (void)cell;
            }
            const int32_t c_rel = static_cast<int32_t>(c_raw & ~1u);
            const uint8_t* c_cell = e + c_rel;
            if (c_raw & 1u) {
                const void* p = nullptr;
                memcpy(&p, c_cell, sizeof(p));
                base_desc = static_cast<const uint8_t*>(p);
            } else {
                base_desc = c_cell;
            }
            const int32_t m_rel = static_cast<int32_t>(m_raw & ~1u);
            const uint8_t* m_cell = e + 4u + m_rel;
            const uint8_t* method_desc = m_cell;
            if (m_raw & 1u) {
                const void* p = nullptr;
                memcpy(&p, m_cell, sizeof(p));
                method_desc = static_cast<const uint8_t*>(p);
            }
            BirSwiftClassLayout base_lay{};
            if (base_desc && bir_parse_class_layout(base_desc, base_lay) &&
                base_lay.vtable_methods && method_desc >= base_lay.vtable_methods &&
                method_desc < base_lay.vtable_methods + static_cast<size_t>(base_lay.vtable_size) * 8u) {
                const size_t idx = static_cast<size_t>(method_desc - base_lay.vtable_methods) / 8u;
                const uint32_t slot = base_lay.vtable_off + static_cast<uint32_t>(idx);
                if (slot < 64u) out[slot] = reinterpret_cast<uintptr_t>(impl);
            }
        }
    }
}

SwiftMetadataResponse rt_swift_getGenericMetadata(size_t,
                                                  const void* const* arguments,
                                                  const void* description) {
    if (!description) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* arg0 = arguments ? arguments[0] : nullptr;
    arg0 = bir_normalize_type_metadata_ptr(arg0);
    const void* extra_args[4] = {arg0, nullptr, nullptr, nullptr};
    {
        char tname[48] = {};
        uint32_t dflags = 0u;
        if (description) memcpy(&dflags, description, sizeof(dflags));
        if ((dflags & 0x1Fu) >= 0x10u && (dflags & 0x1Fu) <= 0x12u) {
            const int32_t nrel = *reinterpret_cast<const int32_t*>(
                static_cast<const uint8_t*>(description) + 8);
            const char* np = static_cast<const char*>(description) + 8 + nrel;
            if (np && np[0]) {
                for (size_t i = 0; i < 40; ++i) {
                    const char c = np[i];
                    if (!c) break;
                    tname[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
                }
            }
        }
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                     "generic desc=%p flags=%08x name=%s arg0=%p", description, dflags, tname, arg0);
        if (arg0) {
            const uintptr_t a = reinterpret_cast<uintptr_t>(arg0);
            const uintptr_t top = a >> 56;
            if (top == 0u || top == 0xB4u) {
                const void* vw = *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(arg0) - 8u);
                if (reinterpret_cast<uintptr_t>(vw) < 0x10000ull) {
                    bir_diag_log(BIR_DIAG_WARN, "swiftmeta", "bad arg0=%p vwt=%p", arg0, vw);
                }
            }
        }
    }

    std::lock_guard<std::mutex> lk(g_swift_meta_mu);
    const GenericMetaKey key{description,
        {arg0, extra_args[1], extra_args[2], extra_args[3], nullptr}};
    auto it = g_generic_metadata.find(key);
    if (it != g_generic_metadata.end()) {
        return {&it->second->kind, kMetadataStateComplete};
    }

    void* mem = nullptr;
    mem = bir::low_alloc(sizeof(SwiftFullMetadata), kSwiftDefaultAlign);
    if (!mem) {
        return {nullptr, kMetadataStateComplete};
    }
    memset(mem, 0, sizeof(SwiftFullMetadata));
    auto* full = static_cast<SwiftFullMetadata*>(mem);

    // 解析描述符字段布局：泛型类/结构体的实例大小、对齐与字段偏移向量。
    uint32_t dflags0 = 0u;
    memcpy(&dflags0, description, sizeof(dflags0));
    const uint32_t dkind = dflags0 & 0x1Fu;
    uintptr_t meta_kind = kMetadataKindStruct;
    size_t final_size = sizeof(void*);
    size_t final_stride = sizeof(void*);
    size_t final_align = alignof(void*);
    uint64_t field_offsets[64] = {};
    uint32_t num_fields_out = 0u;
    uint32_t field_off_words_out = 0u;

    auto meta_size_align = [](const void* meta, size_t& sz, size_t& al,
                              uint32_t* extra_out = nullptr) -> bool {
        if (!meta) return false;
        const uintptr_t a = reinterpret_cast<uintptr_t>(meta);
        if (a < 0x10000ull) return false;
        const void* vwt = nullptr;
        memcpy(&vwt, reinterpret_cast<const uint8_t*>(meta) - 8u, sizeof(vwt));
        if (!vwt || reinterpret_cast<uintptr_t>(vwt) < 0x10000ull) return false;
        const SwiftValueWitnessTable* t = static_cast<const SwiftValueWitnessTable*>(vwt);
        size_t sz2 = t->layout.size;
        if (sz2 == 0u || sz2 > 4096u) return false;
        sz = sz2;
        uint32_t am = t->layout.flags & 0xFFu;
        al = static_cast<size_t>(am) + 1u;
        if (al < 1u || al > 64u) al = 8u;
        if (extra_out) *extra_out = t->layout.extra_inhabitant_count;
        return true;
    };

    std::function<void(const uint8_t*, size_t&, size_t&, int, bool*)> ext_desc_layout;
    ext_desc_layout = [&](const uint8_t* d, size_t& osz, size_t& oal, int depth, bool* extra_out) {
        osz = sizeof(void*); oal = alignof(void*);
        if (extra_out) *extra_out = false;
        if (!d || depth > 12 || !bir_ptr_plausible(d + 0x1c)) return;
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(d);
        const uint32_t kind = flags & 0x1Fu;
        if (kind == 0x10u) {
            osz = sizeof(void*); oal = alignof(void*);
            if (extra_out) *extra_out = true;
            return;
        }
        if (kind != 0x11u && kind != 0x12u) return;
        int32_t fields_rel = 0;
        memcpy(&fields_rel, d + 0x10u, sizeof(fields_rel));
        const uint8_t* fp = d + 0x10u + fields_rel;
        if (!bir_ptr_plausible(fp + 16)) return;
        uint16_t rec_size = 0u; uint32_t num_fields = 0u;
        memcpy(&rec_size, fp + 10u, sizeof(rec_size));
        memcpy(&num_fields, fp + 12u, sizeof(num_fields));
        if (rec_size < 8u || rec_size > 256u || num_fields > 256u) return;
        if (kind == 0x11u) {
            size_t off = 0u, max_al = 1u;
            bool any_extra = false;
            for (uint32_t i = 0u; i < num_fields; ++i) {
                const uint8_t* rec = fp + 16u + static_cast<size_t>(i) * rec_size;
                if (!bir_ptr_plausible(rec + 8)) break;
                int32_t trel = 0; memcpy(&trel, rec + 4u, sizeof(trel));
                if (trel == 0) continue;
                const uint8_t* tptr = rec + 4u + trel;
                if (!bir_ptr_plausible(tptr)) continue;
                size_t fsz = sizeof(void*), fal = alignof(void*);
                bool fextra = false;
                const uint8_t tag = tptr[0];
                if (tag == 0x01u || tag == 0x02u) {
                    int32_t r2 = 0; memcpy(&r2, tptr + 1u, sizeof(r2));
                    const uint8_t* cell = tptr + 1u + r2;
                    const uint8_t* fdesc = cell;
                    if (tag == 0x02u) {
                        const void* p = nullptr;
                        memcpy(&p, cell, sizeof(p));
                        fdesc = static_cast<const uint8_t*>(p);
                    }
                    ext_desc_layout(fdesc, fsz, fal, depth + 1, &fextra);
                    if (tptr[5] == 'S' && tptr[6] == 'g') {
                        if (!fextra) fsz += 1u;
                    }
                } else if (tptr[0] == 'S' && tptr[1] == 'S') {
                    // Swift.String / Optional<String> / single-element named tuple (e.g. SS5value_t)
                    fsz = 16u; fal = 8u; fextra = true;
                } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sb") == 0) {
                    fsz = 1u; fal = 1u;
                } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sf") == 0) {
                    fsz = 4u; fal = 4u;
                } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sd") == 0 ||
                           strcmp(reinterpret_cast<const char*>(tptr), "Si") == 0 ||
                           strcmp(reinterpret_cast<const char*>(tptr), "Sq") == 0 ||
                           strcmp(reinterpret_cast<const char*>(tptr), "Su") == 0) {
                    fsz = 8u; fal = 8u;
                } else if (tptr[0] == 'x' && (tptr[1] == '\0' || (tptr[1] == 'S' && tptr[2] == 'g'))) {
                    size_t gs = 0u, ga = 0u; uint32_t gx = 0u;
                    if (meta_size_align(arg0, gs, ga, &gx)) {
                        if (tptr[1] == 'S' && gx == 0u) gs += 1u;
                        fsz = gs; fal = ga;
                    }
                } else if (tag == 'S') {
                    fextra = true;
                }
                any_extra = any_extra || fextra;
                off = (off + fal - 1u) & ~(fal - 1u);
                off += fsz;
                if (fal > max_al) max_al = fal;
            }
            if (max_al < 1u) max_al = 1u;
            osz = (off + max_al - 1u) & ~(max_al - 1u);
            oal = max_al;
            if (extra_out) *extra_out = any_extra;
            return;
        }
        // enum
        uint32_t payload_raw = 0u, empty_cases = 0u;
        memcpy(&payload_raw, d + 0x14u, sizeof(payload_raw));
        memcpy(&empty_cases, d + 0x18u, sizeof(empty_cases));
        const uint32_t payload_cases = payload_raw & 0x00FFFFFFu;
        size_t max_payload = 0u, max_al = 1u;
        bool payload_extra = false;
        for (uint32_t i = 0u; i < num_fields; ++i) {
            const uint8_t* rec = fp + 16u + static_cast<size_t>(i) * rec_size;
            if (!bir_ptr_plausible(rec + 8)) break;
            int32_t trel = 0; memcpy(&trel, rec + 4u, sizeof(trel));
            if (trel == 0) continue; // empty enum case
            const uint8_t* tptr = rec + 4u + trel;
            if (!bir_ptr_plausible(tptr)) continue;
            size_t fsz = sizeof(void*), fal = alignof(void*);
            bool fextra = false;
            const uint8_t tag = tptr[0];
            if (tag == 0x01u || tag == 0x02u) {
                int32_t r2 = 0; memcpy(&r2, tptr + 1u, sizeof(r2));
                const uint8_t* cell = tptr + 1u + r2;
                const uint8_t* fdesc = cell;
                if (tag == 0x02u) {
                    const void* p = nullptr;
                    memcpy(&p, cell, sizeof(p));
                    fdesc = static_cast<const uint8_t*>(p);
                }
                ext_desc_layout(fdesc, fsz, fal, depth + 1, &fextra);
                if (tptr[5] == 'S' && tptr[6] == 'g') {
                    if (!fextra) fsz += 1u;
                }
            } else if (tptr[0] == 'S' && tptr[1] == 'S') {
                // Swift.String / Optional<String> / named tuple payload (e.g. SS5value_t)
                fsz = 16u; fal = 8u; fextra = true;
            } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sb") == 0) {
                fsz = 1u; fal = 1u;
            } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sf") == 0) {
                fsz = 4u; fal = 4u;
            } else if (strcmp(reinterpret_cast<const char*>(tptr), "Sd") == 0 ||
                       strcmp(reinterpret_cast<const char*>(tptr), "Si") == 0 ||
                       strcmp(reinterpret_cast<const char*>(tptr), "Sq") == 0 ||
                       strcmp(reinterpret_cast<const char*>(tptr), "Su") == 0) {
                fsz = 8u; fal = 8u;
            } else if (tptr[0] == 'x' && (tptr[1] == '\0' || (tptr[1] == 'S' && tptr[2] == 'g'))) {
                size_t gs = 0u, ga = 0u;
                if (meta_size_align(arg0, gs, ga)) {
                    if (tptr[1] == 'S') gs += 1u;
                    fsz = gs; fal = ga;
                }
            } else if (tag == 'S') {
                fextra = true;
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
            if (total_cases > 1u) osz += 1u;
            if (osz == 0u) osz = 1u;
            oal = max_al;
        }
        if (extra_out) *extra_out = (payload_cases > 0u) && payload_extra;
    };

    if (dkind == 0x10u || dkind == 0x11u) {
        const uint8_t* desc = static_cast<const uint8_t*>(description);
        uint32_t num_fields = 0u, field_off_words = 0u;
        if (dkind == 0x10u) {
            memcpy(&num_fields, desc + 0x24, sizeof(num_fields));
            memcpy(&field_off_words, desc + 0x28, sizeof(field_off_words));
        } else {
            memcpy(&num_fields, desc + 0x14, sizeof(num_fields));
            memcpy(&field_off_words, desc + 0x18, sizeof(field_off_words));
        }
        int32_t fields_rel = 0;
        memcpy(&fields_rel, desc + 0x10, sizeof(fields_rel));
        const uint8_t* fields = desc + 0x10 + fields_rel;
        uint16_t rec_size = 0u;
        if (reinterpret_cast<uintptr_t>(fields) >= 0x10000ull) {
            memcpy(&rec_size, fields + 10u, sizeof(rec_size));
        }
        num_fields_out = num_fields;
        field_off_words_out = field_off_words;
        if (rec_size >= 12u && num_fields > 0u && num_fields <= 64u && field_off_words >= 2u) {
            size_t offset = (dkind == 0x10u) ? (sizeof(void*) * 2u) : 0u;
            size_t max_align = (dkind == 0x10u) ? alignof(void*) : 1u;
            for (uint32_t i = 0u; i < num_fields; ++i) {
                const uint8_t* rec = fields + 16u + static_cast<size_t>(i) * rec_size;
                int32_t type_rel = 0;
                memcpy(&type_rel, rec + 4u, sizeof(type_rel));
                const uint8_t* type_ptr = rec + 4u + type_rel;
                size_t f_size = sizeof(void*), f_align = alignof(void*);
                bool f_extra = false;
                if (reinterpret_cast<uintptr_t>(type_ptr) >= 0x10000ull) {
                    const uint8_t* tp = type_ptr;
                    const uint8_t tag = tp[0];
                    if (tag == 0x01u || tag == 0x02u) {
                        int32_t rel = 0;
                        memcpy(&rel, tp + 1u, sizeof(rel));
                        const uint8_t* slot = tp + 1u + rel;
                        const void* fdesc = nullptr;
                        if (tag == 0x01u) fdesc = slot;
                        else memcpy(&fdesc, slot, sizeof(fdesc));
                        if (fdesc && reinterpret_cast<uintptr_t>(fdesc) >= 0x10000ull) {
                            uint32_t fflags = 0u;
                            memcpy(&fflags, fdesc, sizeof(fflags));
                            const uint32_t fkind = fflags & 0x1Fu;
                            const char* fname = nullptr;
                            int32_t name_rel = 0;
                            memcpy(&name_rel, static_cast<const uint8_t*>(fdesc) + 8u, sizeof(name_rel));
                            fname = reinterpret_cast<const char*>(static_cast<const uint8_t*>(fdesc) + 8u) + name_rel;
                            if (fkind == 0x11u) {
                                if (fname && strstr(fname, "opaque_pthread_mutex_t")) {
                                    f_size = 64u; f_align = 8u;
                                } else if (fname && strstr(fname, "opaque_pthread_cond_t")) {
                                    f_size = 48u; f_align = 8u;
                                } else {
                                    size_t nsz = 8u, nal = 8u;
                                    bool nextra = false;
                                    ext_desc_layout(static_cast<const uint8_t*>(fdesc), nsz, nal, 0, &nextra);
                                    if (nsz > 0u && nsz < 65536u) { f_size = nsz; f_align = nal; }
                                    f_extra = nextra;
                                }
                            } else if (fkind == 0x12u) {
                                size_t nsz = 8u, nal = 8u;
                                bool nextra = false;
                                ext_desc_layout(static_cast<const uint8_t*>(fdesc), nsz, nal, 0, &nextra);
                                if (nsz > 0u && nsz < 65536u) { f_size = nsz; f_align = nal; }
                                f_extra = nextra;
                            } else if (fkind == 0x03u) {
                                f_size = ((fflags & 0x10000u) != 0u) ? 40u : 16u;
                                f_align = 8u;
                            } else if (fkind == 0x10u) {
                                f_size = 8u; f_align = 8u; f_extra = true;
                            }
                        }
                        if (tp[5] == 'S' && tp[6] == 'g') {
                            if (!f_extra) f_size += 1u;
                        }
                    } else {
                        char tbuf[80] = {};
                        size_t tl = 0u;
                        while (tl + 1u < sizeof(tbuf) && tp[tl] != 0u) {
                            tbuf[tl] = static_cast<char>(tp[tl]);
                            ++tl;
                        }
                        auto ends_with = [&](const char* suf) -> bool {
                            size_t sl = strlen(suf);
                            return tl >= sl && memcmp(tbuf + tl - sl, suf, sl) == 0;
                        };
                        if (tl == 2u && tbuf[0] == 'S' && tbuf[1] == 'b') {
                            f_size = 1u; f_align = 1u;
                        } else if (tl >= 2u && tbuf[0] == 'S' && tbuf[1] == 'S') {
                            f_size = 16u; f_align = 8u;
                        } else if ((tl == 2u && tbuf[0] == 'S' && tbuf[1] == 'f')) {
                            f_size = 4u; f_align = 4u;
                        } else if (tl == 2u && tbuf[0] == 'S' &&
                                   (tbuf[1] == 'd' || tbuf[1] == 'i' || tbuf[1] == 'q' || tbuf[1] == 'u')) {
                            f_size = 8u; f_align = 8u;
                        } else if (ends_with("cSg") || (tl >= 1u && tbuf[tl - 1u] == 'c')) {
                            // Optional/plain thick Swift function value: 2 pointers
                            f_size = 16u; f_align = 8u;
                        } else if (tl >= 2u && tbuf[0] == 'S' &&
                                   (tbuf[1] == 'a' || tbuf[1] == 'D' || tbuf[1] == 'h')) {
                            // Array / Dictionary / Set (including Optional suffix)
                            f_size = 8u; f_align = 8u;
                        } else if (tl >= 1u && (tbuf[0] == 'x' || tbuf[0] == 'q')) {
                            size_t gs = 0u, ga = 0u; uint32_t gx = 0u;
                            if (meta_size_align(arg0, gs, ga, &gx)) {
                                if (tl >= 3u && tbuf[1] == 'S' &&
                                    (tbuf[2] == 'g' || tbuf[2] == 'q') && gx == 0u) {
                                    gs += 1u;
                                }
                                f_size = gs; f_align = ga;
                            }
                        }
                    }
                }
                offset = (offset + f_align - 1u) & ~(f_align - 1u);
                if (i < 64u) field_offsets[i] = static_cast<uint64_t>(offset);
                if (f_align > max_align) max_align = f_align;
                offset += f_size;
            }
            final_size = (offset + max_align - 1u) & ~(max_align - 1u);
            final_stride = final_size;
            final_align = max_align;
            meta_kind = (dkind == 0x10u) ? kMetadataKindClass : kMetadataKindStruct;
            if (dkind == 0x10u && num_fields_out >= 4u) {
                char fbuf[256]; size_t fo = 0;
                for (uint32_t i = 0; i < num_fields_out && i < 8u; ++i) {
                    int n = snprintf(fbuf + fo, sizeof(fbuf) - fo, "%s%llu",
                                     i ? "," : "", (unsigned long long)field_offsets[i]);
                    if (n < 0 || (size_t)n >= sizeof(fbuf) - fo) break;
                    fo += (size_t)n;
                }
                bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "gen class layout desc=%p size=%zu align=%zu fields=%s",
                             desc, final_size, final_align, fbuf);
            }
        }
    } else if (dkind == 0x12u) {
        meta_kind = kMetadataKindEnum;
        size_t esz = 0u, eal = 1u;
        bool eextra = false;
        ext_desc_layout(static_cast<const uint8_t*>(description), esz, eal, 0, &eextra);
        if (esz > 0u) {
            final_size = esz;
            final_align = (eal < 1u) ? 1u : eal;
            final_stride = (esz + final_align - 1u) & ~(final_align - 1u);
        }
        bir_diag_log(BIR_DIAG_INFO, "swiftmeta",
                     "gen enum layout desc=%p size=%zu stride=%zu align=%zu",
                     description, final_size, final_stride, final_align);
    }

    if (meta_kind == kMetadataKindClass) {
        // VWT for a class metadata describes the class *reference* value (8 bytes),
        // not the heap instance size stored at metadata+0x30.
        init_default_vwt(full->owned_vwt, sizeof(void*), sizeof(void*),
                         static_cast<uint32_t>(alignof(void*) - 1u), 0xFFFFu);
    } else {
        init_default_vwt(full->owned_vwt, final_size, final_stride,
                         static_cast<uint32_t>(final_align - 1u));
    }
    full->value_witnesses = &full->owned_vwt;
    full->kind            = meta_kind;
    full->descriptor      = description;
    full->generic_arg0    = arg0;
    *reinterpret_cast<const void**>(full->abi_extra + 0x30u) = arg0;

    uint8_t* ap = reinterpret_cast<uint8_t*>(&full->kind);
    if (num_fields_out > 0u && field_off_words_out >= 2u) {
        for (uint32_t i = 0u; i < num_fields_out && i < 64u; ++i) {
            const size_t meta_off = static_cast<size_t>(field_off_words_out) * 8u +
                                    static_cast<size_t>(i) * 8u;
            if (meta_off >= 0x10u && meta_off + 8u <= 0x20u + sizeof(full->abi_extra)) {
                memcpy(ap + meta_off, &field_offsets[i], sizeof(uint64_t));
            }
        }
    }
    if (meta_kind == kMetadataKindClass) {
        const uint32_t sz32 = static_cast<uint32_t>(final_size);
        const uint16_t am16 = static_cast<uint16_t>((final_align >= 1u) ? (final_align - 1u) : 0u);
        memcpy(ap + 0x30u, &sz32, sizeof(sz32));
        memcpy(ap + 0x34u, &am16, sizeof(am16));
    }

    const void* addr_point = &full->kind;
    if (dkind == 0x10u) {
        uintptr_t vtable[64] = {};
        bir_collect_class_vtable(static_cast<const uint8_t*>(description), vtable, 0);
        for (uint32_t slot = 0u; slot < 64u; ++slot) {
            if (vtable[slot] != 0u) {
                const uintptr_t v = vtable[slot];
                memcpy(reinterpret_cast<uint8_t*>(&full->kind) + static_cast<size_t>(slot) * 8u,
                       &v, sizeof(v));
                bir_diag_log(BIR_DIAG_INFO, "vtab", "fill desc=%p meta=%p slot=%u impl=%p",
                             description, &full->kind, slot, reinterpret_cast<void*>(v));
            }
        }
    }
    g_generic_metadata[key] = full;
    g_managed_metadata.insert(addr_point);
    g_metadata_layouts[addr_point] = SwiftLayoutRecord{
        meta_kind, final_size, final_stride, static_cast<uint32_t>(final_align - 1u), num_fields_out};
    return {addr_point, kMetadataStateComplete};
}

void read_field_layout(const void* field_type, size_t& out_size, size_t& out_align) {
    out_size  = sizeof(void*);
    out_align = alignof(void*);
    if (!field_type) return;
    if (reinterpret_cast<uintptr_t>(field_type) < 0x10000u) return;

    const auto* tl = static_cast<const SwiftTypeLayout*>(field_type);
    if (tl->size <= (1ull << 30)) {
        out_size = tl->size;
    }
    const uint32_t mask = tl->flags & 0xFFu;
    size_t align = static_cast<size_t>(mask) + 1u;
    if (align == 0u || (align & (align - 1u)) != 0u || align > 64u) {
        align = alignof(void*);
    }
    out_align = align;
}

void rt_swift_initStructMetadata(void* self,
                                 size_t,
                                 size_t num_fields,
                                 const void* const* field_types,
                                 uint32_t* field_offsets) {
    size_t offset    = 0u;
    size_t max_align = 1u;
    for (size_t i = 0u; i < num_fields; ++i) {
        size_t f_size  = sizeof(void*);
        size_t f_align = alignof(void*);
        read_field_layout(field_types ? field_types[i] : nullptr, f_size, f_align);
        offset = (offset + f_align - 1u) & ~(f_align - 1u);
        if (field_offsets) {
            field_offsets[i] = static_cast<uint32_t>(offset);
        }
        offset += f_size;
        if (f_align > max_align) max_align = f_align;
    }

    const size_t total_size   = offset;
    const size_t total_stride =
        (total_size == 0u) ? 1u : ((total_size + max_align - 1u) & ~(max_align - 1u));
    const size_t align_mask = max_align - 1u;

    if (!self) return;
    std::lock_guard<std::mutex> lk(g_swift_meta_mu);
    g_metadata_layouts[self] =
        SwiftLayoutRecord{kMetadataKindStruct, total_size, total_stride, align_mask, num_fields};
    if (g_managed_metadata.count(self) != 0u) {
        auto* full = reinterpret_cast<SwiftFullMetadata*>(
            static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
        full->owned_vwt.layout.size   = total_size;
        full->owned_vwt.layout.stride = total_stride;
        full->owned_vwt.layout.flags  = static_cast<uint32_t>((align_mask & 0xFFu) | (total_size > 24u ? 0x20000u : 0u));
    }
}

SwiftMetadataDependency rt_swift_initClassMetadata2(void* self,
                                                    size_t,
                                                    size_t num_fields,
                                                    const void* const* field_types,
                                                    size_t* field_offsets) {
    // Swift 类实例从 16 字节 SwiftHeapObject 头部之后开始布局字段
    size_t offset    = sizeof(SwiftHeapObject);
    size_t max_align = alignof(void*);
    for (size_t i = 0u; i < num_fields; ++i) {
        size_t f_size  = sizeof(void*);
        size_t f_align = alignof(void*);
        read_field_layout(field_types ? field_types[i] : nullptr, f_size, f_align);
        offset = (offset + f_align - 1u) & ~(f_align - 1u);
        if (field_offsets) {
            field_offsets[i] = offset;
        }
        offset += f_size;
        if (f_align > max_align) max_align = f_align;
    }

    const size_t total_size   = offset;
    const size_t total_stride = (total_size + max_align - 1u) & ~(max_align - 1u);
    const size_t align_mask   = max_align - 1u;

    if (self) {
        std::lock_guard<std::mutex> lk(g_swift_meta_mu);
        g_metadata_layouts[self] =
            SwiftLayoutRecord{kMetadataKindClass, total_size, total_stride, align_mask, num_fields};
    }
    return {nullptr, 0u};
}

SwiftMetadataResponse rt_swift_checkMetadataState(size_t, const void* type) {
    return {type, kMetadataStateComplete};
}

extern "C" bool bir_isuniq_impl(void* object, uintptr_t gx29) {
    if (gx29) {
        const uintptr_t ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        if ((ra & 0xfffull) == 0x8a8ull) {
            const uint64_t* a = reinterpret_cast<const uint64_t*>(gx29 - 0xa8u);
            bir_diag_log(BIR_DIAG_INFO, "dbgslot",
                         "isuniq ra=%p gx29=%p s-a8=%llx s-a0=%llx s-98=%llx s-90=%llx",
                         (void*)ra, (void*)gx29,
                         (unsigned long long)a[0], (unsigned long long)a[1],
                         (unsigned long long)a[2], (unsigned long long)a[3]);
        }
    }
    if (!object) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(object);
    if ((bits & (1ull << 63)) != 0u || (bits & 0x7u) != 0u) {
        return false;
    }
    const auto* heap_obj = static_cast<const SwiftHeapObject*>(object);
    return heap_obj->refcount.load(std::memory_order_acquire) == 1;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) bool bir_isuniq_naked() {
    __asm__ volatile("mov x1, x29\n\tb " BIR_ASM_SYM("bir_isuniq_impl") "\n\t");
}
#else
extern "C" bool bir_isuniq_naked(void* object) {
    return bir_isuniq_impl(object, 0u);
}
#endif

const void* rt_swift_getObjectType(void* object) {
    if (!object) return nullptr;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(object);
    // Android bionic 堆指针可能带顶字节标签（0xb4...），TBI 下可直接解引用；
    // 仅低位标记或非 b4 的高位标签视为 tagged pointer。
    if ((bits & 0x7u) != 0u) {
        bir_diag_log(BIR_DIAG_WARN, "swiftmeta", "getObjectType tagged obj=%p", object);
        return nullptr;
    }
    const uintptr_t top8 = bits >> 56;
    if (top8 != 0u && top8 != 0xB4u) {
        bir_diag_log(BIR_DIAG_WARN, "swiftmeta", "getObjectType badtag obj=%p top8=%02x", object, (unsigned)top8);
        return nullptr;
    }
    const void* meta = static_cast<const SwiftHeapObject*>(object)->metadata;
    if (meta && bir::low_contains(meta) == false) {
        // guest ObjC/Swift 类包装：若登记了原始 guest 类对象，返回其 Swift 兼容 metadata
        return bir::objc_swift_metadata_for_isa(meta);
    }
    return meta;
}

bool is_registered_metadata_unlocked(const void* p) {
    return g_managed_metadata.count(p) != 0u || g_metadata_layouts.count(p) != 0u ||
           p == async_task_metadata_addr();
}

const void* rt_swift_getDynamicType(void* value, const void* self, bool existential_metatype) {
    if (!value) return self;
    if (!self) {
        return rt_swift_getObjectType(value);
    }

    uintptr_t kind = kMetadataKindStruct;
    bool known_layout = false;
    {
        std::lock_guard<std::mutex> lk(g_swift_meta_mu);
        auto it = g_metadata_layouts.find(self);
        if (it != g_metadata_layouts.end()) {
            kind = it->second.kind;
            known_layout = true;
        } else if (self == async_task_metadata_addr()) {
            kind = kMetadataKindClass;
            known_layout = true;
        }
    }

    if (!known_layout) {
        if (reinterpret_cast<uintptr_t>(self) < 0x10000u) {
            return self;
        }
        kind = *static_cast<const uintptr_t*>(self);
    }

    if (kind == kMetadataKindStruct || kind == kMetadataKindEnum ||
        kind == kMetadataKindOptional || kind == kMetadataKindTuple ||
        kind == kMetadataKindFunction || kind == kMetadataKindMetatype) {
        return self;
    }

    if (kind == kMetadataKindExistential) {
        if (existential_metatype) return self;
        const void* dyn = reinterpret_cast<const void* const*>(value)[3];
        return dyn ? dyn : self;
    }

    // Class / ObjCClassWrapper：兼容标准 Swift OpaqueValue* (HeapObject**) 与直接传入 HeapObject*
    const void* first_word = *reinterpret_cast<const void* const*>(value);
    if (!first_word) return self;

    bool first_is_meta = (first_word == self);
    if (!first_is_meta) {
        std::lock_guard<std::mutex> lk(g_swift_meta_mu);
        first_is_meta = is_registered_metadata_unlocked(first_word);
    }
    if (first_is_meta || reinterpret_cast<uintptr_t>(first_word) < 0x10000u) {
        return first_word;
    }

    const auto* obj = static_cast<const SwiftHeapObject*>(first_word);
    return obj->metadata ? obj->metadata : self;
}

} // namespace

void bir_collect_class_vtable_export_impl(const void* desc, uintptr_t* out) {
    if (!desc || !out) return;
    bir_collect_class_vtable(static_cast<const uint8_t*>(desc), out, 0);
}

extern "C" const void* bir_get_generic_metadata_for_desc(const void* description) {
    const SwiftMetadataResponse r = rt_swift_getGenericMetadata(0u, nullptr, description);
    return r.value;
}

void register_plist_serialization_class() {
    auto* ns_obj = objc_register_builtin_class("NSObject", nullptr);

    g_nsnull_cls = objc_register_builtin_class("NSNull", ns_obj);
    objc_add_class_method(g_nsnull_cls, "null", reinterpret_cast<void*>(imp_NSNull_null));
    if (!g_nsnull_singleton) {
        g_nsnull_singleton = static_cast<ObjcObject*>(objc_alloc_object(g_nsnull_cls));
        if (g_nsnull_singleton) g_nsnull_singleton->refcount = 1000000;
    }

    auto* plist_cls = objc_register_builtin_class("NSPropertyListSerialization", ns_obj);
    objc_add_class_method(plist_cls,
                          "propertyListWithData:options:format:error:",
                          reinterpret_cast<void*>(imp_NSPropertyList_propertyListWithData));
    objc_add_class_method(plist_cls,
                          "propertyList:isValidForFormat:",
                          reinterpret_cast<void*>(imp_NSPropertyList_isValidForFormat));
}

} // namespace bir

extern "C" void bir_collect_class_vtable_export(const void* desc, uintptr_t* out, size_t count) {
    if (!desc || !out || count == 0u) return;
    if (count > 64u) count = 64u;
    memset(out, 0, count * sizeof(uintptr_t));
    bir::bir_collect_class_vtable_export_impl(desc, out);
}

extern "C" void* bir_resolve_swift_ext_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // Swift Allocator & Concurrency Task Memory
    if (strcmp(s, "swift_slowAlloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_slowAlloc);
    if (strcmp(s, "swift_slowDealloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_slowDealloc);
    if (strcmp(s, "swift_task_alloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_alloc);
    if (strcmp(s, "swift_task_dealloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_dealloc);
    if (strcmp(s, "swift_task_create") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_create);
    if (strcmp(s, "swift_getCurrentAsyncTask") == 0 || strcmp(s, "swift_task_getCurrent") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getCurrentAsyncTask);

    // Swift Metadata & Witness Tables
    if (strcmp(s, "swift_getWitnessTable") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getWitnessTable);
    if (strcmp(s, "swift_conformsToProtocol") == 0 || strcmp(s, "swift_conformsToProtocol2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_conformsToProtocol);
    if (strcmp(s, "swift_getGenericMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getGenericMetadata);
    if (strcmp(s, "swift_initStructMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initStructMetadata);
    if (strcmp(s, "swift_initClassMetadata2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initClassMetadata2);
    if (strcmp(s, "swift_checkMetadataState") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_checkMetadataState);
    if (strcmp(s, "swift_isUniquelyReferenced_nonNull_native") == 0 ||
        strcmp(s, "swift_isUniquelyReferenced_native") == 0)
        return reinterpret_cast<void*>(reinterpret_cast<void*>(&bir::bir_isuniq_naked));
    if (strcmp(s, "swift_getDynamicType") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getDynamicType);
    if (strcmp(s, "swift_getObjectType") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getObjectType);

    return nullptr;
}
