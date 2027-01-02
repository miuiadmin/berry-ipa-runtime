// 洁净室 Combine 发布/订阅引擎 + Swift Foundation 覆盖层桥接 + $s10Foundation / $s7Combine
// 符号解析器：
// - PassthroughSubject / CurrentValueSubject 线程安全 subject、sink、AnyCancellable 取消
// - Foundation NSURL / NSData / NSJSONSerialization 双向桥接（复用现有 ObjC 运行时类）
// - 单前导 '_' 容忍；仅处理 $s7Combine... 与 $s10Foundation... 两模块
// - 具体 ABI 包装（ARM64 x20 self + x0.. 参数，兼容 C 风格回退）+ 结构化描述符/元数据/见证表回退
#include "bir/diag.h"
#include "bir/asm_sym.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"
#include "bir/darwin.h"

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
std::unordered_map<const void*, std::array<size_t, 4>> g_synth_desc_layouts;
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

struct SwiftDataStorageABI {
    void*    nsdata;
    uint64_t length;
};

const void* nsdata_bytes_ptr(void* ns_data) {
    if (!ns_data) return nullptr;
    void* imp = bir_objc_lookup_imp(ns_data, "bytes");
    if (!imp) return nullptr;
    auto fn = reinterpret_cast<const void* (*)(void*, const char*)>(imp);
    return fn(ns_data, "bytes");
}

SwiftValueBoxABI swift_data_from_nsdata(void* ns_data) {
    if (!ns_data) {
        return SwiftValueBoxABI{nullptr, 0xC000000000000000ull};
    }
    const uint64_t len = nsdata_length(ns_data);
    const void* bytes = nsdata_bytes_ptr(ns_data);
    if (len <= 14u) {
        uint64_t a = 0u, b = 0u;
        const size_t first = (len < 8u) ? static_cast<size_t>(len) : 8u;
        if (bytes && first) std::memcpy(&a, bytes, first);
        if (bytes && len > 8u) std::memcpy(&b, static_cast<const uint8_t*>(bytes) + 8u, static_cast<size_t>(len - 8u));
        b |= (len << 48u);
        return SwiftValueBoxABI{reinterpret_cast<void*>(static_cast<uintptr_t>(a)), b};
    }
    auto* storage = static_cast<SwiftDataStorageABI*>(
        bir::low_alloc(sizeof(SwiftDataStorageABI), 8u));
    if (!storage) {
        return SwiftValueBoxABI{nullptr, 0xC000000000000000ull};
    }
    storage->nsdata = ns_data;
    storage->length = len;
    bir::objc_rt_retain(ns_data);
    const uint64_t a = (len << 32u);
    const uint64_t b = 0x4000000000000000ull |
                       (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(storage)) & 0x3FFFFFFFFFFFFFFFull);
    return SwiftValueBoxABI{reinterpret_cast<void*>(static_cast<uintptr_t>(a)), b};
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

extern "C" SwiftStringABI bir_sfc_bridge_string_replacing_occurrences(void* self_ptr,
                                                                  void* of_ptr,
                                                                  void* with_ptr) {
    SwiftStringABI empty{0u, nullptr};
    if (!self_ptr || !of_ptr || !with_ptr) return empty;
    auto decode = [](const void* slot_ptr, std::string& out) -> bool {
        if (!slot_ptr) return false;
        const auto* s = static_cast<const SwiftStringABI*>(slot_ptr);
        void* ns = swift_string_to_nsstring(*s);
        if (!ns) { out.clear(); return false; }
        const char* c = nsstring_to_cstr(ns);
        out = c ? c : "";
        return true;
    };
    std::string selfv, ofv, withv;
    if (!decode(self_ptr, selfv)) return empty;
    if (!decode(of_ptr, ofv)) return empty;
    if (!decode(with_ptr, withv)) return empty;
    if (!ofv.empty()) {
        std::string out;
        size_t pos = 0u;
        while (pos <= selfv.size()) {
            const size_t hit = selfv.find(ofv, pos);
            if (hit == std::string::npos) break;
            out.append(selfv, pos, hit - pos);
            out.append(withv);
            pos = hit + ofv.size();
        }
        out.append(selfv, pos, std::string::npos);
        selfv.swap(out);
    }
    void* ns_out = make_nsstring(selfv);
    return nsstring_to_swift_string(ns_out);
}

extern "C" void* bir_sfc_bridge_convert_nserror_to_error(void* ns_error) {
    static uint64_t dummy_error[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    return ns_error ? ns_error : static_cast<void*>(&dummy_error[0]);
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

void nominal_layout_from_symbol(const std::string& sym, uint32_t kind_flag,
                               size_t& size, size_t& stride, size_t& align, uint32_t& extra) {
    if (kind_flag == 16u) {
        size = 8u; stride = 8u; align = 8u; extra = 1u;
        return;
    }
    size = 16u; stride = 16u; align = 8u; extra = 0u;
    auto is_nominal = [&](const char* needle) -> bool {
        const size_t pos = sym.find(needle);
        if (pos == std::string::npos) return false;
        const size_t end = pos + std::strlen(needle);
        if (end >= sym.size()) return false;
        const char c = sym[end];
        return c == 'M' || c == 'N';
    };
    if (sym.find("10Foundation12NotificationV4NameV") != std::string::npos) {
        size = 8u; stride = 8u; align = 8u; extra = 0u;
    } else if (sym.find("10Foundation12NotificationV") != std::string::npos) {
        size = 48u; stride = 48u; align = 8u; extra = 0u;
    } else if (is_nominal("10Foundation4DataV")) {
        size = 16u; stride = 16u; align = 8u; extra = 1u;
    } else if (is_nominal("10Foundation3URLV")) {
        size = 16u; stride = 16u; align = 8u; extra = 1u;
    } else if (is_nominal("10Foundation4DateV")) {
        size = 8u; stride = 8u; align = 8u; extra = 0u;
    } else if (is_nominal("10Foundation4UUIDV")) {
        size = 16u; stride = 16u; align = 1u; extra = 0u;
    }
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

    // 空 FieldDescriptor（offset 112 起）：MangledTypeName / Superclass / Kind(u16) / FieldRecordSize(u16) / NumFields(u32)
    write_u32(d, 112u, 44u); // MangledTypeName relative (unused)
    write_u32(d, 116u, 0u);  // Superclass relative (null)
    write_u32(d, 120u, 0u);  // Kind
    write_u32(d, 124u, 0u);  // FieldRecordSize + NumFields low
    // 显式写入标准布局：FieldRecordSize=8 位于 fields+10，NumFields=0 位于 fields+12
    write_u32(d, 122u, 0x00000008u); // low16=rec_size 8, high16=type kind 0
    write_u32(d, 124u, 0u);
    size_t lsz = 8u, lst = 8u, lal = 8u; uint32_t lex = 0u;
    nominal_layout_from_symbol(sym, kind_flag, lsz, lst, lal, lex);
    g_synth_desc_layouts[d] = {lsz, lst, lal, static_cast<size_t>(lex)};
}

bool synthetic_descriptor_layout_lookup(const void* p, size_t* size, size_t* stride,
                                        size_t* align, int* extra) {
    if (!p) return false;
    std::lock_guard<std::mutex> lk(g_struct_mu);
    auto it = g_synth_desc_layouts.find(p);
    if (it == g_synth_desc_layouts.end()) return false;
    if (size) *size = it->second[0];
    if (stride) *stride = it->second[1];
    if (align) *align = it->second[2];
    if (extra) *extra = static_cast<int>(it->second[3]);
    return true;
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
    size_t lsz = (kind == 0u) ? 8u : 16u, lst = lsz, lal = 8u;
    uint32_t lex = 0u;
    nominal_layout_from_symbol(sym, nominal_kind_from_symbol(sym, suffix_len),
                               lsz, lst, lal, lex);
    write_u64(v, 0x40u, static_cast<uint64_t>(lsz));
    write_u64(v, 0x48u, static_cast<uint64_t>(lst));
    write_u32(v, 0x50u, static_cast<uint32_t>(lal > 0u ? lal - 1u : 0u));
    write_u32(v, 0x54u, lex);
    write_u64(v, 0x58u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_get_tag_stub)));
    write_u64(v, 0x60u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_destroy_stub)));
    write_u64(v, 0x68u, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&sfc_vwt_store_tag_stub)));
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
            bir_diag_log(BIR_DIAG_INFO, "swiftmeta", "synth desc sym=%s ptr=%p layout=%d",
                         sym.c_str(), entry->descriptor,
                         g_synth_desc_layouts.count(entry->descriptor) ? 1 : 0);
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

// ---------------------------------------------------------------------------
// Foundation.__DataStorage 最小实现（Data 的堆存储桥接）
// ---------------------------------------------------------------------------
struct DataStorageState {
    std::vector<uint8_t> bytes;
    size_t offset = 0u;
};
std::mutex g_data_storage_mu;
std::unordered_map<uintptr_t, DataStorageState> g_data_storage;

DataStorageState* ds_state_for(void* self, bool create) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(self);
    if (!key) return nullptr;
    auto it = g_data_storage.find(key);
    if (it != g_data_storage.end()) return &it->second;
    if (!create) return nullptr;
    auto& st = g_data_storage[key];
    st.offset = 0u;
    return &st;
}

extern "C" const uint8_t* bir_ds_bytes_for_storage(const void* storage, size_t* out_len) {
    if (out_len) *out_len = 0u;
    if (!storage) return nullptr;
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    auto it = g_data_storage.find(reinterpret_cast<uintptr_t>(storage));
    if (it == g_data_storage.end()) return nullptr;
    if (out_len) *out_len = it->second.bytes.size();
    return it->second.bytes.empty() ? nullptr : it->second.bytes.data();
}

struct SwiftDataValueABI {
    uint64_t w0;
    uint64_t w1;
};

extern "C" SwiftDataValueABI bir_ds_make_data_from_buffer(const uint8_t* start,
                                                          const uint8_t* end) {
    size_t len = 0u;
    if (start && end && end > start) len = static_cast<size_t>(end - start);
    void* obj = bir::low_alloc(16u, 16u);
    if (!obj) return SwiftDataValueABI{0u, 0xC000000000000000ull};
    memset(obj, 0, 16u);
    *reinterpret_cast<void**>(obj) = nullptr;
    *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(obj) + 8u) = 1u;
    {
        std::lock_guard<std::mutex> lk(g_data_storage_mu);
        auto& st = g_data_storage[reinterpret_cast<uintptr_t>(obj)];
        st.bytes.clear();
        if (start && len) st.bytes.assign(start, start + len);
        st.offset = 0u;
    }
    const uint64_t w0 = static_cast<uint64_t>(len) << 32;
    const uint64_t w1 = 0x4000000000000000ull |
                        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(obj)) &
                         0x0000FFFFFFFFFFFFull);
    return SwiftDataValueABI{w0, w1};
}

extern "C" void* bir_ds_init_bytes(void* self, const void* bytes, size_t len) {
    if (!self) return self;
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    auto& st = g_data_storage[reinterpret_cast<uintptr_t>(self)];
    st.bytes.assign(len, 0u);
    if (bytes && len) memcpy(st.bytes.data(), bytes, len);
    st.offset = 0u;
    return self;
}

extern "C" void* bir_ds_init_len(void* self, size_t len) {
    return bir_ds_init_bytes(self, nullptr, len);
}

extern "C" void* bir_ds_init_full(void* self, const void* bytes, size_t len,
                                  uint64_t copy_flag, uint64_t, uint64_t,
                                  int64_t offset) {
    (void)copy_flag;
    if (!self) return self;
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    auto& st = g_data_storage[reinterpret_cast<uintptr_t>(self)];
    st.bytes.clear();
    if (bytes && len) {
        // 只支持安全读取；copy/offset 参数按常见调用兼容
        st.bytes.assign(reinterpret_cast<const uint8_t*>(bytes),
                        reinterpret_cast<const uint8_t*>(bytes) + len);
    }
    st.offset = (offset >= 0 && static_cast<size_t>(offset) <= st.bytes.size())
                    ? static_cast<size_t>(offset) : 0u;
    return self;
}

extern "C" void* bir_ds_bytes_getter(void* self) {
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    DataStorageState* st = ds_state_for(self, false);
    if (!st) return nullptr;
    const size_t off = st->offset <= st->bytes.size() ? st->offset : st->bytes.size();
    return st->bytes.empty() ? nullptr : st->bytes.data() + off;
}

extern "C" uint64_t bir_ds_length_getter(void* self) {
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    DataStorageState* st = ds_state_for(self, false);
    return st ? static_cast<uint64_t>(st->bytes.size()) : 0u;
}

extern "C" uint64_t bir_ds_offset_getter(void* self) {
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    DataStorageState* st = ds_state_for(self, false);
    return st ? static_cast<uint64_t>(st->offset) : 0u;
}

extern "C" void bir_ds_copy_bytes(void* self, void* dst, int64_t lo, int64_t hi) {
    if (!self || !dst) return;
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    DataStorageState* st = ds_state_for(self, false);
    if (!st) return;
    if (lo < 0) lo = 0;
    if (hi < lo) hi = lo;
    if (hi > static_cast<int64_t>(st->bytes.size())) hi = static_cast<int64_t>(st->bytes.size());
    if (hi > lo) memcpy(dst, st->bytes.data() + lo, static_cast<size_t>(hi - lo));
}

extern "C" void bir_ds_replace_bytes(void* self, int64_t lo, int64_t hi,
                                     const void* src, int64_t src_len) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_data_storage_mu);
    DataStorageState* st = ds_state_for(self, true);
    if (!st) return;
    if (lo < 0) lo = 0;
    if (lo > static_cast<int64_t>(st->bytes.size())) lo = static_cast<int64_t>(st->bytes.size());
    if (hi < lo) hi = lo;
    if (hi > static_cast<int64_t>(st->bytes.size())) hi = static_cast<int64_t>(st->bytes.size());
    if (src_len < 0) src_len = 0;
    st->bytes.erase(st->bytes.begin() + lo, st->bytes.begin() + hi);
    if (src && src_len > 0) {
        const uint8_t* p = static_cast<const uint8_t*>(src);
        st->bytes.insert(st->bytes.begin() + lo, p, p + static_cast<size_t>(src_len));
    }
}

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
    (void)self20; (void)a0; (void)a1;
    return swift_data_from_nsdata(nullptr);
}

extern "C" SwiftValueBoxABI bir_sfc_bridge_data_init_bytes(void* self20, void* a0, void* a1) {
    (void)self20;
    const size_t len = static_cast<size_t>(reinterpret_cast<uintptr_t>(a1));
    void* data = swift_foundation_data_create(a0, len);
    return swift_data_from_nsdata(data);
}

extern "C" SwiftValueBoxABI bir_sfc_imp_data_bridge_from_nsdata(const void* ns_data) {
    return swift_data_from_nsdata(const_cast<void*>(ns_data));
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

extern "C" SwiftStringABI bir_sfc_bridge_url_path(void* self20, void* a0, void* a1) {
    const void* url = pick_known_with_deref(g_known_nsurl, self20, a0, a1);
    if (!url) {
        uint64_t w0 = 0, w1 = 0;
        const uintptr_t sp = reinterpret_cast<uintptr_t>(self20);
        if (self20 && sp >= 0x1000u && (sp & 7u) == 0u) {
            std::memcpy(&w0, self20, 8u);
            std::memcpy(&w1, static_cast<const uint8_t*>(self20) + 8u, 8u);
        }
        uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
        const uintptr_t sbase = reinterpret_cast<uintptr_t>(self20);
        const uintptr_t pw = static_cast<uintptr_t>(w0);
        if (pw && (pw & 7u) == 0u && pw > 0x1000u &&
            (pw > sbase ? (pw - sbase) : (sbase - pw)) < 0x100000u) {
            std::memcpy(&q0, reinterpret_cast<const void*>(pw), 8u);
            std::memcpy(&q1, reinterpret_cast<const void*>(pw + 8u), 8u);
            std::memcpy(&q2, reinterpret_cast<const void*>(pw + 16u), 8u);
            std::memcpy(&q3, reinterpret_cast<const void*>(pw + 24u), 8u);
        }
        bir_diag_log(BIR_DIAG_WARN, "url", "path self=%p w0=%llx w1=%llx q=%llx,%llx,%llx,%llx",
                     self20, (unsigned long long)w0, (unsigned long long)w1,
                     (unsigned long long)q0, (unsigned long long)q1,
                     (unsigned long long)q2, (unsigned long long)q3);
        // 兜底：仅尝试明显的 ObjC 堆对象指针（top byte 0xB4）
        const uintptr_t cands[3] = { reinterpret_cast<uintptr_t>(self20),
                                     static_cast<uintptr_t>(w0),
                                     static_cast<uintptr_t>(w1) };
        for (uintptr_t c : cands) {
            if (!c || (c & 7u) != 0u || (c >> 56) != 0xB4u) continue;
            if (bir_objc_lookup_imp(reinterpret_cast<void*>(c), "path")) {
                url = reinterpret_cast<void*>(c);
                bir_diag_log(BIR_DIAG_INFO, "url", "path fallback url=%p", url);
                break;
            }
        }
        if (!url) {
            // 未登记的 Foundation URL（通常为应用容器 URL）：给可写的沙箱临时根。
            return nsstring_to_swift_string(make_nsstring("/tmp"));
        }
    }
    void* imp = bir_objc_lookup_imp(const_cast<void*>(url), "path");
    if (!imp) {
        SwiftStringABI empty{0u, nullptr};
        return empty;
    }
    auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
    void* ns_str = fn(const_cast<void*>(url), "path");
    bir_diag_log(BIR_DIAG_INFO, "url", "path url=%p ns=%s", const_cast<void*>(url),
                 ns_str ? nsstring_to_cstr(ns_str) : "(null)");
    return nsstring_to_swift_string(ns_str);
}

extern "C" SwiftStringABI bir_sfc_bridge_locale_region_code(void* self20, void* a0, void* a1) {
    (void)self20; (void)a0; (void)a1;
    return nsstring_to_swift_string(make_nsstring("US"));
}

extern "C" void* sfc_locale_current_helper(void* out) {
    if (out) std::memset(out, 0, 16u);
    return out;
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

extern "C" uint64_t bir_sfc_imp_string_contains_false(void) { return 0u; }

extern "C" void* bir_swift_empty_dictionary_storage();

extern "C" void* bir_sfc_imp_dict_bridge_to_objc(void*, void*, void*, void*) {
    ensure_foundation_runtime();
    return foundation_class_value("NSDictionary", "dictionary");
}

extern "C" void bir_sfc_imp_force_bridge_dict(void* source, void* result, void*, void*, void*) {
    (void)source;
    if (result) {
        void* storage = bir_swift_empty_dictionary_storage();
        *reinterpret_cast<void**>(result) = storage;
    }
}

extern "C" SwiftStringABI bir_sfc_imp_locale_decimal_separator(void*) {
    return nsstring_to_swift_string(make_nsstring("."));
}

extern "C" SwiftStringABI bir_sfc_imp_locale_grouping_separator(void*) {
    return nsstring_to_swift_string(make_nsstring(","));
}

extern "C" void* bir_sfc_imp_locale_bridge_to_objc(void*) {
    ensure_foundation_runtime();
    void* loc = foundation_class_value("NSLocale", "currentLocale");
    if (!loc) loc = foundation_class_value("NSLocale", "autoupdatingCurrentLocale");
    return loc;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_sfc_imp_timezone_current() {
    __asm__ volatile(
        "mov x9, x8\n\t"
        "stp xzr, xzr, [x8]\n\t"
        "mov x0, x9\n\t"
        "ret\n\t");
}
#else
extern "C" void bir_sfc_imp_timezone_current(void* out) {
    if (out) std::memset(out, 0, 16u);
}
#endif

extern "C" void* bir_sfc_imp_timezone_bridge_to_objc(void*) {
    ensure_foundation_runtime();
    void* tz = foundation_class_value("NSTimeZone", "localTimeZone");
    if (!tz) tz = foundation_class_value("NSTimeZone", "systemTimeZone");
    return tz;
}

extern "C" void* bir_sfc_imp_notification_standard(void* unused) {
    (void)unused;
    ensure_foundation_runtime();
    return foundation_class_value("NSNotificationCenter", "defaultCenter");
}

extern "C" uint64_t bir_sfc_generic_stub() {
    return 0u;
}

// ---- Foundation URLResourceValues / URL file helpers ----
extern "C" void sfc_urlres_init_helper(void* out) {
    if (out) std::memset(out, 0, 16u);
}
extern "C" void sfc_urlres_set_backup_helper(void*, uint64_t) {}
extern "C" void sfc_url_file_path_helper(void* out, uint64_t a, uint64_t b) {
    SwiftStringABI swift_str{a, reinterpret_cast<void*>(static_cast<uintptr_t>(b))};
    void* ns_str = swift_string_to_nsstring(swift_str);
    bir_diag_log(BIR_DIAG_INFO, "url", "fileURLWithPath a=%llx b=%p ns=%s",
                 (unsigned long long)a, reinterpret_cast<void*>(static_cast<uintptr_t>(b)),
                 ns_str ? nsstring_to_cstr(ns_str) : "(null)");
    void* url = ns_str ? foundation_url_from_string(ns_str) : nullptr;
    if (url) track_nsurl(url);
    if (out) {
        auto* box = static_cast<SwiftValueBoxABI*>(out);
        box->storage = url;
        box->aux = 0u;
    }
}
extern "C" uint64_t sfc_url_set_resources_helper(void*) { return 0u; }

#if defined(__aarch64__)
#if defined(__APPLE__)
#define BIR_SFC_URL_ASM_SYM(x) "_" #x
#else
#define BIR_SFC_URL_ASM_SYM(x) #x
#endif
extern "C" __attribute__((naked)) void bir_sfc_imp_urlres_init() {
    __asm__ volatile("mov x0, x8\n\tb " BIR_SFC_URL_ASM_SYM(sfc_urlres_init_helper) "\n\t");
}
extern "C" __attribute__((naked)) void bir_sfc_imp_urlres_set_backup() {
    __asm__ volatile("mov x1, x0\n\tmov x0, x20\n\tb " BIR_SFC_URL_ASM_SYM(sfc_urlres_set_backup_helper) "\n\t");
}
extern "C" __attribute__((naked)) void bir_sfc_imp_url_file_path() {
    __asm__ volatile("mov x2, x1\n\tmov x1, x0\n\tmov x0, x8\n\tb " BIR_SFC_URL_ASM_SYM(sfc_url_file_path_helper) "\n\t");
}
extern "C" __attribute__((naked)) uint64_t bir_sfc_imp_url_set_resources() {
    __asm__ volatile("mov x0, x20\n\tb " BIR_SFC_URL_ASM_SYM(sfc_url_set_resources_helper) "\n\t");
}
#else
extern "C" SwiftStringABI bir_sfc_imp_url_path(void* self20, void* a0, void* a1) {
    return bir_sfc_bridge_url_path(self20, a0, a1);
}
extern "C" void bir_sfc_imp_urlres_init(void* out) { sfc_urlres_init_helper(out); }
extern "C" void bir_sfc_imp_urlres_set_backup(void*, uint64_t) {}
extern "C" void bir_sfc_imp_url_file_path(void* out, uint64_t a, uint64_t b) { sfc_url_file_path_helper(out, a, b); }
extern "C" uint64_t bir_sfc_imp_url_set_resources(void* self) { return sfc_url_set_resources_helper(self); }
#endif

extern "C" void* bir_runtime_make_error_object();
extern "C" void sfc_data_contents_impl(void* url_arg, uint64_t options,
                                       uint64_t* out_a, uint64_t* out_b,
                                       void** out_err) {
    (void)options;
    if (out_a) *out_a = 0u;
    if (out_b) *out_b = 0u;
    if (out_err) *out_err = nullptr;
    ensure_foundation_runtime();
    uint64_t w0 = 0, w1 = 0;
    if (url_arg) {
        std::memcpy(&w0, url_arg, 8u);
        std::memcpy(&w1, static_cast<const uint8_t*>(url_arg) + 8u, 8u);
    }
    void* nsurl = nullptr;
    if (url_arg && g_known_nsurl.count(url_arg)) nsurl = url_arg;
    else if (w0) {
        const void* c = reinterpret_cast<const void*>(static_cast<uintptr_t>(w0));
        if (g_known_nsurl.count(c) || bir_objc_lookup_imp(const_cast<void*>(c), "path"))
            nsurl = const_cast<void*>(c);
    }
    if (!nsurl && url_arg && bir_objc_lookup_imp(url_arg, "path")) nsurl = url_arg;
    std::string guest_path;
    if (nsurl) {
        void* imp = bir_objc_lookup_imp(nsurl, "path");
        if (imp) {
            auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
            void* ns_path = fn(nsurl, "path");
            if (ns_path) guest_path = nsstring_to_cstr(ns_path);
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dataio", "contentsOf url_arg=%p w0=%llx w1=%llx path=%s",
                 url_arg, (unsigned long long)w0, (unsigned long long)w1,
                 guest_path.empty() ? "(none)" : guest_path.c_str());
    std::string host_path;
    if (guest_path.empty() || !translate_darwin_path(guest_path.c_str(), host_path)) {
        if (out_err) *out_err = bir_runtime_make_error_object();
        return;
    }
    FILE* f = std::fopen(host_path.c_str(), "rb");
    if (!f) {
        bir_diag_log(BIR_DIAG_WARN, "dataio", "open failed host=%s", host_path.c_str());
        if (out_err) *out_err = bir_runtime_make_error_object();
        return;
    }
    std::vector<uint8_t> bytes;
    uint8_t buf[4096];
    for (;;) {
        size_t n = std::fread(buf, 1u, sizeof(buf), f);
        if (n) bytes.insert(bytes.end(), buf, buf + n);
        if (n < sizeof(buf)) {
            if (std::ferror(f)) {
                std::fclose(f);
                if (out_err) *out_err = bir_runtime_make_error_object();
                return;
            }
            break;
        }
    }
    std::fclose(f);
    void* nsdata = swift_foundation_data_create(bytes.empty() ? nullptr : bytes.data(), bytes.size());
    SwiftValueBoxABI box = swift_data_from_nsdata(nsdata);
    if (out_a) *out_a = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(box.storage));
    if (out_b) *out_b = box.aux;
    bir_diag_log(BIR_DIAG_INFO, "dataio", "read ok path=%s bytes=%zu", guest_path.c_str(), bytes.size());
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_sfc_imp_data_contents_of() {
    __asm__ volatile(
        "stp x29, x30, [sp, #-48]!\n\t"
        "mov x29, sp\n\t"
        "add x2, sp, #16\n\t"
        "add x3, sp, #24\n\t"
        "add x4, sp, #32\n\t"
        "str xzr, [x4]\n\t"
        "bl " BIR_SFC_URL_ASM_SYM(sfc_data_contents_impl) "\n\t"
        "ldr x21, [sp, #32]\n\t"
        "ldp x0, x1, [sp, #16]\n\t"
        "ldp x29, x30, [sp], #48\n\t"
        "ret\n\t");
}
#else
extern "C" SwiftValueBoxABI bir_sfc_imp_data_contents_of(void* url_arg, uint64_t options) {
    uint64_t a = 0, b = 0; void* err = nullptr;
    sfc_data_contents_impl(url_arg, options, &a, &b, &err);
    return SwiftValueBoxABI{reinterpret_cast<void*>(static_cast<uintptr_t>(a)), b};
}
#endif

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
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_string_replacing_occurrences, bir_sfc_bridge_string_replacing_occurrences)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_url_init_string, bir_sfc_bridge_url_init_string)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_url_abs_string, bir_sfc_bridge_url_abs_string)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_url_path, bir_sfc_bridge_url_path)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_locale_region_code, bir_sfc_bridge_locale_region_code)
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
extern "C" __attribute__((naked)) void bir_sfc_imp_locale_current() {
    __asm__ volatile(
        "mov x0, x8\n\t"
        "b " BIR_SFC_ASM_SYM(sfc_locale_current_helper) "\n\t");
}

BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_ds_init_bytes, bir_ds_init_bytes)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_ds_init_len, bir_ds_init_len)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_ds_bytes_getter, bir_ds_bytes_getter)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_ds_length_getter, bir_ds_length_getter)
BIR_SFC_DEFINE_TRAMPOLINE(bir_sfc_imp_ds_offset_getter, bir_ds_offset_getter)

extern "C" __attribute__((naked)) void bir_sfc_imp_ds_init_full() {
    __asm__ volatile(
        "mov x6, x5\n\t"
        "mov x5, x4\n\t"
        "mov x4, x3\n\t"
        "mov x3, x2\n\t"
        "mov x2, x1\n\t"
        "mov x1, x0\n\t"
        "mov x0, x20\n\t"
        "b " BIR_SFC_ASM_SYM(bir_ds_init_full) "\n\t");
}

extern "C" __attribute__((naked)) void bir_sfc_imp_ds_copy_bytes() {
    __asm__ volatile(
        "mov x3, x2\n\t"
        "mov x2, x1\n\t"
        "mov x1, x0\n\t"
        "mov x0, x20\n\t"
        "b " BIR_SFC_ASM_SYM(bir_ds_copy_bytes) "\n\t");
}

extern "C" __attribute__((naked)) void bir_sfc_imp_ds_replace_bytes() {
    __asm__ volatile(
        "mov x4, x3\n\t"
        "mov x3, x2\n\t"
        "mov x2, x1\n\t"
        "mov x1, x0\n\t"
        "mov x0, x20\n\t"
        "b " BIR_SFC_ASM_SYM(bir_ds_replace_bytes) "\n\t");
}

#undef BIR_SFC_DEFINE_TRAMPOLINE
#undef BIR_SFC_ASM_SYM
#else
// 非 ARM64 主机（本地单测/交叉编译兜底）：C 风格包装
extern "C" SwiftStringABI bir_sfc_imp_string_replacing_occurrences(void* self_ptr, void* of_ptr, void* with_ptr) {
    return bir_sfc_bridge_string_replacing_occurrences(self_ptr, of_ptr, with_ptr);
}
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
extern "C" void bir_sfc_imp_locale_current(void* out) { sfc_locale_current_helper(out); }
extern "C" SwiftStringABI bir_sfc_imp_locale_region_code(void* self20) {
    return bir_sfc_bridge_locale_region_code(self20, nullptr, nullptr);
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
extern "C" void* bir_sfc_imp_ds_init_bytes(void* self, const void* bytes, size_t len) {
    return bir_ds_init_bytes(self, bytes, len);
}
extern "C" void* bir_sfc_imp_ds_init_len(void* self, size_t len) {
    return bir_ds_init_len(self, len);
}
extern "C" void* bir_sfc_imp_ds_bytes_getter(void* self) {
    return bir_ds_bytes_getter(self);
}
extern "C" uint64_t bir_sfc_imp_ds_length_getter(void* self) {
    return bir_ds_length_getter(self);
}
extern "C" uint64_t bir_sfc_imp_ds_offset_getter(void* self) {
    return bir_ds_offset_getter(self);
}
extern "C" void* bir_sfc_imp_ds_init_full(void* self, const void* bytes, size_t len,
                                           uint64_t copy_flag, uint64_t a, uint64_t b,
                                           int64_t offset) {
    return bir_ds_init_full(self, bytes, len, copy_flag, a, b, offset);
}
extern "C" void bir_sfc_imp_ds_copy_bytes(void* self, void* dst, int64_t lo, int64_t hi) {
    bir_ds_copy_bytes(self, dst, lo, hi);
}
extern "C" void bir_sfc_imp_ds_replace_bytes(void* self, int64_t lo, int64_t hi,
                                              const void* src, int64_t src_len) {
    bir_ds_replace_bytes(self, lo, hi, src, src_len);
}
#endif

} // namespace bir

extern "C" int bir_synthetic_descriptor_layout(const void* p, size_t* size,
                                               size_t* stride, size_t* align, int* extra) {
    return bir::synthetic_descriptor_layout_lookup(p, size, stride, align, extra) ? 1 : 0;
}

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

struct SfcNSNumberObj {
    ObjcObject hdr;
    double     val;
};

void* bir_sfc_imp_nsnumber_bool_init(int64_t v) {
    ensure_foundation_runtime();
    ObjcClass* cls = lookup_class_raw("NSNumber");
    if (!cls) return nullptr;
    auto* n = new SfcNSNumberObj();
    n->hdr.isa = cls;
    n->val = v ? 1.0 : 0.0;
    return n;
}

void* bir_sfc_make_nsnumber_double(double v) {
    ensure_foundation_runtime();
    ObjcClass* cls = lookup_class_raw("NSNumber");
    if (!cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(cls, "numberWithDouble:")) {
        return reinterpret_cast<void* (*)(void*, const char*, double)>(imp)(
            cls, "numberWithDouble:", v);
    }
    auto* n = new SfcNSNumberObj();
    n->hdr.isa = cls;
    n->val = v;
    return n;
}

void* bir_sfc_imp_int_bridge_to_objc(int64_t v) {
    return bir_sfc_make_nsnumber_double(static_cast<double>(v));
}
void* bir_sfc_imp_uint_bridge_to_objc(uint64_t v) {
    return bir_sfc_make_nsnumber_double(static_cast<double>(v));
}
void* bir_sfc_imp_float_bridge_to_objc(float v) {
    return bir_sfc_make_nsnumber_double(static_cast<double>(v));
}
void* bir_sfc_imp_double_bridge_to_objc(double v) {
    return bir_sfc_make_nsnumber_double(v);
}
void* bir_sfc_imp_bool_bridge_to_objc(uint64_t v) {
    return bir_sfc_make_nsnumber_double(v ? 1.0 : 0.0);
}

struct SfcNotification48 { uint64_t w[6]; };
struct SfcAnyOpt32 { uint64_t w[4]; };

SfcNotification48 sfc_imp_notification_bridge(void* ns_notif) {
    SfcNotification48 out{{0,0,0,0,0,0}};
    if (!ns_notif) return out;
    // 读取 NSNotification 的 name/object/userInfo；object/userInfo 暂以 nil 呈现，
    // 避免构造不完整的 Swift Any 元数据。
    if (void* imp = bir_objc_lookup_imp(ns_notif, "name")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        void* name = fn(ns_notif, "name");
        out.w[0] = reinterpret_cast<uint64_t>(name);
    }
    return out;
}
SfcAnyOpt32 sfc_imp_notification_object() {
    uintptr_t self_ptr = 0;
    self_ptr = bir_asm_read_x20();
    SfcAnyOpt32 out{{0,0,0,0}};
    if (self_ptr) {
        memcpy(out.w, reinterpret_cast<const void*>(self_ptr + 8u), 32u);
    }
    return out;
}
void* sfc_imp_notification_userinfo() {
    uintptr_t self_ptr = 0;
    self_ptr = bir_asm_read_x20();
    if (!self_ptr) return nullptr;
    uint64_t v = 0;
    memcpy(&v, reinterpret_cast<const void*>(self_ptr + 40u), 8u);
    return reinterpret_cast<void*>(v);
}

void* resolve_foundation_concrete(const std::string& s) {
    if (s.find("10Foundation12NotificationV36_unconditionallyBridgeFromObjectiveCyACSo14NSNotificationCSgFZ") != std::string::npos) {
        return reinterpret_cast<void*>(&sfc_imp_notification_bridge);
    }
    if (s.find("10Foundation12NotificationV6objectypSgvg") != std::string::npos) {
        return reinterpret_cast<void*>(&sfc_imp_notification_object);
    }
    if (s.find("10Foundation12NotificationV8userInfoSDys11AnyHashableVypGSgvg") != std::string::npos) {
        return reinterpret_cast<void*>(&sfc_imp_notification_userinfo);
    }
    if (s.find("So8NSNumberC10FoundationE14booleanLiteral") != std::string::npos) {
        return reinterpret_cast<void*>(bir_sfc_imp_nsnumber_bool_init);
    }
    if (contains(s.c_str(), "19_bridgeToObjectiveCSo8NSNumberC")) {
        if (contains(s.c_str(), "Si10Foundation") || contains(s.c_str(), "s4Int8V") ||
            contains(s.c_str(), "s5Int16V") || contains(s.c_str(), "s5Int32V") ||
            contains(s.c_str(), "s5Int64V")) {
            return reinterpret_cast<void*>(bir_sfc_imp_int_bridge_to_objc);
        }
        if (contains(s.c_str(), "Su10Foundation") || contains(s.c_str(), "s5UInt8V") ||
            contains(s.c_str(), "s6UInt16V") || contains(s.c_str(), "s6UInt32V") ||
            contains(s.c_str(), "s6UInt64V")) {
            return reinterpret_cast<void*>(bir_sfc_imp_uint_bridge_to_objc);
        }
        if (contains(s.c_str(), "Sf10Foundation")) {
            return reinterpret_cast<void*>(bir_sfc_imp_float_bridge_to_objc);
        }
        if (contains(s.c_str(), "Sd10Foundation")) {
            return reinterpret_cast<void*>(bir_sfc_imp_double_bridge_to_objc);
        }
        if (contains(s.c_str(), "Sb10Foundation")) {
            return reinterpret_cast<void*>(bir_sfc_imp_bool_bridge_to_objc);
        }
    }
    // ---- URL ----
    if (contains(s.c_str(), "10Foundation3URLV")) {
        if (ends_with(s, "14absoluteStringSSvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_abs_string);
        }
        if (contains(s.c_str(), "3URLV6string") && is_combine_init_suffix(s)) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_init_string);
        }
        if (contains(s.c_str(), "3URLV15fileURLWithPath")) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_file_path);
        }
        if (ends_with(s, "3URLV4pathSSvg")) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_path);
        }
        if (contains(s.c_str(), "3URLV17setResourceValues")) {
            return reinterpret_cast<void*>(bir_sfc_imp_url_set_resources);
        }
    }

    // ---- Locale ----
    if (contains(s.c_str(), "6LocaleV7current")) {
        return reinterpret_cast<void*>(bir_sfc_imp_locale_current);
    }
    if (contains(s.c_str(), "6LocaleV10regionCode")) {
        return reinterpret_cast<void*>(bir_sfc_imp_locale_region_code);
    }
    if (contains(s.c_str(), "SD10FoundationE19_bridgeToObjectiveCSo12NSDictionaryC")) {
        return reinterpret_cast<void*>(bir_sfc_imp_dict_bridge_to_objc);
    }
    if (contains(s.c_str(), "26_forceBridgeFromObjectiveC_6result")) {
        return reinterpret_cast<void*>(bir_sfc_imp_force_bridge_dict);
    }
    if (contains(s.c_str(), "6LocaleV16decimalSeparatorSSSgvg")) {
        return reinterpret_cast<void*>(bir_sfc_imp_locale_decimal_separator);
    }
    if (contains(s.c_str(), "6LocaleV17groupingSeparatorSSSgvg")) {
        return reinterpret_cast<void*>(bir_sfc_imp_locale_grouping_separator);
    }
    if (contains(s.c_str(), "Sy10FoundationE8contains")) {
        return reinterpret_cast<void*>(bir_sfc_imp_string_contains_false);
    }
    if (contains(s.c_str(), "6LocaleV19_bridgeToObjectiveCSo8NSLocaleC")) {
        return reinterpret_cast<void*>(bir_sfc_imp_locale_bridge_to_objc);
    }
    if (contains(s.c_str(), "8TimeZoneV7currentACvgZ")) {
        return reinterpret_cast<void*>(bir_sfc_imp_timezone_current);
    }
    if (contains(s.c_str(), "8TimeZoneV19_bridgeToObjectiveC")) {
        return reinterpret_cast<void*>(bir_sfc_imp_timezone_bridge_to_objc);
    }

    // ---- Foundation NSError bridging ----
    if (contains(s.c_str(), "22_convertNSErrorToError")) {
        return reinterpret_cast<void*>(bir_sfc_bridge_convert_nserror_to_error);
    }

    // ---- String extension in Foundation ----
    if (contains(s.c_str(), "replacingOccurrences2of4with")) {
        return reinterpret_cast<void*>(bir_sfc_imp_string_replacing_occurrences);
    }

    // ---- URLResourceValues ----
    if (contains(s.c_str(), "17URLResourceValuesV")) {
        if (ends_with(s, "VACycfC") || ends_with(s, "VACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_urlres_init);
        }
        if (contains(s.c_str(), "isExcludedFromBackup") && ends_with(s, "vs")) {
            return reinterpret_cast<void*>(bir_sfc_imp_urlres_set_backup);
        }
    }

    if (contains(s.c_str(), "10Foundation4DataV15_RepresentationO")) {
        if (contains(s.c_str(), "init") || contains(s.c_str(), "cfC") || contains(s.c_str(), "cfc")) {
            return reinterpret_cast<void*>(&bir_ds_make_data_from_buffer);
        }
    }

    // ---- __DataStorage (Foundation Data backing) ----
    if (contains(s.c_str(), "10Foundation13__DataStorageC")) {
        if (contains(s.c_str(), "5bytes6length4copy11deallocator6offset")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_init_full);
        }
        if (contains(s.c_str(), "5bytes6lengthACSVSg_Sit") ||
            contains(s.c_str(), "5bytes6lengthACSV_Sit")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_init_bytes);
        }
        if (contains(s.c_str(), "6lengthACSi_tcfc")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_init_len);
        }
        if (ends_with(s, "6_bytesSvSgvg")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_bytes_getter);
        }
        if (ends_with(s, "7_lengthSivg")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_length_getter);
        }
        if (ends_with(s, "7_offsetSivg")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_offset_getter);
        }
        if (contains(s.c_str(), "9copyBytes2to4from")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_copy_bytes);
        }
        if (contains(s.c_str(), "12replaceBytes2in4with6length")) {
            return reinterpret_cast<void*>(&bir_sfc_imp_ds_replace_bytes);
        }
    }

    // ---- Data ----
    if (contains(s.c_str(), "10Foundation4DataV")) {
        if (ends_with(s, "4DataV5countSivg")) return reinterpret_cast<void*>(bir_sfc_imp_data_count);
        if (ends_with(s, "4DataV7isEmptySbvg")) return reinterpret_cast<void*>(bir_sfc_imp_data_empty);
        if (ends_with(s, "4DataVACycfC") || ends_with(s, "4DataVACycfc")) {
            return reinterpret_cast<void*>(bir_sfc_imp_data_init_empty);
        }
        if (contains(s.c_str(), "4DataV36_unconditionallyBridgeFromObjectiveC")) {
            return reinterpret_cast<void*>(bir_sfc_imp_data_bridge_from_nsdata);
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

    if (contains(s.c_str(), "10Foundation4DataV10contentsOf7options")) {
        return reinterpret_cast<void*>(bir_sfc_imp_data_contents_of);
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
           contains(s.c_str(), "17URLResourceValuesV") ||
           contains(s.c_str(), "4DateV") ||
           contains(s.c_str(), "4UUIDV") ||
           contains(s.c_str(), "JSONEncoder") ||
           contains(s.c_str(), "JSONDecoder") ||
           contains(s.c_str(), "UserDefaults") ||
           contains(s.c_str(), "NotificationCenter");
}

} // namespace

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_sfc_imp_stringprotocol_range_nil() {
    __asm__ volatile("mov x0, #0\n\t"
                     "mov x1, #0\n\t"
                     "mov x2, #1\n\t"
                     "ret\n\t");
}
#else
extern "C" void bir_sfc_imp_stringprotocol_range_nil() {}
#endif

extern "C" void* bir_resolve_swift_foundation_combine_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = sym;
    if (s[0] == '_') ++s;
    if (std::strstr(s, "$sSy10FoundationE5range2of7options") != nullptr) {
        return reinterpret_cast<void*>(bir_sfc_imp_stringprotocol_range_nil);
    }

    const bool is_combine = std::strncmp(s, "$s7Combine", 10u) == 0;
    const bool is_foundation = (std::strncmp(s, "$s10Foundation", 14u) == 0) ||
                               (std::strstr(s, "10Foundation") != nullptr);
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
