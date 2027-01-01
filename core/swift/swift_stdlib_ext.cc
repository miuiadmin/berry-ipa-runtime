// 洁净室 Swift 5.5–6.0 Concurrency/Metadata ABI 扩展与 Foundation NSPropertyListSerialization：
// 覆盖 swift_slowAlloc / swift_slowDealloc、swift_task_alloc / swift_task_dealloc / swift_task_create /
// swift_getCurrentAsyncTask、Metadata & Witness Table 实例化与布局引擎、动态类型查询与唯一引用判定，
// 以及基于 bir::parse_plist() 的 NSPropertyListSerialization (+propertyListWithData:options:format:error:)。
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
    for (const ObjcClass* c = hdr->isa; c; c = c->superclass) {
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
    if (posix_memalign(&mem, align, alloc_size) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, alloc_size);
    return mem;
}

void rt_swift_slowDealloc(void* ptr, size_t, size_t) {
    if (ptr) free(ptr);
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
    if (posix_memalign(&mem, kSwiftDefaultAlign, total_needed) != 0 || !mem) {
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
        free(hdr);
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

std::mutex g_swift_meta_mu;
std::unordered_map<PtrPairKey, SwiftWitnessTableRecord*, PtrPairHash> g_witness_tables;
std::unordered_map<PtrPairKey, SwiftFullMetadata*, PtrPairHash>       g_generic_metadata;
std::unordered_set<const void*>                                       g_managed_metadata;
std::unordered_map<const void*, SwiftLayoutRecord>                    g_metadata_layouts;

size_t vwt_size_of(const void* meta) {
    if (!meta) return sizeof(void*);
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    return vwt ? vwt->layout.size : sizeof(void*);
}

void vwt_noop_destroy(void*, const void*) {}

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

void init_default_vwt(SwiftValueWitnessTable& vwt, size_t size, size_t stride, uint32_t align_mask) {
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

const void* async_task_metadata_addr() {
    static SwiftValueWitnessTable s_vwt = []() {
        SwiftValueWitnessTable vwt{};
        init_default_vwt(vwt, sizeof(void*), sizeof(void*), sizeof(void*) - 1u);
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
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftAsyncTask)) != 0 || !mem) {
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
        rec->slots[2] = instantiation_args[0];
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

SwiftMetadataResponse rt_swift_getGenericMetadata(size_t,
                                                  const void* const* arguments,
                                                  const void* description) {
    if (!description) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* arg0 = arguments ? arguments[0] : nullptr;

    std::lock_guard<std::mutex> lk(g_swift_meta_mu);
    const PtrPairKey key{description, arg0};
    auto it = g_generic_metadata.find(key);
    if (it != g_generic_metadata.end()) {
        return {&it->second->kind, kMetadataStateComplete};
    }

    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftFullMetadata)) != 0 || !mem) {
        return {nullptr, kMetadataStateComplete};
    }
    memset(mem, 0, sizeof(SwiftFullMetadata));
    auto* full = static_cast<SwiftFullMetadata*>(mem);
    init_default_vwt(full->owned_vwt, sizeof(void*), sizeof(void*), sizeof(void*) - 1u);
    full->value_witnesses = &full->owned_vwt;
    full->kind            = kMetadataKindStruct;
    full->descriptor      = description;
    full->generic_arg0    = arg0;
    *reinterpret_cast<const void**>(full->abi_extra + 0x30u) = arg0;

    const void* addr_point = &full->kind;
    g_generic_metadata[key] = full;
    g_managed_metadata.insert(addr_point);
    g_metadata_layouts[addr_point] = SwiftLayoutRecord{
        kMetadataKindStruct, sizeof(void*), sizeof(void*), sizeof(void*) - 1u, 0u};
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
        full->owned_vwt.layout.flags  = static_cast<uint32_t>(align_mask & 0xFFu);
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

bool rt_swift_isUniquelyReferenced_nonNull_native(void* object) {
    if (!object) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(object);
    if ((bits & (1ull << 63)) != 0u || (bits & 0x7u) != 0u) {
        return false;
    }
    const auto* heap_obj = static_cast<const SwiftHeapObject*>(object);
    return heap_obj->refcount.load(std::memory_order_acquire) == 1;
}

const void* rt_swift_getObjectType(void* object) {
    if (!object) return nullptr;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(object);
    if ((bits & (1ull << 63)) != 0u || (bits & 0x7u) != 0u) {
        return nullptr;
    }
    return static_cast<const SwiftHeapObject*>(object)->metadata;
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
        return reinterpret_cast<void*>(bir::rt_swift_isUniquelyReferenced_nonNull_native);
    if (strcmp(s, "swift_getDynamicType") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getDynamicType);
    if (strcmp(s, "swift_getObjectType") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getObjectType);

    return nullptr;
}
