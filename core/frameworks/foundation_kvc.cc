// Foundation 进阶运行期引擎：
// NSObject 自省（respondsToSelector:/isKindOfClass:/description/performSelector:withObject:）、
// KVC/KVO（setValue:forKey:/valueForKey:/addObserver:forKeyPath:options:context:/removeObserver:forKeyPath:）、
// NSString +stringWithFormat:（完整 %@/%s/%d/%i/%ld/%lld/%u/%lu/%x/%p/%f/%.Nf/%% 解析）、
// NSMutableString、NSIndexPath 与 NSUUID（RFC 4122 v4）。
#include "bir/objc.h"
#include "bir/asm_sym.h"
#include "bir/diag.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {
namespace {

struct KvoEntry {
    void* observer = nullptr;
    std::string key_path;
    uint64_t options = 0;
    void* context = nullptr;
};

struct BirIndexPathObj {
    ObjcObject hdr;
    int64_t row = 0;
    int64_t section = 0;
};

struct BirUuidObj {
    ObjcObject hdr;
    uint8_t bytes[16]{};
    std::string uuid_str;
};

static_assert(sizeof(BirIndexPathObj) >= sizeof(ObjcObject),
              "BirIndexPathObj must start with ObjcObject header");
static_assert(sizeof(BirUuidObj) >= sizeof(ObjcObject),
              "BirUuidObj must start with ObjcObject header");

constexpr uint64_t kKvoOptionNew     = 0x01u;
constexpr uint64_t kKvoOptionOld     = 0x02u;
constexpr uint64_t kKvoOptionInitial = 0x04u;

ObjcClass* g_nsstring_cls = nullptr;
ObjcClass* g_nsmutablestring_cls = nullptr;
ObjcClass* g_indexpath_cls = nullptr;
ObjcClass* g_uuid_cls = nullptr;

std::mutex g_kvc_mu;
std::unordered_map<const void*, std::unordered_map<std::string, void*>> g_kvc_store;
std::unordered_map<const void*, std::vector<KvoEntry>> g_kvo_observers;
std::atomic<uint64_t> g_uuid_fallback_seq{1};

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

ObjcClass* resolve_nsstring_cls() {
    if (!g_nsstring_cls) g_nsstring_cls = get_cls("NSString");
    return g_nsstring_cls;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = resolve_nsstring_cls();
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

BirStringObj* alloc_mutable_string(ObjcClass* cls, const std::string& initial) {
    auto* o = new BirStringObj();
    o->hdr.isa = cls ? cls : g_nsmutablestring_cls;
    o->hdr.refcount = 1;
    o->hdr.kind = 1;
    o->text = initial;
    return o;
}

void* make_string_for_class(void* cls_ptr, const std::string& s) {
    ObjcClass* target = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : resolve_nsstring_cls();
    if (!target) return nullptr;
    if (target->name == "NSString") {
        auto* o = static_cast<BirStringObj*>(objc_alloc_object(target));
        if (o) o->text = s;
        return o;
    }
    return alloc_mutable_string(target, s);
}

bool is_string_object(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1) return true;
    if (!h->isa) return false;
    ObjcClass* cls = objc_class_from_pointer(h->isa);
    for (const ObjcClass* c = cls; c; c = c->superclass) {
        if (c->name == "NSString" || c->name == "NSConstantString" || c->name == "NSMutableString") {
            return true;
        }
    }
    return false;
}

std::string class_name_of(const void* obj) {
    if (!obj) return "nil";
    const auto* h = static_cast<const ObjcObject*>(obj);
    ObjcClass* cls = objc_class_from_pointer(h->isa);
    if (cls && !cls->name.empty()) return cls->name;
    return "NSObject";
}

// ---- KVO 变更字典构造与通知分发 ----
void* make_kvo_change_dict(void* old_val, void* new_val, uint64_t options) {
    ObjcClass* dict_cls = get_cls("NSMutableDictionary");
    if (!dict_cls) return nullptr;
    void* dict_imp = bir_objc_lookup_imp(dict_cls, "dictionary");
    if (!dict_imp) return nullptr;
    void* dict = reinterpret_cast<void* (*)(void*, const char*)>(dict_imp)(dict_cls, "dictionary");
    if (!dict) return nullptr;

    void* set_imp = bir_objc_lookup_imp(dict, "setObject:forKey:");
    if (!set_imp) return dict;
    auto set_fn = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(set_imp);

    if (ObjcClass* num_cls = get_cls("NSNumber")) {
        if (void* num_imp = bir_objc_lookup_imp(num_cls, "numberWithInt:")) {
            void* kind_num = reinterpret_cast<void* (*)(void*, const char*, int32_t)>(num_imp)(
                num_cls, "numberWithInt:", 1 /* NSKeyValueChangeSetting */);
            if (kind_num) set_fn(dict, "setObject:forKey:", kind_num, make_nsstring("kind"));
        }
    }
    if (new_val && (options == 0 || (options & kKvoOptionNew) || (options & kKvoOptionInitial))) {
        set_fn(dict, "setObject:forKey:", new_val, make_nsstring("new"));
    }
    if (old_val && (options & kKvoOptionOld)) {
        set_fn(dict, "setObject:forKey:", old_val, make_nsstring("old"));
    }
    return dict;
}

void notify_kvo_observer(const KvoEntry& entry, void* target_obj, void* old_val, void* new_val) {
    if (!entry.observer) return;
    static constexpr const char* kKvoSel = "observeValueForKeyPath:ofObject:change:context:";
    void* obs_imp = bir_objc_lookup_imp(entry.observer, kKvoSel);
    if (!obs_imp) return;
    void* kp_str = make_nsstring(entry.key_path);
    void* change_dict = make_kvo_change_dict(old_val, new_val, entry.options);
    reinterpret_cast<void (*)(void*, const char*, void*, void*, void*, void*)>(obs_imp)(
        entry.observer, kKvoSel, kp_str, target_obj, change_dict, entry.context);
}

// ---- NSObject 运行时自省与 KVC/KVO ----
int imp_NSObject_respondsToSelector(void* self, const char*, const char* sel) {
    if (!self || !sel) return 0;
    return bir_objc_lookup_imp(self, sel) != nullptr ? 1 : 0;
}

int imp_NSObject_isKindOfClass(void* self, const char*, void* cls_ptr) {
    if (!self || !cls_ptr) return 0;
    const auto* target = static_cast<const ObjcClass*>(cls_ptr);
    const auto* obj = static_cast<const ObjcObject*>(self);
    for (const ObjcClass* c = obj->isa; c; c = c->superclass) {
        if (c == target) return 1;
    }
    return 0;
}

int imp_NSObject_isMemberOfClass(void* self, const char*, void* cls_ptr) {
    if (!self || !cls_ptr) return 0;
    return static_cast<const ObjcObject*>(self)->isa == static_cast<const ObjcClass*>(cls_ptr) ? 1 : 0;
}

void* imp_NSObject_class(void* self, const char*) {
    if (!self) return nullptr;
    return static_cast<ObjcObject*>(self)->isa;
}

void* imp_NSObject_classSelf(void* cls, const char*) {
    return cls;
}

void* imp_NSObject_superclass(void* self, const char*) {
    if (!self) return nullptr;
    auto* isa = static_cast<ObjcObject*>(self)->isa;
    return isa ? isa->superclass : nullptr;
}

void* imp_NSObject_classSuperclass(void* cls, const char*) {
    if (!cls) return nullptr;
    return static_cast<ObjcClass*>(cls)->superclass;
}

void* imp_NSObject_self(void* self, const char*) {
    return self;
}

int imp_NSObject_isEqual(void* self, const char*, void* other) {
    return (self == other) ? 1 : 0;
}

uint64_t imp_NSObject_hash(void* self, const char*) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self));
}

void* imp_NSObject_description(void* self, const char*) {
    if (!self) return make_nsstring("(null)");
    return make_nsstring("<" + class_name_of(self) + ">");
}

void* imp_NSObject_performSelector(void* self, const char*, const char* sel) {
    if (!self || !sel) return nullptr;
    void* imp = bir_objc_lookup_imp(self, sel);
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*)>(imp)(self, sel);
}

void* imp_NSObject_performSelectorWithObject(void* self, const char*, const char* sel, void* arg) {
    if (!self || !sel) return nullptr;
    void* imp = bir_objc_lookup_imp(self, sel);
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*, void*)>(imp)(self, sel, arg);
}

void* imp_NSObject_performSelectorWithTwoObjects(void* self, const char*,
                                                 const char* sel, void* a1, void* a2) {
    if (!self || !sel) return nullptr;
    void* imp = bir_objc_lookup_imp(self, sel);
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(imp)(self, sel, a1, a2);
}

void imp_NSObject_setValueForKey(void* self, const char*, void* value, void* ns_key) {
    if (!self || !ns_key) return;
    std::string key = nsstring_to_cstr(ns_key);
    void* old_val = nullptr;
    std::vector<KvoEntry> to_notify;
    {
        std::lock_guard<std::mutex> lk(g_kvc_mu);
        auto& dict = g_kvc_store[self];
        auto it = dict.find(key);
        if (it != dict.end()) old_val = it->second;
        if (value) {
            dict[key] = value;
        } else {
            dict.erase(key);
        }

        auto obs_it = g_kvo_observers.find(self);
        if (obs_it != g_kvo_observers.end()) {
            for (const auto& entry : obs_it->second) {
                if (entry.key_path == key) {
                    to_notify.push_back(entry);
                }
            }
        }
    }
    for (const auto& entry : to_notify) {
        notify_kvo_observer(entry, self, old_val, value);
    }
}

void* imp_NSObject_valueForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key) return nullptr;
    std::string key = nsstring_to_cstr(ns_key);
    std::lock_guard<std::mutex> lk(g_kvc_mu);
    auto obj_it = g_kvc_store.find(self);
    if (obj_it == g_kvc_store.end()) return nullptr;
    auto kv_it = obj_it->second.find(key);
    return (kv_it != obj_it->second.end()) ? kv_it->second : nullptr;
}

void* imp_NSObject_valueForKeyPath(void* self, const char*, void* ns_key_path) {
    if (!self || !ns_key_path) return nullptr;
    std::string kp = nsstring_to_cstr(ns_key_path);
    void* cur = self;
    size_t pos = 0;
    while (cur && pos <= kp.size()) {
        size_t dot = kp.find('.', pos);
        std::string seg = (dot == std::string::npos) ? kp.substr(pos) : kp.substr(pos, dot - pos);
        void* vfk_imp = bir_objc_lookup_imp(cur, "valueForKey:");
        if (!vfk_imp) return nullptr;
        cur = reinterpret_cast<void* (*)(void*, const char*, void*)>(vfk_imp)(
            cur, "valueForKey:", make_nsstring(seg));
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return cur;
}

void imp_NSObject_setValueForKeyPath(void* self, const char*, void* value, void* ns_key_path) {
    if (!self || !ns_key_path) return;
    std::string kp = nsstring_to_cstr(ns_key_path);
    size_t last_dot = kp.rfind('.');
    if (last_dot == std::string::npos) {
        imp_NSObject_setValueForKey(self, "setValue:forKey:", value, ns_key_path);
        return;
    }
    void* prefix = make_nsstring(kp.substr(0, last_dot));
    void* target = imp_NSObject_valueForKeyPath(self, "valueForKeyPath:", prefix);
    if (!target) return;
    if (void* svk_imp = bir_objc_lookup_imp(target, "setValue:forKey:")) {
        reinterpret_cast<void (*)(void*, const char*, void*, void*)>(svk_imp)(
            target, "setValue:forKey:", value, make_nsstring(kp.substr(last_dot + 1)));
    }
}

void imp_NSObject_addObserver(void* self, const char*,
                              void* observer, void* ns_key_path, uint64_t options, void* context) {
    if (!self || !observer || !ns_key_path) return;
    KvoEntry entry{observer, nsstring_to_cstr(ns_key_path), options, context};
    void* cur_val = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_kvc_mu);
        g_kvo_observers[self].push_back(entry);
        if (options & kKvoOptionInitial) {
            auto obj_it = g_kvc_store.find(self);
            if (obj_it != g_kvc_store.end()) {
                auto kv_it = obj_it->second.find(entry.key_path);
                if (kv_it != obj_it->second.end()) cur_val = kv_it->second;
            }
        }
    }
    if (options & kKvoOptionInitial) {
        notify_kvo_observer(entry, self, nullptr, cur_val);
    }
}

void imp_NSObject_removeObserver(void* self, const char*, void* observer, void* ns_key_path) {
    if (!self || !observer || !ns_key_path) return;
    std::string kp = nsstring_to_cstr(ns_key_path);
    std::lock_guard<std::mutex> lk(g_kvc_mu);
    auto it = g_kvo_observers.find(self);
    if (it == g_kvo_observers.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const KvoEntry& e) {
        return e.observer == observer && e.key_path == kp;
    }), vec.end());
    if (vec.empty()) g_kvo_observers.erase(it);
}

void imp_NSObject_removeObserverContext(void* self, const char*,
                                        void* observer, void* ns_key_path, void* context) {
    if (!self || !observer || !ns_key_path) return;
    std::string kp = nsstring_to_cstr(ns_key_path);
    std::lock_guard<std::mutex> lk(g_kvc_mu);
    auto it = g_kvo_observers.find(self);
    if (it == g_kvo_observers.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const KvoEntry& e) {
        return e.observer == observer && e.key_path == kp && e.context == context;
    }), vec.end());
    if (vec.empty()) g_kvo_observers.erase(it);
}

// ---- NSString %@ 格式化引擎 ----
template <typename T>
void append_printf(std::string& out, const std::string& spec, T val) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf), spec.c_str(), val);
    if (n < 0) return;
    if (static_cast<size_t>(n) < sizeof(buf)) {
        out.append(buf, static_cast<size_t>(n));
        return;
    }
    std::string big(static_cast<size_t>(n) + 1, '\0');
    int n2 = snprintf(big.data(), big.size(), spec.c_str(), val);
    if (n2 > 0) out.append(big.data(), static_cast<size_t>(n2));
}

std::string format_objc_object(void* obj) {
    if (!obj) return "(null)";
    const uintptr_t oa = reinterpret_cast<uintptr_t>(obj);
    if (oa < 0x10000u || oa > 0x0000FFFFFFFFFFFFull) {
        char buf[40];
        snprintf(buf, sizeof(buf), "(invalid %p)", obj);
        return buf;
    }
    const auto* h = static_cast<const ObjcObject*>(obj);
    const uintptr_t isa_bits = reinterpret_cast<uintptr_t>(h->isa);
    const uintptr_t isa_top = isa_bits >> 56u;
    ObjcClass* cls = (h->isa && isa_bits >= 0x10000u &&
                      (isa_top == 0u || isa_top == 0xB4u))
                          ? objc_class_from_pointer(h->isa) : nullptr;
    if (!cls && h->kind != 1) {
        uint64_t w0 = 0, w1 = 0;
        memcpy(&w0, obj, sizeof(w0));
        memcpy(&w1, static_cast<const uint8_t*>(obj) + sizeof(w0), sizeof(w1));
        bir_diag_log(BIR_DIAG_WARN, "fmt", "unknown obj=%p isa=%p kind=%d w0=%llx w1=%llx",
                     obj, (void*)h->isa, static_cast<int>(h->kind),
                     (unsigned long long)w0, (unsigned long long)w1);
        return "<invalid object>";
    }
    if (is_string_object(obj)) {
        return nsstring_to_cstr(obj);
    }
    if (void* desc_imp = bir_objc_lookup_imp(obj, "description")) {
        void* desc_str = reinterpret_cast<void* (*)(void*, const char*)>(desc_imp)(obj, "description");
        if (desc_str && is_string_object(desc_str)) {
            return nsstring_to_cstr(desc_str);
        }
    }
    return "<" + class_name_of(obj) + ">";
}

std::string format_nsstring_va(const void* ns_fmt, va_list ap) {
    const char* fmt = nsstring_to_cstr(ns_fmt);
    if (!fmt || fmt[0] == '\0') return "";

    std::string out;
    out.reserve(strlen(fmt) + 32);

    for (const char* p = fmt; *p != '\0';) {
        if (*p != '%') {
            out.push_back(*p++);
            continue;
        }
        const char* pct = p++;
        if (*p == '\0') {
            out.push_back('%');
            break;
        }
        if (*p == '%') {
            out.push_back('%');
            ++p;
            continue;
        }

        // 解析 [flags][width][.precision][length]conv
        std::string spec = "%";
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
            spec.push_back(*p++);
        }

        if (*p == '*') {
            int w = va_arg(ap, int);
            spec += std::to_string(w);
            ++p;
        } else {
            while (isdigit(static_cast<unsigned char>(*p))) {
                spec.push_back(*p++);
            }
        }

        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') {
                int prec = va_arg(ap, int);
                if (prec < 0) prec = 0;
                spec += std::to_string(prec);
                ++p;
            } else {
                while (isdigit(static_cast<unsigned char>(*p))) {
                    spec.push_back(*p++);
                }
            }
        }

        enum class LenMod { None, Short, Char, Long, LongLong, SizeT };
        LenMod len_mod = LenMod::None;
        if (*p == 'l') {
            spec.push_back(*p++);
            if (*p == 'l') {
                spec.push_back(*p++);
                len_mod = LenMod::LongLong;
            } else {
                len_mod = LenMod::Long;
            }
        } else if (*p == 'h') {
            spec.push_back(*p++);
            if (*p == 'h') {
                spec.push_back(*p++);
                len_mod = LenMod::Char;
            } else {
                len_mod = LenMod::Short;
            }
        } else if (*p == 'z') {
            spec.push_back(*p++);
            len_mod = LenMod::SizeT;
        } else if (*p == 'q') {
            spec += "ll";
            ++p;
            len_mod = LenMod::LongLong;
        }

        if (*p == '\0') {
            out.append(pct, static_cast<size_t>(p - pct));
            break;
        }

        char conv = *p++;
        if (conv == '@') {
            void* obj = va_arg(ap, void*);
            out += format_objc_object(obj);
            continue;
        }

        spec.push_back(conv);
        switch (conv) {
            case 's': {
                const char* s = va_arg(ap, const char*);
                append_printf(out, spec, s ? s : "(null)");
                break;
            }
            case 'c': {
                int ch = va_arg(ap, int);
                append_printf(out, spec, ch);
                break;
            }
            case 'd':
            case 'i': {
                if (len_mod == LenMod::LongLong) {
                    append_printf(out, spec, va_arg(ap, long long));
                } else if (len_mod == LenMod::Long) {
                    append_printf(out, spec, va_arg(ap, long));
                } else if (len_mod == LenMod::SizeT) {
                    append_printf(out, spec, va_arg(ap, ssize_t));
                } else {
                    append_printf(out, spec, va_arg(ap, int));
                }
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o': {
                if (len_mod == LenMod::LongLong) {
                    append_printf(out, spec, va_arg(ap, unsigned long long));
                } else if (len_mod == LenMod::Long) {
                    append_printf(out, spec, va_arg(ap, unsigned long));
                } else if (len_mod == LenMod::SizeT) {
                    append_printf(out, spec, va_arg(ap, size_t));
                } else {
                    append_printf(out, spec, va_arg(ap, unsigned int));
                }
                break;
            }
            case 'p': {
                void* ptr = va_arg(ap, void*);
                append_printf(out, spec, ptr);
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G': {
                double val = va_arg(ap, double);
                append_printf(out, spec, val);
                break;
            }
            default: {
                out.append(pct, static_cast<size_t>(p - pct));
                break;
            }
        }
    }
    return out;
}

double darwin_next_double(const uint8_t*& p) {
    uint64_t bits = 0;
    memcpy(&bits, p, 8);
    p += 8;
    double d = 0.0;
    memcpy(&d, &bits, 8);
    return d;
}

std::string format_nsstring_darwin_va(const void* ns_fmt, const uint8_t* ap_ptr) {
    auto next_raw = [&]() -> uint64_t {
        uint64_t v = 0;
        memcpy(&v, ap_ptr, 8);
        ap_ptr += 8;
        return v;
    };
    const char* fmt = nsstring_to_cstr(ns_fmt);
    if (!fmt || fmt[0] == '\0') return "";

    std::string out;
    out.reserve(strlen(fmt) + 32);

    for (const char* p = fmt; *p != '\0';) {
        if (*p != '%') {
            out.push_back(*p++);
            continue;
        }
        const char* pct = p++;
        if (*p == '\0') {
            out.push_back('%');
            break;
        }
        if (*p == '%') {
            out.push_back('%');
            ++p;
            continue;
        }

        // 解析 [flags][width][.precision][length]conv
        std::string spec = "%";
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
            spec.push_back(*p++);
        }

        if (*p == '*') {
            int w = static_cast<int>(static_cast<int32_t>(next_raw()));
            spec += std::to_string(w);
            ++p;
        } else {
            while (isdigit(static_cast<unsigned char>(*p))) {
                spec.push_back(*p++);
            }
        }

        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') {
                int prec = static_cast<int>(static_cast<int32_t>(next_raw()));
                if (prec < 0) prec = 0;
                spec += std::to_string(prec);
                ++p;
            } else {
                while (isdigit(static_cast<unsigned char>(*p))) {
                    spec.push_back(*p++);
                }
            }
        }

        enum class LenMod { None, Short, Char, Long, LongLong, SizeT };
        LenMod len_mod = LenMod::None;
        if (*p == 'l') {
            spec.push_back(*p++);
            if (*p == 'l') {
                spec.push_back(*p++);
                len_mod = LenMod::LongLong;
            } else {
                len_mod = LenMod::Long;
            }
        } else if (*p == 'h') {
            spec.push_back(*p++);
            if (*p == 'h') {
                spec.push_back(*p++);
                len_mod = LenMod::Char;
            } else {
                len_mod = LenMod::Short;
            }
        } else if (*p == 'z') {
            spec.push_back(*p++);
            len_mod = LenMod::SizeT;
        } else if (*p == 'q') {
            spec += "ll";
            ++p;
            len_mod = LenMod::LongLong;
        }

        if (*p == '\0') {
            out.append(pct, static_cast<size_t>(p - pct));
            break;
        }

        char conv = *p++;
        if (conv == '@') {
            void* obj = reinterpret_cast<void*>(static_cast<uintptr_t>(next_raw()));
            out += format_objc_object(obj);
            continue;
        }

        spec.push_back(conv);
        switch (conv) {
            case 's': {
                const char* s = reinterpret_cast<const char*>(static_cast<uintptr_t>(next_raw()));
                append_printf(out, spec, s ? s : "(null)");
                break;
            }
            case 'c': {
                int ch = static_cast<int>(static_cast<int32_t>(next_raw()));
                append_printf(out, spec, ch);
                break;
            }
            case 'd':
            case 'i': {
                if (len_mod == LenMod::LongLong) {
                    append_printf(out, spec, static_cast<long long>(next_raw()));
                } else if (len_mod == LenMod::Long) {
                    append_printf(out, spec, static_cast<long>(next_raw()));
                } else if (len_mod == LenMod::SizeT) {
                    append_printf(out, spec, static_cast<ssize_t>(next_raw()));
                } else {
                    append_printf(out, spec, static_cast<int>(static_cast<int32_t>(next_raw())));
                }
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o': {
                if (len_mod == LenMod::LongLong) {
                    append_printf(out, spec, static_cast<unsigned long long>(next_raw()));
                } else if (len_mod == LenMod::Long) {
                    append_printf(out, spec, static_cast<unsigned long>(next_raw()));
                } else if (len_mod == LenMod::SizeT) {
                    append_printf(out, spec, static_cast<size_t>(next_raw()));
                } else {
                    append_printf(out, spec, static_cast<unsigned int>(static_cast<uint32_t>(next_raw())));
                }
                break;
            }
            case 'p': {
                void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(next_raw()));
                append_printf(out, spec, ptr);
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G': {
                double val = darwin_next_double(ap_ptr);
                append_printf(out, spec, val);
                break;
            }
            default: {
                out.append(pct, static_cast<size_t>(p - pct));
                break;
            }
        }
    }
    return out;
}


// Apple arm64 可变参数位于调用者栈上（[sp] 起 8 字节槽），与 Android va_list ABI 不同。
// 通过 naked 包装把入口 sp 显式传给 C 函数，再用 format_nsstring_darwin_va 解析。
extern "C" void* bir_nsstring_stringWithFormat_apple(void* cls, const char*, void* ns_fmt, void* sp_args) {
    std::string formatted = format_nsstring_darwin_va(ns_fmt, static_cast<const uint8_t*>(sp_args));
    return make_string_for_class(cls, formatted);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void* bir_nsstring_stringWithFormat_naked() {
    __asm__ volatile(
        "mov x3, sp\n\t"
        "b " BIR_ASM_SYM("bir_nsstring_stringWithFormat_apple") "\n\t");
}
#endif

extern "C" void* bir_nsstring_initWithFormat_apple(void* self, const char*, void* ns_fmt, void* sp_args) {
    std::string formatted = format_nsstring_darwin_va(ns_fmt, static_cast<const uint8_t*>(sp_args));
    if (!self) return make_nsstring(formatted);
    if (is_string_object(self)) {
        static_cast<BirStringObj*>(self)->text = formatted;
        return self;
    }
    return make_nsstring(formatted);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void* bir_nsstring_initWithFormat_naked() {
    __asm__ volatile(
        "mov x3, sp\n\t"
        "b " BIR_ASM_SYM("bir_nsstring_initWithFormat_apple") "\n\t");
}
#endif

void* imp_NSString_stringWithFormat(void* cls, const char*, void* ns_fmt, ...) {
    va_list ap;
    va_start(ap, ns_fmt);
    std::string formatted = format_nsstring_va(ns_fmt, ap);
    va_end(ap);
    return make_string_for_class(cls, formatted);
}

void* imp_NSString_initWithFormat(void* self, const char*, void* ns_fmt, ...) {
    va_list ap;
    va_start(ap, ns_fmt);
    std::string formatted = format_nsstring_va(ns_fmt, ap);
    va_end(ap);
    if (!self) return make_nsstring(formatted);
    if (is_string_object(self)) {
        static_cast<BirStringObj*>(self)->text = formatted;
        return self;
    }
    return make_nsstring(formatted);
}

void* imp_NSString_initWithFormatArguments(void* self, const char*, void* ns_fmt, void* args) {
    if (!args) {
        const char* f = nsstring_to_cstr(ns_fmt);
        std::string formatted = f ? f : "";
        if (!self) return make_nsstring(formatted);
        if (is_string_object(self)) {
            static_cast<BirStringObj*>(self)->text = formatted;
            return self;
        }
        return make_nsstring(formatted);
    }
    std::string formatted = format_nsstring_darwin_va(ns_fmt, static_cast<const uint8_t*>(args));
    if (!self) return make_nsstring(formatted);
    if (is_string_object(self)) {
        static_cast<BirStringObj*>(self)->text = formatted;
        return self;
    }
    return make_nsstring(formatted);
}

void* imp_NSString_description(void* self, const char*) {
    return self ? self : make_nsstring("(null)");
}

// ---- NSMutableString ----
void* imp_NSMutableString_alloc(void* cls, const char*) {
    return alloc_mutable_string(static_cast<ObjcClass*>(cls), "");
}

void* imp_NSMutableString_string(void* cls, const char*) {
    return alloc_mutable_string(static_cast<ObjcClass*>(cls), "");
}

void* imp_NSMutableString_stringWithCapacity(void* cls, const char*, uint64_t cap) {
    auto* o = alloc_mutable_string(static_cast<ObjcClass*>(cls), "");
    if (cap > 0 && cap <= 65536u) o->text.reserve(static_cast<size_t>(cap));
    return o;
}

void* imp_NSMutableString_stringWithString(void* cls, const char*, void* other) {
    return alloc_mutable_string(static_cast<ObjcClass*>(cls), nsstring_to_cstr(other));
}

void* imp_NSMutableString_stringWithUTF8(void* cls, const char*, const char* cstr) {
    return alloc_mutable_string(static_cast<ObjcClass*>(cls), cstr ? cstr : "");
}

void* imp_NSMutableString_initWithCapacity(void* self, const char*, uint64_t cap) {
    if (self && cap > 0 && cap <= 65536u) {
        static_cast<BirStringObj*>(self)->text.reserve(static_cast<size_t>(cap));
    }
    return self;
}

void* imp_NSMutableString_initWithString(void* self, const char*, void* other) {
    if (self) {
        static_cast<BirStringObj*>(self)->text = nsstring_to_cstr(other);
    }
    return self;
}

void imp_NSMutableString_appendString(void* self, const char*, void* other) {
    if (!self || !other) return;
    static_cast<BirStringObj*>(self)->text += nsstring_to_cstr(other);
}

void imp_NSMutableString_deleteCharactersInRange(void* self, const char*, uint64_t loc, uint64_t len) {
    if (!self || !is_string_object(self)) return;
    std::string& t = static_cast<BirStringObj*>(self)->text;
    if (loc >= t.size() || len == 0u) return;
    size_t n = static_cast<size_t>(len);
    if (n > t.size() - static_cast<size_t>(loc)) n = t.size() - static_cast<size_t>(loc);
    t.erase(static_cast<size_t>(loc), n);
}
void imp_NSMutableString_replaceCharactersInRange(void* self, const char*, uint64_t loc, uint64_t len, void* replacement) {
    if (!self || !is_string_object(self)) return;
    std::string& t = static_cast<BirStringObj*>(self)->text;
    std::string rep = replacement ? nsstring_to_cstr(replacement) : "";
    if (loc > t.size()) loc = t.size();
    size_t n = static_cast<size_t>(len);
    if (n > t.size() - static_cast<size_t>(loc)) n = t.size() - static_cast<size_t>(loc);
    t.replace(static_cast<size_t>(loc), n, rep);
}
void imp_NSMutableString_insertStringAtIndex(void* self, const char*, void* str, uint64_t index) {
    if (!self || !is_string_object(self)) return;
    std::string& t = static_cast<BirStringObj*>(self)->text;
    std::string ins = str ? nsstring_to_cstr(str) : "";
    if (index > t.size()) index = t.size();
    t.insert(static_cast<size_t>(index), ins);
}

void imp_NSMutableString_setString(void* self, const char*, void* other) {
    if (!self) return;
    static_cast<BirStringObj*>(self)->text = other ? nsstring_to_cstr(other) : "";
}

extern "C" void bir_nsmutablestring_appendFormat_apple(void* self, const char*, void* ns_fmt, void* sp_args) {
    if (!self) return;
    std::string piece = format_nsstring_darwin_va(ns_fmt, static_cast<const uint8_t*>(sp_args));
    static_cast<BirStringObj*>(self)->text += piece;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_nsmutablestring_appendFormat_naked() {
    __asm__ volatile(
        "mov x3, sp\n\t"
        "b " BIR_ASM_SYM("bir_nsmutablestring_appendFormat_apple") "\n\t");
}
#endif

void imp_NSMutableString_appendFormat(void* self, const char*, void* ns_fmt, ...) {
    if (!self) return;
    va_list ap;
    va_start(ap, ns_fmt);
    std::string piece = format_nsstring_va(ns_fmt, ap);
    va_end(ap);
    static_cast<BirStringObj*>(self)->text += piece;
}

// ---- NSIndexPath ----
void* imp_NSIndexPath_alloc(void* cls, const char*) {
    auto* ip = new BirIndexPathObj();
    ip->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_indexpath_cls;
    ip->hdr.refcount = 1;
    return ip;
}

void* imp_NSIndexPath_forRowInSection(void* cls, const char*, int64_t row, int64_t section) {
    auto* ip = new BirIndexPathObj();
    ip->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_indexpath_cls;
    ip->hdr.refcount = 1;
    ip->row = row;
    ip->section = section;
    return ip;
}

int64_t imp_NSIndexPath_row(void* self, const char*) {
    return self ? static_cast<BirIndexPathObj*>(self)->row : 0;
}

int64_t imp_NSIndexPath_section(void* self, const char*) {
    return self ? static_cast<BirIndexPathObj*>(self)->section : 0;
}

int imp_NSIndexPath_isEqual(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    const auto* other_hdr = static_cast<const ObjcObject*>(other);
    if (!other_hdr->isa || other_hdr->isa->name != "NSIndexPath") return 0;
    const auto* a = static_cast<const BirIndexPathObj*>(self);
    const auto* b = static_cast<const BirIndexPathObj*>(other);
    return (a->row == b->row && a->section == b->section) ? 1 : 0;
}

// ---- NSUUID（RFC 4122 v4）----
uint64_t splitmix64_next(uint64_t& state) {
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

void fill_random_bytes_16(uint8_t out[16]) {
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        while (got < 16) {
            ssize_t r = read(fd, out + got, 16 - got);
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        close(fd);
    }
    if (got < 16) {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t seq = g_uuid_fallback_seq.fetch_add(1, std::memory_order_relaxed);
        uint64_t seed = static_cast<uint64_t>(ts.tv_nsec) ^
                        (static_cast<uint64_t>(ts.tv_sec) << 21) ^
                        (static_cast<uint64_t>(getpid()) << 40) ^
                        (seq * 0x9E3779B97F4A7C15ull);
        uint64_t hi = splitmix64_next(seed);
        uint64_t lo = splitmix64_next(seed);
        uint8_t fallback[16];
        memcpy(fallback, &hi, 8);
        memcpy(fallback + 8, &lo, 8);
        for (size_t i = got; i < 16; ++i) {
            out[i] = fallback[i];
        }
    }
}

std::string format_uuid_canonical(const uint8_t b[16]) {
    char buf[40];
    snprintf(buf, sizeof(buf),
             "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string(buf, 36);
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_uuid_string(const char* s, uint8_t out[16]) {
    if (!s || strlen(s) != 36) return false;
    if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
    size_t bi = 0;
    for (size_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            ++i;
            continue;
        }
        int hi = hex_nibble(s[i]);
        int lo = hex_nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[bi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return bi == 16;
}

void generate_v4_uuid(BirUuidObj* u) {
    fill_random_bytes_16(u->bytes);
    // RFC 4122 §4.4: version = 4 (0100xxxx), variant = RFC 4122 (10xxxxxx)
    u->bytes[6] = static_cast<uint8_t>((u->bytes[6] & 0x0Fu) | 0x40u);
    u->bytes[8] = static_cast<uint8_t>((u->bytes[8] & 0x3Fu) | 0x80u);
    u->uuid_str = format_uuid_canonical(u->bytes);
}

void* alloc_uuid_obj(void* cls) {
    auto* u = new BirUuidObj();
    u->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_uuid_cls;
    u->hdr.refcount = 1;
    generate_v4_uuid(u);
    return u;
}

void* imp_NSUUID_alloc(void* cls, const char*) {
    return alloc_uuid_obj(cls);
}

void* imp_NSUUID_UUID(void* cls, const char*) {
    return alloc_uuid_obj(cls);
}

void* imp_NSUUID_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* u = static_cast<BirUuidObj*>(self);
    if (u->uuid_str.empty()) generate_v4_uuid(u);
    return u;
}

void* imp_NSUUID_initWithUUIDString(void* self, const char*, void* ns_str) {
    if (!self || !ns_str) return nullptr;
    auto* u = static_cast<BirUuidObj*>(self);
    uint8_t parsed[16]{};
    if (!parse_uuid_string(nsstring_to_cstr(ns_str), parsed)) return nullptr;
    memcpy(u->bytes, parsed, 16);
    u->uuid_str = format_uuid_canonical(u->bytes);
    return u;
}

void* imp_NSUUID_UUIDString(void* self, const char*) {
    if (!self) return make_nsstring("");
    auto* u = static_cast<BirUuidObj*>(self);
    if (u->uuid_str.empty()) generate_v4_uuid(u);
    return make_nsstring(u->uuid_str);
}

void imp_NSUUID_getUUIDBytes(void* self, const char*, uint8_t* out_bytes) {
    if (!self || !out_bytes) return;
    memcpy(out_bytes, static_cast<BirUuidObj*>(self)->bytes, 16);
}

int imp_NSUUID_isEqual(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    const auto* other_hdr = static_cast<const ObjcObject*>(other);
    if (!other_hdr->isa || other_hdr->isa->name != "NSUUID") return 0;
    return memcmp(static_cast<const BirUuidObj*>(self)->bytes,
                  static_cast<const BirUuidObj*>(other)->bytes, 16) == 0 ? 1 : 0;
}

} // namespace

void register_foundation_kvc_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // NSObject 运行时自省
    objc_add_instance_method(nsObj, "respondsToSelector:",
                             reinterpret_cast<void*>(imp_NSObject_respondsToSelector));
    objc_add_class_method(nsObj, "respondsToSelector:",
                          reinterpret_cast<void*>(imp_NSObject_respondsToSelector));
    objc_add_instance_method(nsObj, "isKindOfClass:",
                             reinterpret_cast<void*>(imp_NSObject_isKindOfClass));
    objc_add_instance_method(nsObj, "isMemberOfClass:",
                             reinterpret_cast<void*>(imp_NSObject_isMemberOfClass));
    objc_add_instance_method(nsObj, "class",
                             reinterpret_cast<void*>(imp_NSObject_class));
    objc_add_class_method(nsObj, "class",
                          reinterpret_cast<void*>(imp_NSObject_classSelf));
    objc_add_instance_method(nsObj, "superclass",
                             reinterpret_cast<void*>(imp_NSObject_superclass));
    objc_add_class_method(nsObj, "superclass",
                          reinterpret_cast<void*>(imp_NSObject_classSuperclass));
    objc_add_instance_method(nsObj, "self",
                             reinterpret_cast<void*>(imp_NSObject_self));
    objc_add_instance_method(nsObj, "isEqual:",
                             reinterpret_cast<void*>(imp_NSObject_isEqual));
    objc_add_instance_method(nsObj, "hash",
                             reinterpret_cast<void*>(imp_NSObject_hash));
    objc_add_instance_method(nsObj, "description",
                             reinterpret_cast<void*>(imp_NSObject_description));
    objc_add_instance_method(nsObj, "performSelector:",
                             reinterpret_cast<void*>(imp_NSObject_performSelector));
    objc_add_instance_method(nsObj, "performSelector:withObject:",
                             reinterpret_cast<void*>(imp_NSObject_performSelectorWithObject));
    objc_add_instance_method(nsObj, "performSelector:withObject:withObject:",
                             reinterpret_cast<void*>(imp_NSObject_performSelectorWithTwoObjects));

    // NSObject KVC / KVO
    objc_add_instance_method(nsObj, "setValue:forKey:",
                             reinterpret_cast<void*>(imp_NSObject_setValueForKey));
    objc_add_instance_method(nsObj, "valueForKey:",
                             reinterpret_cast<void*>(imp_NSObject_valueForKey));
    objc_add_instance_method(nsObj, "setValue:forKeyPath:",
                             reinterpret_cast<void*>(imp_NSObject_setValueForKeyPath));
    objc_add_instance_method(nsObj, "valueForKeyPath:",
                             reinterpret_cast<void*>(imp_NSObject_valueForKeyPath));
    objc_add_instance_method(nsObj, "addObserver:forKeyPath:options:context:",
                             reinterpret_cast<void*>(imp_NSObject_addObserver));
    objc_add_instance_method(nsObj, "removeObserver:forKeyPath:",
                             reinterpret_cast<void*>(imp_NSObject_removeObserver));
    objc_add_instance_method(nsObj, "removeObserver:forKeyPath:context:",
                             reinterpret_cast<void*>(imp_NSObject_removeObserverContext));

    // NSString +stringWithFormat: / -initWithFormat: / -description
    g_nsstring_cls = objc_register_builtin_class("NSString", nsObj);
#if defined(__aarch64__)
    objc_add_class_method(g_nsstring_cls, "stringWithFormat:",
                          reinterpret_cast<void*>(bir_nsstring_stringWithFormat_naked));
    objc_add_instance_method(g_nsstring_cls, "initWithFormat:",
                             reinterpret_cast<void*>(bir_nsstring_initWithFormat_naked));
#else
    objc_add_class_method(g_nsstring_cls, "stringWithFormat:",
                          reinterpret_cast<void*>(imp_NSString_stringWithFormat));
    objc_add_instance_method(g_nsstring_cls, "initWithFormat:",
                             reinterpret_cast<void*>(imp_NSString_initWithFormat));
#endif
    objc_add_instance_method(g_nsstring_cls, "initWithFormat:arguments:",
                             reinterpret_cast<void*>(imp_NSString_initWithFormatArguments));
    objc_add_instance_method(g_nsstring_cls, "description",
                             reinterpret_cast<void*>(imp_NSString_description));

    // NSMutableString（NSString 子类）
    g_nsmutablestring_cls = objc_register_builtin_class("NSMutableString", g_nsstring_cls);
    objc_add_class_method(g_nsmutablestring_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSMutableString_alloc));
    objc_add_class_method(g_nsmutablestring_cls, "new",
                          reinterpret_cast<void*>(imp_NSMutableString_alloc));
    objc_add_class_method(g_nsmutablestring_cls, "string",
                          reinterpret_cast<void*>(imp_NSMutableString_string));
    objc_add_class_method(g_nsmutablestring_cls, "stringWithCapacity:",
                          reinterpret_cast<void*>(imp_NSMutableString_stringWithCapacity));
    objc_add_class_method(g_nsmutablestring_cls, "stringWithString:",
                          reinterpret_cast<void*>(imp_NSMutableString_stringWithString));
    objc_add_class_method(g_nsmutablestring_cls, "stringWithUTF8String:",
                          reinterpret_cast<void*>(imp_NSMutableString_stringWithUTF8));
    objc_add_instance_method(g_nsmutablestring_cls, "initWithCapacity:",
                             reinterpret_cast<void*>(imp_NSMutableString_initWithCapacity));
    objc_add_instance_method(g_nsmutablestring_cls, "initWithString:",
                             reinterpret_cast<void*>(imp_NSMutableString_initWithString));
    objc_add_instance_method(g_nsmutablestring_cls, "appendString:",
                             reinterpret_cast<void*>(imp_NSMutableString_appendString));
    objc_add_instance_method(g_nsmutablestring_cls, "setString:",
                             reinterpret_cast<void*>(imp_NSMutableString_setString));
    objc_add_instance_method(g_nsmutablestring_cls, "deleteCharactersInRange:",
                             reinterpret_cast<void*>(imp_NSMutableString_deleteCharactersInRange));
    objc_add_instance_method(g_nsmutablestring_cls, "replaceCharactersInRange:withString:",
                             reinterpret_cast<void*>(imp_NSMutableString_replaceCharactersInRange));
    objc_add_instance_method(g_nsmutablestring_cls, "insertString:atIndex:",
                             reinterpret_cast<void*>(imp_NSMutableString_insertStringAtIndex));
#if defined(__aarch64__)
    objc_add_instance_method(g_nsmutablestring_cls, "appendFormat:",
                             reinterpret_cast<void*>(bir_nsmutablestring_appendFormat_naked));
#else
    objc_add_instance_method(g_nsmutablestring_cls, "appendFormat:",
                             reinterpret_cast<void*>(imp_NSMutableString_appendFormat));
#endif

    // NSIndexPath
    g_indexpath_cls = objc_register_builtin_class("NSIndexPath", nsObj);
    objc_add_class_method(g_indexpath_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSIndexPath_alloc));
    objc_add_class_method(g_indexpath_cls, "new",
                          reinterpret_cast<void*>(imp_NSIndexPath_alloc));
    objc_add_class_method(g_indexpath_cls, "indexPathForRow:inSection:",
                          reinterpret_cast<void*>(imp_NSIndexPath_forRowInSection));
    objc_add_class_method(g_indexpath_cls, "indexPathForItem:inSection:",
                          reinterpret_cast<void*>(imp_NSIndexPath_forRowInSection));
    objc_add_instance_method(g_indexpath_cls, "row",
                             reinterpret_cast<void*>(imp_NSIndexPath_row));
    objc_add_instance_method(g_indexpath_cls, "section",
                             reinterpret_cast<void*>(imp_NSIndexPath_section));
    objc_add_instance_method(g_indexpath_cls, "item",
                             reinterpret_cast<void*>(imp_NSIndexPath_row));
    objc_add_instance_method(g_indexpath_cls, "isEqual:",
                             reinterpret_cast<void*>(imp_NSIndexPath_isEqual));

    // NSUUID
    g_uuid_cls = objc_register_builtin_class("NSUUID", nsObj);
    objc_add_class_method(g_uuid_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSUUID_alloc));
    objc_add_class_method(g_uuid_cls, "new",
                          reinterpret_cast<void*>(imp_NSUUID_alloc));
    objc_add_class_method(g_uuid_cls, "UUID",
                          reinterpret_cast<void*>(imp_NSUUID_UUID));
    objc_add_instance_method(g_uuid_cls, "init",
                             reinterpret_cast<void*>(imp_NSUUID_init));
    objc_add_instance_method(g_uuid_cls, "initWithUUIDString:",
                             reinterpret_cast<void*>(imp_NSUUID_initWithUUIDString));
    objc_add_instance_method(g_uuid_cls, "UUIDString",
                             reinterpret_cast<void*>(imp_NSUUID_UUIDString));
    objc_add_instance_method(g_uuid_cls, "getUUIDBytes:",
                             reinterpret_cast<void*>(imp_NSUUID_getUUIDBytes));
    objc_add_instance_method(g_uuid_cls, "isEqual:",
                             reinterpret_cast<void*>(imp_NSUUID_isEqual));
}

} // namespace bir
