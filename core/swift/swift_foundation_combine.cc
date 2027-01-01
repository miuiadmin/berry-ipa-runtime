// 洁净室 Combine 发布/订阅引擎 + Swift Foundation 覆盖层桥接 + $s10Foundation / $s7Combine
// 符号解析器：
// - PassthroughSubject / CurrentValueSubject 线程安全 subject、sink、AnyCancellable 取消
// - Foundation NSURL / NSData / NSJSONSerialization 双向桥接（复用现有 ObjC 运行时类）
// - 单前导 '_' 容忍；仅处理 $s7Combine... 与 $s10Foundation... 两模块
// - 具体 ABI 包装（ARM64 x20 self + x0.. 参数，兼容 C 风格回退）+ 结构化描述符/元数据/见证表回退
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bir {

// ---------------------------------------------------------------------------
// Swift 值类型桥接 ABI 结构（16 字节，ARM64 走 x0/x1 寄存器对）
// ---------------------------------------------------------------------------
struct SwiftStringABI {
    uint64_t count_and_flags;
    void*    object;
};
static_assert(sizeof(SwiftStringABI) == 16u, "SwiftStringABI must be 16 bytes");
static_assert(std::is_trivially_copyable_v<SwiftStringABI>, "SwiftStringABI must be trivial");

struct SwiftValueBoxABI {
    void*    storage;
    uint64_t aux;
};
static_assert(sizeof(SwiftValueBoxABI) == 16u, "SwiftValueBoxABI must be 16 bytes");

struct SwiftUUIDABI {
    uint64_t lo;
    uint64_t hi;
};
static_assert(sizeof(SwiftUUIDABI) == 16u, "SwiftUUIDABI must be 16 bytes");

struct SwiftMetaResponseABI {
    const void* value;
    size_t      state;
};
static_assert(sizeof(SwiftMetaResponseABI) == 16u, "SwiftMetaResponseABI must be 16 bytes");

namespace {

constexpr uint64_t kCombineSubjectMagic     = 0x424952434F4D4253ull; // "BIRCOMBS"
constexpr uint64_t kCombineCancellableMagic = 0x42495243414E4345ull; // "BIRCANCE"
constexpr uint64_t kJSONCoderHandleMagic    = 0x4249524A534F4E43ull; // "BIRJSONC"

constexpr double kUnixToReferenceDateOffset = 978307200.0; // 2001-01-01T00:00:00Z

// ---------------------------------------------------------------------------
// Combine 订阅状态机
// ---------------------------------------------------------------------------
struct SubscriberState {
    std::atomic<bool> active{true};
};

struct CombineSubscriber {
    uint64_t                        id = 0;
    std::shared_ptr<SubscriberState> state;
    void*                           block = nullptr;
    bool                            owns_block = false;
};

struct CombineSubject {
    uint64_t magic = kCombineSubjectMagic;
    bool     is_current_value = false;
    void*    current_value = nullptr;
    std::vector<CombineSubscriber> subs;
    std::mutex mu;
    uint64_t next_id = 1;
};

struct CombineCancellable {
    uint64_t magic = kCombineCancellableMagic;
    std::weak_ptr<CombineSubject> subject;
    uint64_t sub_id = 0;
    std::shared_ptr<SubscriberState> state;
    std::atomic<bool> cancelled{false};
};

struct CombineBlockHeader {
    void*   isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void*, ...);
};

struct SwiftJSONCoderHandle {
    uint64_t magic = kJSONCoderHandleMagic;
    bool     is_encoder = false;
};

std::mutex g_registry_mu;
std::unordered_map<const void*, std::shared_ptr<CombineSubject>> g_subjects;
std::unordered_map<const void*, std::shared_ptr<CombineCancellable>> g_cancellables;

// 对象追踪（避免对未知指针解引用；仅工具包装器使用）
std::mutex g_track_mu;
std::unordered_set<const void*> g_known_nsdata;
std::unordered_set<const void*> g_known_nsurl;

// Foundation ObjC 运行时初始化
std::mutex g_ensure_mu;
bool g_foundation_ensured = false;

// 结构化回退缓存
std::mutex g_struct_mu;
struct alignas(16) StructuralEntry {
    alignas(16) uint8_t descriptor[512];
    alignas(16) uint8_t metadata[128];
    alignas(16) uint8_t witness[512];
    alignas(16) uint8_t vwt[256];
    std::string symbol;
    std::string type_name;
};
std::unordered_map<std::string, std::unique_ptr<StructuralEntry>> g_struct_cache;
std::unordered_set<const void*> g_metadata_ptrs;
std::unordered_map<std::string, size_t> g_meta_slot_index;
size_t g_next_meta_slot = 0;

// ---------------------------------------------------------------------------
// 基础工具
// ---------------------------------------------------------------------------
bool ends_with(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    return s.size() >= slen && s.compare(s.size() - slen, slen, suffix) == 0;
}

bool contains(const char* s, const char* needle) {
    return std::strstr(s, needle) != nullptr;
}

void write_u32(uint8_t* p, size_t off, uint32_t v) {
    std::memcpy(p + off, &v, sizeof(v));
}

void write_u64(uint8_t* p, size_t off, uint64_t v) {
    std::memcpy(p + off, &v, sizeof(v));
}

uint64_t double_to_bits(double v) {
    uint64_t out = 0;
    std::memcpy(&out, &v, sizeof(out));
    return out;
}

double bits_to_double(uint64_t bits) {
    double out = 0.0;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// ---------------------------------------------------------------------------
// ObjC 类/方法访问
// ---------------------------------------------------------------------------
ObjcClass* lookup_class_raw(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    if (!fn) return nullptr;
    return static_cast<ObjcClass*>(fn(name));
}

void ensure_foundation_runtime() {
    std::lock_guard<std::mutex> lk(g_ensure_mu);
    if (g_foundation_ensured) return;
    objc_init_runtime();
    if (!lookup_class_raw("NSString")) register_foundation_classes();
    if (!lookup_class_raw("NSJSONSerialization")) register_foundation_ext_classes();
    if (!lookup_class_raw("NSKeyedArchiver")) register_foundation_archiver_classes();
    if (!lookup_class_raw("NSURL")) register_network_and_runloop_classes();
    g_foundation_ensured = true;
}

void* make_nsstring(const std::string& text) {
    ObjcClass* cls = lookup_class_raw("NSString");
    if (!cls) return nullptr;
    auto* s = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (!s) return nullptr;
    s->text = text;
    return s;
}

void* make_nsstring_cstr(const char* text) {
    return make_nsstring(text ? std::string(text) : std::string());
}

void* foundation_class_value(const char* cls_name, const char* sel) {
    ObjcClass* cls = lookup_class_raw(cls_name);
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, sel);
    if (!imp) return nullptr;
    auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
    return fn(cls, sel);
}

void* foundation_url_from_string(void* ns_string) {
    ObjcClass* cls = lookup_class_raw("NSURL");
    if (!cls || !ns_string) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "URLWithString:");
    if (!imp) return nullptr;
    auto fn = reinterpret_cast<void* (*)(void*, const char*, void*)>(imp);
    return fn(cls, "URLWithString:", ns_string);
}

uint64_t nsdata_length(void* ns_data) {
    if (!ns_data) return 0;
    void* imp = bir_objc_lookup_imp(ns_data, "length");
    if (!imp) return 0;
    auto fn = reinterpret_cast<uint64_t (*)(void*, const char*)>(imp);
    return fn(ns_data, "length");
}

void* make_nsdata_bytes(const void* bytes, size_t len) {
    ObjcClass* cls = lookup_class_raw("NSData");
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "dataWithBytes:length:");
    if (!imp) return nullptr;
    const void* src = (bytes && len) ? bytes : nullptr;
    uint64_t n = (bytes && len) ? static_cast<uint64_t>(len) : 0u;
    auto fn = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(imp);
    return fn(cls, "dataWithBytes:length:", src, n);
}

void track_nsdata(void* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(g_track_mu);
    g_known_nsdata.insert(obj);
}

void track_nsurl(void* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(g_track_mu);
    g_known_nsurl.insert(obj);
}

const void* pick_known_direct(const std::unordered_set<const void*>& set,
                              const void* c0, const void* c1, const void* c2) {
    std::lock_guard<std::mutex> lk(g_track_mu);
    if (c0 && set.count(c0)) return c0;
    if (c1 && set.count(c1)) return c1;
    if (c2 && set.count(c2)) return c2;
    return nullptr;
}

const void* pick_known_with_deref(const std::unordered_set<const void*>& set,
                                  const void* c0, const void* c1, const void* c2) {
    std::lock_guard<std::mutex> lk(g_track_mu);
    if (c0 && set.count(c0)) return c0;
    if (c1 && set.count(c1)) return c1;
    if (c2 && set.count(c2)) return c2;
    const void* cands[3] = {c0, c1, c2};
    for (const void* p : cands) {
        if (!p) continue;
        const uintptr_t v = reinterpret_cast<uintptr_t>(p);
        if (v < 0x1000u || (v & (sizeof(void*) - 1u)) != 0u) continue;
        const void* word = nullptr;
        std::memcpy(&word, p, sizeof(word));
        if (word && set.count(word)) return word;
    }
    return nullptr;
}

bool is_known_metadata(const void* p) {
    if (!p) return false;
    std::lock_guard<std::mutex> lk(g_struct_mu);
    return g_metadata_ptrs.count(p) != 0;
}

// ---------------------------------------------------------------------------
// Swift String 桥（复用 swift_collections_bridge 已有实现）
// ---------------------------------------------------------------------------
using BridgeToObjcFn    = void* (*)(SwiftStringABI);
using BridgeFromObjcFn  = SwiftStringABI (*)(const void*);

void* swift_string_to_nsstring(const SwiftStringABI& s) {
    auto fn = reinterpret_cast<BridgeToObjcFn>(
        bir_resolve_swift_stdlib_symbol("$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF"));
    if (!fn) return nullptr;
    return fn(s);
}

SwiftStringABI nsstring_to_swift_string(const void* ns_str) {
    auto fn = reinterpret_cast<BridgeFromObjcFn>(
        bir_resolve_swift_stdlib_symbol(
            "$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ"));
    if (!fn) {
        SwiftStringABI empty{0u, nullptr};
        return empty;
    }
    return fn(ns_str);
}

// ---------------------------------------------------------------------------
// Combine 句柄管理
// ---------------------------------------------------------------------------
std::shared_ptr<CombineSubject> lookup_subject(void* subject) {
    if (!subject) return nullptr;
    std::lock_guard<std::mutex> lk(g_registry_mu);
    auto it = g_subjects.find(subject);
    return (it == g_subjects.end()) ? nullptr : it->second;
}

bool is_live_subject(const void* subject) {
    if (!subject) return false;
    std::lock_guard<std::mutex> lk(g_registry_mu);
    return g_subjects.find(subject) != g_subjects.end();
}

bool is_live_cancellable(const void* cancellable) {
    if (!cancellable) return false;
    std::lock_guard<std::mutex> lk(g_registry_mu);
    return g_cancellables.find(cancellable) != g_cancellables.end();
}

void* allocate_subject(bool current_value_kind, void* initial_value) {
    auto subject = std::make_shared<CombineSubject>();
    subject->is_current_value = current_value_kind;
    subject->current_value = initial_value;
    void* raw = subject.get();
    std::lock_guard<std::mutex> lk(g_registry_mu);
    g_subjects[raw] = std::move(subject);
    return raw;
}

void release_block_copy(void* block) {
    if (!block) return;
    auto fn = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
    if (fn) fn(block);
}

void invoke_subscriber_block(void* block, void* value) {
    if (!block) return;
    auto* b = static_cast<CombineBlockHeader*>(block);
    if (!b->invoke) return;
    auto fn = reinterpret_cast<void (*)(void*, void*)>(b->invoke);
    fn(block, value);
}

void* copy_block_if_available(void* block, bool& owns_copy) {
    owns_copy = false;
    if (!block) return nullptr;
    auto fn = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    if (fn) {
        void* copied = fn(block);
        if (copied) {
            owns_copy = true;
            return copied;
        }
    }
    return block;
}

void* pick_live_subject(void* self20, void* a0, void* a1) {
    if (is_live_subject(self20)) return self20;
    if (is_live_subject(a0)) return a0;
    if (is_live_subject(a1)) return a1;
    return nullptr;
}

void* pick_live_cancellable(void* self20, void* a0, void* a1) {
    if (is_live_cancellable(self20)) return self20;
    if (is_live_cancellable(a0)) return a0;
    if (is_live_cancellable(a1)) return a1;
    return nullptr;
}

// ---------------------------------------------------------------------------
// 随机 UUID 辅助
// ---------------------------------------------------------------------------
uint64_t random_u64() {
#if defined(__APPLE__)
    uint64_t v = 0;
    arc4random_buf(&v, sizeof(v));
    return v;
#else
    static std::mutex rng_mu;
    static std::mt19937_64 rng(std::random_device{}());
    std::lock_guard<std::mutex> lk(rng_mu);
    return rng();
#endif
}

void format_uuid(const uint8_t bytes[16], char out[37]) {
    std::snprintf(out, 37,
                  "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  bytes[0], bytes[1], bytes[2], bytes[3],
                  bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11],
                  bytes[12], bytes[13], bytes[14], bytes[15]);
}

// ---------------------------------------------------------------------------
// 结构化符号回退
// ---------------------------------------------------------------------------

} // namespace

namespace {

// 元数据访问器 thunk 表（纯 C++ 静态函数，无需可执行内存分配）
constexpr size_t kMetaThunkSlotCount = 256u;
struct MetaThunkSlot {
    const void* metadata = nullptr;
};
MetaThunkSlot g_meta_thunk_slots[kMetaThunkSlotCount];

template <size_t I>
SwiftMetaResponseABI meta_thunk_entry() {
    SwiftMetaResponseABI r{g_meta_thunk_slots[I].metadata, 0u};
    return r;
}

template <size_t... Is>
constexpr std::array<SwiftMetaResponseABI (*)(), sizeof...(Is)>
make_meta_thunk_table(std::index_sequence<Is...>) {
    return std::array<SwiftMetaResponseABI (*)(), sizeof...(Is)>{&meta_thunk_entry<Is>...};
}

constexpr auto g_meta_thunk_table =
    make_meta_thunk_table(std::make_index_sequence<kMetaThunkSlotCount>{});

StructuralEntry* get_or_create_entry_locked(const std::string& sym) {
    auto& slot = g_struct_cache[sym];
    if (!slot) {
        slot = std::make_unique<StructuralEntry>();
        std::memset(slot->descriptor, 0, sizeof(slot->descriptor));
        std::memset(slot->metadata, 0, sizeof(slot->metadata));
        std::memset(slot->witness, 0, sizeof(slot->witness));
        std::memset(slot->vwt, 0, sizeof(slot->vwt));
        slot->symbol = sym;
        slot->type_name = sym;
    }
    return slot.get();
}

uint32_t nominal_kind_from_symbol(const std::string& sym, size_t suffix_len) {
    // 例如 $s7Combine4JustVN（N 前为 V=struct）、...SubjectCMa（Ma 前为 C=class）、...PublishersON
    if (sym.size() > suffix_len) {
        const char marker = sym[sym.size() - suffix_len - 1u];
        if (marker == 'C') return 16u; // class
        if (marker == 'O') return 18u; // enum
        if (marker == 'P') return 3u;  // protocol
    }
    return 17u; // struct
}

uint64_t metadata_kind_from_symbol(const std::string& sym, size_t suffix_len) {
    const uint32_t kind_flag = nominal_kind_from_symbol(sym, suffix_len);
    if (kind_flag == 16u) return 0u;    // class metadata kind
    if (kind_flag == 18u) return 0x201u; // enum
    return 0x200u;                      // struct
}

void init_nominal_descriptor(StructuralEntry& entry, const std::string& sym, size_t suffix_len) {
    uint8_t* d = entry.descriptor;
    const uint32_t kind_flag = nominal_kind_from_symbol(sym, suffix_len);
    write_u32(d, 0, kind_flag);       // ContextDescriptorFlags: low 5 bits kind
    write_u32(d, 4, 0u);              // Parent (relative offset, null)
    write_u32(d, 8, 48u);             // Name relative offset -> offset 56
    write_u32(d, 12, 0u);             // AccessFunctionPtr (relative, null)
    write_u32(d, 16, 96u);            // Fields relative offset -> offset 112 (empty field descriptor)
    write_u32(d, 20, 0u);             // NumFields / NumPayloadCases
    write_u32(d, 24, 0u);             // FieldOffsetVectorOffset
    write_u32(d, 28, 0u);             // Extra inhabitants / flags

    const size_t name_off = 56u;
    const size_t name_cap = sizeof(entry.descriptor) - name_off - 1u;
    const size_t name_len = (sym.size() < name_cap) ? sym.size() : name_cap;
    std::memcpy(d + name_off, sym.data(), name_len);
    d[name_off + name_len] = 0u;

    // 空 FieldDescriptor（offset 112 起）
    write_u32(d, 112u, 44u); // MangledTypeName relative (unused)
    write_u32(d, 116u, 0u);  // Superclass relative (null)
    write_u32(d, 120u, 0u);  // Kind
    write_u32(d, 124u, 0u);  // FieldRecordSize
    write_u32(d, 128u, 0u);  // NumFields
}

// ---- Swift ABI 值见证表桩：metadata[-1] 指向该表，slot 0x38=storeEnumTagSinglePayload ----
void* sfc_vwt_copy_stub(void* dest, void*, const void*) { return dest; }
void  sfc_vwt_destroy_stub(void*, const void*) {}
uint32_t sfc_vwt_get_tag_stub(const void*, uint32_t, const void*) { return 0u; }
void  sfc_vwt_store_tag_stub(void*, uint32_t, uint32_t, const void*) {}

// 返回 metadata 地址点（Swift ABI：metadata[-1] = VWT 指针）
uint8_t* init_metadata_buffer(StructuralEntry& entry, const std::string& sym, size_t suffix_len) {
    const uint64_t kind = metadata_kind_from_symbol(sym, suffix_len);
    uint8_t* m = entry.metadata + 8u;
    // VWT 指针位于 metadata[-8]
    write_u64(entry.metadata, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry.vwt)));
    // metadata 地址点：kind, descriptor
    write_u64(m, 0, kind);
    write_u64(m, 8, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry.descriptor)));

    uint8_t* v = entry.vwt;
    std::memset(v, 0, sizeof(entry.vwt));
    write_u64(v, 0x00u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_copy_stub)));
    write_u64(v, 0x08u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_destroy_stub)));
    write_u64(v, 0x10u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_copy_stub)));
    write_u64(v, 0x18u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_copy_stub)));
    write_u64(v, 0x20u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_copy_stub)));
    write_u64(v, 0x28u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_copy_stub)));
    write_u64(v, 0x30u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_get_tag_stub)));
    write_u64(v, 0x38u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_store_tag_stub)));
    const uint64_t sz = (kind == 0u) ? 8ull : 16ull;
    write_u64(v, 0x40u, sz);
    write_u64(v, 0x48u, sz);
    write_u32(v, 0x50u, 7u);
    write_u32(v, 0x54u, 0u);
    return m;
}

void* resolve_structural(const std::string& sym) {
    const size_t n = sym.size();
    if (n < 2u) return nullptr;

    enum class Kind : uint8_t { None, Ma, Mf, Mm, Mn, Wv, Wp, Mc, Nominal };
    Kind kind = Kind::None;
    size_t suffix_len = 0u;
    if (ends_with(sym, "Ma")) { kind = Kind::Ma; suffix_len = 2u; }
    else if (ends_with(sym, "Mf")) { kind = Kind::Mf; suffix_len = 2u; }
    else if (ends_with(sym, "Mm")) { kind = Kind::Mm; suffix_len = 2u; }
    else if (ends_with(sym, "Mn")) { kind = Kind::Mn; suffix_len = 2u; }
    else if (ends_with(sym, "WV")) { kind = Kind::Wv; suffix_len = 2u; }
    else if (ends_with(sym, "WP")) { kind = Kind::Wp; suffix_len = 2u; }
    else if (ends_with(sym, "Mc")) { kind = Kind::Mc; suffix_len = 2u; }
    else if (sym[n - 1u] == 'N') { kind = Kind::Nominal; suffix_len = 1u; }
    if (kind == Kind::None) return nullptr;

    std::lock_guard<std::mutex> lk(g_struct_mu);
    StructuralEntry* entry = get_or_create_entry_locked(sym);
    switch (kind) {
        case Kind::Ma: {
            uint8_t* meta = init_metadata_buffer(*entry, sym, suffix_len);
            g_metadata_ptrs.insert(meta);
            auto it = g_meta_slot_index.find(sym);
            size_t idx = 0u;
            if (it != g_meta_slot_index.end()) {
                idx = it->second;
            } else if (g_next_meta_slot < kMetaThunkSlotCount) {
                idx = g_next_meta_slot++;
                g_meta_slot_index[sym] = idx;
            } else {
                // 槽位耗尽：复用 0 号槽（仍然返回稳定可调用 thunk）
                idx = 0u;
            }
            g_meta_thunk_slots[idx].metadata = meta;
            return reinterpret_cast<void*>(g_meta_thunk_table[idx]);
        }
        case Kind::Mf:
        case Kind::Mm: {
            uint8_t* meta = init_metadata_buffer(*entry, sym, suffix_len);
            g_metadata_ptrs.insert(meta);
            return meta;
        }
        case Kind::Mn: {
            init_nominal_descriptor(*entry, sym, suffix_len);
            return entry->descriptor;
        }
        case Kind::Nominal: {
            init_nominal_descriptor(*entry, sym, suffix_len);
            uint8_t* meta = init_metadata_buffer(*entry, sym, suffix_len);
            g_metadata_ptrs.insert(meta);
            return entry->descriptor;
        }
        case Kind::Wv:
        case Kind::Wp: {
            // Value witness table / protocol witness table 稳定缓冲
            write_u64(entry->witness, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry->descriptor)));
            return entry->witness;
        }
        case Kind::Mc: {
            // Protocol conformance descriptor 稳定缓冲
            write_u32(entry->descriptor, 0, 0u);
            write_u32(entry->descriptor, 4, 0u);
            write_u32(entry->descriptor, 8, 0u);
            write_u32(entry->descriptor, 12, 0u);
            return entry->descriptor;
        }
        case Kind::None:
        default:
            return nullptr;
    }
}

} // namespace

// ===========================================================================
// 公开 API：Combine 发布/订阅引擎
// ===========================================================================
void register_swift_foundation_combine_classes() {
    ensure_foundation_runtime();
}

void* combine_passthrough_subject_create() {
    return allocate_subject(false, nullptr);
}

void* combine_current_value_subject_create(void* initial_value) {
    return allocate_subject(true, initial_value);
}

void* combine_current_value_get(void* subject) {
    auto subj = lookup_subject(subject);
    if (!subj) return nullptr;
    std::lock_guard<std::mutex> lk(subj->mu);
    return subj->is_current_value ? subj->current_value : nullptr;
}

void combine_subject_send(void* subject, void* value) {
    auto subj = lookup_subject(subject);
    if (!subj) return;

    struct Delivery {
        std::shared_ptr<SubscriberState> state;
        void* block;
    };
    std::vector<Delivery> deliveries;
    {
        std::lock_guard<std::mutex> lk(subj->mu);
        if (subj->is_current_value) subj->current_value = value;
        deliveries.reserve(subj->subs.size());
        for (const auto& s : subj->subs) {
            deliveries.push_back({s.state, s.block});
        }
    }
    for (const auto& d : deliveries) {
        if (!d.state || !d.state->active.load(std::memory_order_acquire)) continue;
        invoke_subscriber_block(d.block, value);
    }
}

void* combine_subject_sink(void* subject, void* receive_block) {
    auto subj = lookup_subject(subject);
    if (!subj || !receive_block) return nullptr;

    bool owns_copy = false;
    void* stored_block = copy_block_if_available(receive_block, owns_copy);
    if (!stored_block) return nullptr;

    auto state = std::make_shared<SubscriberState>();
    auto cancellable = std::make_shared<CombineCancellable>();
    cancellable->state = state;
    cancellable->subject = subj;

    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lk(subj->mu);
        id = subj->next_id++;
        CombineSubscriber entry;
        entry.id = id;
        entry.state = state;
        entry.block = stored_block;
        entry.owns_block = owns_copy;
        subj->subs.push_back(std::move(entry));
    }
    cancellable->sub_id = id;

    void* handle = cancellable.get();
    std::lock_guard<std::mutex> lk(g_registry_mu);
    g_cancellables[handle] = std::move(cancellable);
    return handle;
}

void combine_cancellable_cancel(void* cancellable) {
    if (!cancellable) return;

    std::shared_ptr<CombineCancellable> handle;
    {
        std::lock_guard<std::mutex> lk(g_registry_mu);
        auto it = g_cancellables.find(cancellable);
        if (it == g_cancellables.end()) return;
        handle = it->second;
    }
    if (!handle) return;
    if (handle->cancelled.exchange(true)) return;
    if (handle->state) handle->state->active.store(false, std::memory_order_release);

    auto subj = handle->subject.lock();
    if (subj) {
        void* block_to_release = nullptr;
        bool owns = false;
        {
            std::lock_guard<std::mutex> lk(subj->mu);
            for (auto it = subj->subs.begin(); it != subj->subs.end(); ++it) {
                if (it->id == handle->sub_id) {
                    block_to_release = it->block;
                    owns = it->owns_block;
                    subj->subs.erase(it);
                    break;
                }
            }
        }
        if (block_to_release && owns) release_block_copy(block_to_release);
    }
    handle->state.reset();
    handle->subject.reset();
}

int combine_subscriber_count(void* subject) {
    auto subj = lookup_subject(subject);
    if (!subj) return 0;
    std::lock_guard<std::mutex> lk(subj->mu);
    int count = 0;
    for (const auto& s : subj->subs) {
        if (!s.state || s.state->active.load(std::memory_order_acquire)) ++count;
    }
    return count;
}

void combine_reset() {
    std::unordered_map<const void*, std::shared_ptr<CombineSubject>> subjects;
    std::unordered_map<const void*, std::shared_ptr<CombineCancellable>> cancellables;
    {
        std::lock_guard<std::mutex> lk(g_registry_mu);
        subjects.swap(g_subjects);
        cancellables.swap(g_cancellables);
    }

    for (auto& kv : cancellables) {
        auto& c = *kv.second;
        c.cancelled.store(true, std::memory_order_release);
        if (c.state) c.state->active.store(false, std::memory_order_release);
    }

    struct BlockRef {
        void* block;
        bool owns;
    };
    std::vector<BlockRef> blocks;
    for (auto& kv : subjects) {
        auto& s = *kv.second;
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto& sub : s.subs) {
            if (sub.state) sub.state->active.store(false, std::memory_order_release);
            if (sub.block && sub.owns_block) blocks.push_back({sub.block, true});
        }
        s.subs.clear();
    }
    for (auto& b : blocks) {
        if (b.owns) release_block_copy(b.block);
    }
}

// ===========================================================================
// 公开 API：Swift Foundation 覆盖层桥接
// ===========================================================================
void* swift_foundation_url_create(const char* utf8) {
    ensure_foundation_runtime();
    void* ns_str = make_nsstring_cstr(utf8 ? utf8 : "");
    if (!ns_str) return nullptr;
    void* url = foundation_url_from_string(ns_str);
    if (url) track_nsurl(url);
    return url;
}

void* swift_foundation_data_create(const void* bytes, size_t len) {
    ensure_foundation_runtime();
    void* data = make_nsdata_bytes(bytes, len);
    if (data) track_nsdata(data);
    return data;
}

void* swift_foundation_json_decode(const void* bytes, size_t len) {
    ensure_foundation_runtime();
    ObjcClass* cls = lookup_class_raw("NSJSONSerialization");
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "JSONObjectWithData:options:error:");
    if (!imp) return nullptr;
    void* data = swift_foundation_data_create(bytes, len);
    if (!data) return nullptr;
    void* err = nullptr;
    auto fn = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, void**)>(imp);
    return fn(cls, "JSONObjectWithData:options:error:", data, 0u, &err);
}

void* swift_foundation_json_encode(void* objc_object) {
    ensure_foundation_runtime();
    if (!objc_object) return nullptr;
    ObjcClass* cls = lookup_class_raw("NSJSONSerialization");
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "dataWithJSONObject:options:error:");
    if (!imp) return nullptr;
    void* err = nullptr;
    auto fn = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, void**)>(imp);
    void* data = fn(cls, "dataWithJSONObject:options:error:", objc_object, 0u, &err);
    if (data) track_nsdata(data);
    return data;
}

} // namespace bir

// ===========================================================================
// ABI 桥接辅助（裸汇编 trampoline 的尾调用目标；extern "C" 保持符号稳定）
// ===========================================================================
namespace bir {

extern "C" void bir_sfc_bridge_send(void* self20, void* a0, void* a1) {
    void* subject = pick_live_subject(self20, a0, a1);
    if (!subject) return;
    void* value = nullptr;
    if (subject == self20) value = a0;      // Swift 方法：x20=self, x0=value
    else if (subject == a0) value = a1;     // C 风格：(self, value)
    else value = a0;                        // (value, self) 兜底
    combine_subject_send(subject, value);
}

extern "C" void* bir_sfc_bridge_cv_init(void* self20, void* a0, void* a1) {
    (void)self20;
    void* initial = a0;
    if (is_known_metadata(a0) && a1 != nullptr) initial = a1;
    return combine_current_value_subject_create(initial);
}

extern "C" void* bir_sfc_bridge_cv_get(void* self20, void* a0, void* a1) {
    void* subject = pick_live_subject(self20, a0, a1);
    if (!subject) return nullptr;
    return combine_current_value_get(subject);
}

extern "C" void bir_sfc_bridge_cancel(void* self20, void* a0, void* a1) {
    void* handle = pick_live_cancellable(self20, a0, a1);
    if (handle) combine_cancellable_cancel(handle);
}

extern "C" uint64_t bir_sfc_bridge_data_count(void* self20, void* a0, void* a1) {
    const void* data = pick_known_direct(g_known_nsdata, self20, a0, a1);
    if (!data) return 0u;
    return nsdata_length(const_cast<void*>(data));
}

extern "C" uint64_t bir_sfc_bridge_data_empty(void* self20, void* a0, void* a1) {
    const void* data = pick_known_direct(g_known_nsdata, self20, a0, a1);
    if (!data) return 1u;
    return nsdata_length(const_cast<void*>(data)) == 0u ? 1u : 0u;
}

extern "C" SwiftValueBoxABI bir_sfc_bridge_data_init_empty(void* self20, void* a0, void* a1) {
    (void)self20;
    (void)a0;
    (void)a1;
    void* data = swift_foundation_data_create(nullptr, 0u);
    SwiftValueBoxABI out{data, 0u};
    return out;
}

extern "C" SwiftValueBoxABI bir_sfc_bridge_data_init_bytes(void* self20, void* a0, void* a1) {
    (void)self20;
    const size_t len = static_cast<size_t>(reinterpret_cast<uintptr_t>(a1));
    void* data = swift_foundation_data_create(a0, len);
    SwiftValueBoxABI out{data, 0u};
    return out;
}

extern "C" SwiftValueBoxABI bir_sfc_bridge_url_init_string(void* self20, void* a0, void* a1) {
    (void)self20;
    ensure_foundation_runtime();
    SwiftStringABI swift_str{static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0)), a1};
    void* ns_str = swift_string_to_nsstring(swift_str);
    void* url = ns_str ? foundation_url_from_string(ns_str) : nullptr;
    if (url) track_nsurl(url);
    SwiftValueBoxABI out{url, 0u};
    return out;
}

extern "C" SwiftStringABI bir_sfc_bridge_url_abs_string(void* self20, void* a0, void* a1) {
    const void* url = pick_known_with_deref(g_known_nsurl, self20, a0, a1);
    if (!url) {
        SwiftStringABI empty{0u, nullptr};
        return empty;
    }
    void* imp = bir_objc_lookup_imp(const_cast<void*>(url), "absoluteString");
    if (!imp) {
        SwiftStringABI empty{0u, nullptr};
        return empty;
    }
    auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
    void* ns_str = fn(const_cast<void*>(url), "absoluteString");
    return nsstring_to_swift_string(ns_str);
}

extern "C" uint64_t bir_sfc_bridge_date_now(void* self20, void* a0, void* a1) {
    (void)self20;
    (void)a0;
    (void)a1;
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const double unix_sec = static_cast<double>(ts.tv_sec) +
                            static_cast<double>(ts.tv_nsec) * 1e-9;
    return double_to_bits(unix_sec - kUnixToReferenceDateOffset);
}

extern "C" double bir_sfc_bridge_date_unix_get(void* self20, void* a0, void* a1) {
    (void)self20;
    (void)a1;
    const uint64_t bits = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0));
    return bits_to_double(bits) + kUnixToReferenceDateOffset;
}

extern "C" double bir_sfc_bridge_date_ref_get(void* self20, void* a0, void* a1) {
    (void)self20;
    (void)a1;
    const uint64_t bits = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0));
    return bits_to_double(bits);
}

extern "C" uint64_t bir_sfc_bridge_date_unix_init(uint64_t unix_bits) {
    const double unix_sec = bits_to_double(unix_bits);
    return double_to_bits(unix_sec - kUnixToReferenceDateOffset);
}

extern "C" SwiftUUIDABI bir_sfc_bridge_uuid_init(void* self20, void* a0, void* a1) {
    (void)self20;
    (void)a0;
    (void)a1;
    SwiftUUIDABI out{random_u64(), random_u64()};
    return out;
}

extern "C" SwiftStringABI bir_sfc_bridge_uuid_string(void* self20, void* a0, void* a1) {
    uint8_t raw[16];
    const void* src = nullptr;
    const uintptr_t p = reinterpret_cast<uintptr_t>(self20);
    if (self20 && p >= 0x1000u && (p & 7u) == 0u) src = self20;
    else if (a0) {
        const uintptr_t q = reinterpret_cast<uintptr_t>(a0);
        if (q >= 0x1000u && (q & 7u) == 0u) src = a0;
    }
    if (src) {
        std::memcpy(raw, src, sizeof(raw));
    } else {
        const uint64_t lo = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0));
        const uint64_t hi = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a1));
        std::memcpy(raw, &lo, 8u);
        std::memcpy(raw + 8, &hi, 8u);
    }
    char text[37];
    format_uuid(raw, text);
    void* ns_str = make_nsstring(std::string(text));
    return nsstring_to_swift_string(ns_str);
}

extern "C" void* bir_sfc_imp_passthrough_init(void* unused) {
    (void)unused;
    return combine_passthrough_subject_create();
}

extern "C" void* bir_sfc_imp_encoder_init(void* unused) {
    (void)unused;
    auto* h = new SwiftJSONCoderHandle();
    h->is_encoder = true;
    return h;
}

extern "C" void* bir_sfc_imp_decoder_init(void* unused) {
    (void)unused;
    auto* h = new SwiftJSONCoderHandle();
    h->is_encoder = false;
    return h;
}

extern "C" void* bir_sfc_imp_userdefaults_standard(void* unused) {
    (void)unused;
    ensure_foundation_runtime();
    return foundation_class_value("NSUserDefaults", "standardUserDefaults");
}

extern "C" void* bir_sfc_imp_notification_standard(void* unused) {
    (void)unused;
    ensure_foundation_runtime();
    return foundation_class_value("NSNotificationCenter", "defaultCenter");
}

extern "C" uint64_t bir_sfc_generic_stub() {
    return 0u;
}

// ---------------------------------------------------------------------------
// 裸汇编 trampoline：把 (x20, x0, x1) 规整为 (self20, arg0, arg1) 后尾调用桥接
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
#if defined(__APPLE__)
#define BIR_SFC_ASM_SYM(x) "_" #x
#else
#define BIR_SFC_ASM_SYM(x) #x
#endif

#define BIR_SFC_DEFINE_TRAMPOLINE(name, helper) \
    extern "C" __attribute__((naked)) void name() { \
        __asm__ volatile( \
            "mov x2, x1\n\t" \
            "mov x1, x0\n\t" \
            "mov x0, x20\n\t" \
            "b " BIR_SFC_ASM_SYM(helper) "\n\t"); \
    }

BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_send, bir_sfc_bridge_send)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_cv_init, bir_sfc_bridge_cv_init)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_cv_get, bir_sfc_bridge_cv_get)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_cancel, bir_sfc_bridge_cancel)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_data_count, bir_sfc_bridge_data_count)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_data_empty, bir_sfc_bridge_data_empty)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_data_init_empty, bir_sfc_bridge_data_init_empty)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_data_init_bytes, bir_sfc_bridge_data_init_bytes)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_url_init_string, bir_sfc_bridge_url_init_string)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_url_abs_string, bir_sfc_bridge_url_abs_string)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_date_now, bir_sfc_bridge_date_now)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_date_unix_get, bir_sfc_bridge_date_unix_get)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_date_ref_get, bir_sfc_bridge_date_ref_get)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_uuid_init, bir_sfc_bridge_uuid_init)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_uuid_string, bir_sfc_bridge_uuid_string)

extern "C" __attribute__((naked)) void bir_sfc_imp_date_unix_init() {
    __asm__ volatile(
        "fmov x0, d0\n\t"
        "b " BIR_SFC_ASM_SYM(bir_sfc_bridge_date_unix_init) "\n\t");
}

#undef BIR_SFC_DEFINE_TRAMPOLINE
#undef BIR_SFC_ASM_SYM
#else
// 非 ARM64 主机（本地单测/交叉编译兜底）：C 风格包装
extern "C" void bir_sfc_imp_send(void* self, void* value) {
    bir_sfc_bridge_send(nullptr, self, value);
}
extern "C" void* bir_sfc_imp_cv_init(void* initial) {
    return bir_sfc_bridge_cv_init(nullptr, initial, nullptr);
}
extern "C" void* bir_sfc_imp_cv_get(void* self) {
    return bir_sfc_bridge_cv_get(nullptr, self, nullptr);
}
extern "C" void bir_sfc_imp_cancel(void* handle) {
    bir_sfc_bridge_cancel(nullptr, handle, nullptr);
}
extern "C" uint64_t bir_sfc_imp_data_count(void* self) {
    return bir_sfc_bridge_data_count(nullptr, self, nullptr);
}
extern "C" uint64_t bir_sfc_imp_data_empty(void* self) {
    return bir_sfc_bridge_data_empty(nullptr, self, nullptr);
}
extern "C" SwiftValueBoxABI bir_sfc_imp_data_init_empty() {
    return bir_sfc_bridge_data_init_empty(nullptr, nullptr, nullptr);
}
extern "C" SwiftValueBoxABI bir_sfc_imp_data_init_bytes(const void* bytes, size_t len) {
    return bir_sfc_bridge_data_init_bytes(nullptr, const_cast<void*>(bytes),
                                          reinterpret_cast<void*>(len));
}
extern "C" SwiftValueBoxABI bir_sfc_imp_url_init_string(SwiftStringABI s) {
    return bir_sfc_bridge_url_init_string(nullptr,
                                          reinterpret_cast<void*>(s.count_and_flags),
                                          s.object);
}
extern "C" SwiftStringABI bir_sfc_imp_url_abs_string(void* url) {
    return bir_sfc_bridge_url_abs_string(nullptr, url, nullptr);
}
extern "C" uint64_t bir_sfc_imp_date_now() {
    return bir_sfc_bridge_date_now(nullptr, nullptr, nullptr);
}
extern "C" double bir_sfc_imp_date_unix_get(uint64_t bits) {
    return bir_sfc_bridge_date_unix_get(nullptr, reinterpret_cast<void*>(bits), nullptr);
}
extern "C" double bir_sfc_imp_date_ref_get(uint64_t bits) {
    return bir_sfc_bridge_date_ref_get(nullptr, reinterpret_cast<void*>(bits), nullptr);
}
extern "C" uint64_t bir_sfc_imp_date_unix_init(double unix_sec) {
    return bir_sfc_bridge_date_unix_init(double_to_bits(unix_sec));
}
extern "C" SwiftUUIDABI bir_sfc_imp_uuid_init() {
    return bir_sfc_bridge_uuid_init(nullptr, nullptr, nullptr);
}
extern "C" SwiftStringABI bir_sfc_imp_uuid_string(void* src) {
    return bir_sfc_bridge_uuid_string(nullptr, src, nullptr);
}
#endif

} // namespace bir

// ===========================================================================
// 符号解析器：$s7Combine... / $s10Foundation...
// ===========================================================================
namespace {

using namespace bir;

bool is_combine_init_suffix(const std::string& s) {
    return ends_with(s, "cfC") || ends_with(s, "cfc");
}

void* resolve_combine_symbol(const std::string& s) {
    if (contains(s.c_str(), "PassthroughSubjectC")) {
        if (contains(s.c_str(), "4send")) return reinterpret_cast<void*>(bir_sfc_imp_send);
        if (is_combine_init_suffix(s)) return reinterpret_cast<void*>(bir_sfc_imp_passthrough_init);
    }
    if (contains(s.c_str(), "CurrentValueSubjectC")) {
        if (contains(s.c_str(), "4send")) return reinterpret_cast<void*>(bir_sfc_imp_send);
        if (contains(s.c_str(), "5value")) {
            if (ends_with(s, "vg")) return reinterpret_cast<void*>(bir_sfc_imp_cv_get);
            if (ends_with(s, "vs")) return reinterpret_cast<void*>(bir_sfc_imp_send);
        }
        if (is_combine_init_suffix(s)) return reinterpret_cast<void*>(bir_sfc_imp_cv_init);
    }
    if (contains(s.c_str(), "AnyCancellableC")) {
        if (contains(s.c_str(), "6cancel")) return reinterpret_cast<void*>(bir_sfc_imp_cancel);
    }
    return nullptr;
}

void* resolve_foundation_concrete(const std::string& s) {
    // ---- URL ----
    if (contains(s.c_str(), "10Foundation3URLV")) {
        if (ends_with(s, "14absoluteStringSSvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_abs_string);
        }
        if (contains(s.c_str(), "3URLV6string") && is_combine_init_suffix(s)) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_init_string);
        }
    }

    // ---- Data ----
    if (contains(s.c_str(), "10Foundation4DataV")) {
        if (ends_with(s, "4DataV5countSivg")) return reinterpret_cast<void*>(bir_sfc_imp_data_count);
        if (ends_with(s, "4DataV7isEmptySbvg")) return reinterpret_cast<void*>(bir_sfc_imp_data_empty);
        if (ends_with(s, "4DataVACycfC") || ends_with(s, "4DataVACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_data_init_empty);
        }
        if (contains(s.c_str(), "4DataV5bytes") && contains(s.c_str(), "5count") &&
            is_combine_init_suffix(s)) {
            return reinterpret_cast<void*>(bir_sfc_imp_data_init_bytes);
        }
    }

    // ---- Date ----
    if (contains(s.c_str(), "10Foundation4DateV")) {
        if (ends_with(s, "4DateVACycfC") || ends_with(s, "4DateVACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_date_now);
        }
        if (contains(s.c_str(), "timeIntervalSince1970") && ends_with(s, "Sdvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_date_unix_get);
        }
        if (contains(s.c_str(), "timeIntervalSinceReference") && ends_with(s, "Sdvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_date_ref_get);
        }
        if (contains(s.c_str(), "timeIntervalSince1970") && is_combine_init_suffix(s)) {
            return reinterpret_cast<void*>(bir_sfc_imp_date_unix_init);
        }
    }

    // ---- UUID ----
    if (contains(s.c_str(), "10Foundation4UUIDV")) {
        if (ends_with(s, "4UUIDVACycfC") || ends_with(s, "4UUIDVACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_uuid_init);
        }
        if (ends_with(s, "4UUIDV10uuidStringSSvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_uuid_string);
        }
    }

    // ---- JSONEncoder / JSONDecoder ----
    if (contains(s.c_str(), "JSONEncoder")) {
        if (ends_with(s, "CACycfC") || ends_with(s, "CACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_encoder_init);
        }
    }
    if (contains(s.c_str(), "JSONDecoder")) {
        if (ends_with(s, "CACycfC") || ends_with(s, "CACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_decoder_init);
        }
    }

    // ---- UserDefaults ----
    if (contains(s.c_str(), "UserDefaults")) {
        if (ends_with(s, "8standardACvgZ") || ends_with(s, "8standardACyFZ") ||
            ends_with(s, "CACycfC") || ends_with(s, "CACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_userdefaults_standard);
        }
    }

    // ---- NotificationCenter ----
    if (contains(s.c_str(), "NotificationCenter")) {
        if (ends_with(s, "7defaultACvgZ") || ends_with(s, "7defaultACyFZ") ||
            ends_with(s, "CACycfC") || ends_with(s, "CACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_notification_standard);
        }
    }

    return nullptr;
}

bool is_listed_foundation_overlay(const std::string& s) {
    return contains(s.c_str(), "4DataV") ||
           contains(s.c_str(), "3URLV") ||
           contains(s.c_str(), "4DateV") ||
           contains(s.c_str(), "4UUIDV") ||
           contains(s.c_str(), "JSONEncoder") ||
           contains(s.c_str(), "JSONDecoder") ||
           contains(s.c_str(), "UserDefaults") ||
           contains(s.c_str(), "NotificationCenter");
}

} // namespace

extern "C" void* bir_resolve_swift_foundation_combine_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = sym;
    if (s[0] == '_') ++s;

    const bool is_combine = std::strncmp(s, "$s7Combine", 10u) == 0;
    const bool is_foundation = std::strncmp(s, "$s10Foundation", 14u) == 0;
    if (!is_combine && !is_foundation) return nullptr;

    const std::string name(s);

    if (is_combine) {
        if (void* p = resolve_combine_symbol(name)) return p;
        if (void* p = bir::resolve_structural(name)) return p;
        return nullptr;
    }

    if (void* p = resolve_foundation_concrete(name)) return p;
    if (void* p = bir::resolve_structural(name)) return p;
    if (is_listed_foundation_overlay(name)) {
        return reinterpret_cast<void*>(bir_sfc_generic_stub);
    }
    return nullptr;
}
