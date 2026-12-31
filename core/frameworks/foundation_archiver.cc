// Foundation Archiver / Base64 / URLComponents 洁净室实现：
// - NSData RFC 4648 Base64（-base64EncodedStringWithOptions: / -initWithBase64EncodedString:options:）
// - NSKeyedArchiver / NSKeyedUnarchiver（洁净室二进制标签格式 "BIRA01" 递归归档与实例键值编码）
// - NSURLQueryItem / NSURLComponents（RFC 3986 解析、百分号编解码、queryItems 往返与 NSURL 重建）
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {

// 与 foundation.cc 保持严格一致的对象内存布局
struct BirArrayObj  { ObjcObject hdr; std::vector<void*> items; };
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };

namespace {

// 内部 kind 标识（仅用于安全区分本模块 new 分配的完整 C++ 对象）
constexpr uint32_t kKindBirData          = 6u;
constexpr uint32_t kKindKeyedArchiver    = 7u;
constexpr uint32_t kKindKeyedUnarchiver  = 8u;
constexpr uint32_t kKindUrlQueryItem     = 9u;
constexpr uint32_t kKindUrlComponents    = 10u;

// NSData Base64 选项常量（对齐 Apple Foundation 位定义）
constexpr uint64_t kB64OptLine64         = 1ull << 0;
constexpr uint64_t kB64OptLine76         = 1ull << 1;
constexpr uint64_t kB64OptEndCR          = 1ull << 4;
constexpr uint64_t kB64OptEndLF          = 1ull << 5;
constexpr uint64_t kB64DecIgnoreUnknown  = 1ull << 0;

// "BIRA01" 二进制归档协议常量
constexpr char   kArchiveMagic[6]        = {'B', 'I', 'R', 'A', '0', '1'};
constexpr size_t kArchiveMagicLen        = 6u;
constexpr int    kArchiveMaxDepth        = 64;
constexpr size_t kArchiveMaxContainerCnt = 1u << 20;

constexpr uint8_t kArchiveTagNull        = 0x00u;
constexpr uint8_t kArchiveTagString      = 0x01u;
constexpr uint8_t kArchiveTagNumber      = 0x02u;
constexpr uint8_t kArchiveTagData        = 0x03u;
constexpr uint8_t kArchiveTagArray       = 0x04u;
constexpr uint8_t kArchiveTagDict        = 0x05u;
constexpr uint8_t kArchiveTagInt64       = 0x06u;

struct BirKeyedArchiverObj {
    ObjcObject hdr;
    bool requiring_secure_coding = false;
    bool finished = false;
    std::unordered_map<std::string, std::vector<uint8_t>> encoded_entries;
    std::vector<uint8_t> encoded_bytes;
};

struct BirKeyedUnarchiverObj {
    ObjcObject hdr;
    bool valid = false;
    void* root_obj = nullptr;
    std::unordered_map<std::string, void*> keyed_objects;
    std::unordered_map<std::string, int64_t> keyed_int64s;
};

struct BirUrlQueryItemObj {
    ObjcObject hdr;
    std::string name;
    bool has_value = false;
    std::string value;
};

struct BirUrlComponentsObj {
    ObjcObject hdr;
    bool has_scheme = false;
    std::string scheme;
    bool has_user = false;
    std::string user;
    bool has_password = false;
    std::string password;
    bool has_host = false;
    std::string host;
    bool has_port = false;
    int32_t port = 0;
    std::string path;
    bool has_query = false;
    std::string percent_encoded_query;
    bool has_fragment = false;
    std::string fragment;
};

static_assert(sizeof(BirKeyedArchiverObj) >= sizeof(ObjcObject),
              "BirKeyedArchiverObj must begin with ObjcObject");
static_assert(sizeof(BirKeyedUnarchiverObj) >= sizeof(ObjcObject),
              "BirKeyedUnarchiverObj must begin with ObjcObject");
static_assert(sizeof(BirUrlQueryItemObj) >= sizeof(ObjcObject),
              "BirUrlQueryItemObj must begin with ObjcObject");
static_assert(sizeof(BirUrlComponentsObj) >= sizeof(ObjcObject),
              "BirUrlComponentsObj must begin with ObjcObject");

ObjcClass* g_coder_cls = nullptr;
ObjcClass* g_archiver_cls = nullptr;
ObjcClass* g_unarchiver_cls = nullptr;
ObjcClass* g_query_item_cls = nullptr;
ObjcClass* g_url_comp_cls = nullptr;

// ---- 通用 ObjC 运行时辅助 ----

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

bool obj_is_kind_of_class(const void* obj, const ObjcClass* target) {
    if (!obj || !target) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c == target) return true;
    }
    return false;
}

bool obj_has_class_name(const void* obj, const char* name) {
    if (!obj || !name) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == name) return true;
    }
    return false;
}

void* make_nsstr(const std::string& s) {
    ObjcClass* cls = get_cls("NSString");
    if (!cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = s;
    return o;
}

void* make_nsnum(double v) {
    ObjcClass* cls = get_cls("NSNumber");
    if (!cls) return nullptr;
    auto* n = new BirNumberObj();
    n->hdr.isa = cls;
    n->hdr.refcount = 1;
    n->val = v;
    return n;
}

BirDataObj* make_nsdata(std::vector<uint8_t> bytes) {
    ObjcClass* cls = get_cls("NSData");
    auto* d = new BirDataObj();
    d->hdr.isa = cls;
    d->hdr.refcount = 1;
    d->hdr.kind = kKindBirData;
    d->bytes = std::move(bytes);
    return d;
}

BirArrayObj* make_nsarray(bool mut_cls) {
    auto* a = new BirArrayObj();
    ObjcClass* cls = get_cls(mut_cls ? "NSMutableArray" : "NSArray");
    if (!cls) cls = get_cls(mut_cls ? "NSArray" : "NSMutableArray");
    a->hdr.isa = cls;
    a->hdr.refcount = 1;
    a->hdr.kind = 4u;
    return a;
}

BirDictObj* make_nsdict(bool mut_cls) {
    auto* d = new BirDictObj();
    ObjcClass* cls = get_cls(mut_cls ? "NSMutableDictionary" : "NSDictionary");
    if (!cls) cls = get_cls(mut_cls ? "NSDictionary" : "NSMutableDictionary");
    d->hdr.isa = cls;
    d->hdr.refcount = 1;
    d->hdr.kind = 5u;
    return d;
}

void* make_nserror(const char* domain, int64_t code) {
    ObjcClass* err_cls = get_cls("NSError");
    if (!err_cls) return nullptr;
    void* imp = bir_objc_lookup_imp(err_cls, "errorWithDomain:code:userInfo:");
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*, void*, int64_t, void*)>(imp)(
        err_cls,
        "errorWithDomain:code:userInfo:",
        make_nsstr(domain ? domain : "NSCocoaErrorDomain"),
        code,
        nullptr);
}

void set_out_error(void** out_err, const char* domain, int64_t code) {
    if (out_err) *out_err = make_nserror(domain, code);
}

void clear_out_error(void** out_err) {
    if (out_err) *out_err = nullptr;
}

bool extract_nsdata_bytes(void* ns_data, const uint8_t*& out_ptr, size_t& out_len) {
    out_ptr = nullptr;
    out_len = 0;
    if (!ns_data) return false;
    void* len_imp = bir_objc_lookup_imp(ns_data, "length");
    void* bytes_imp = bir_objc_lookup_imp(ns_data, "bytes");
    if (len_imp && bytes_imp) {
        out_len = static_cast<size_t>(
            reinterpret_cast<uint64_t (*)(void*, const char*)>(len_imp)(ns_data, "length"));
        out_ptr = static_cast<const uint8_t*>(
            reinterpret_cast<const void* (*)(void*, const char*)>(bytes_imp)(ns_data, "bytes"));
        return true;
    }
    const auto* bd = static_cast<const BirDataObj*>(ns_data);
    out_ptr = bd->bytes.data();
    out_len = bd->bytes.size();
    return true;
}

std::string extract_nsstring_text(const void* obj) {
    if (!obj) return "";
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1u && (!h->isa || h->isa->name != "NSConstantString")) {
        return static_cast<const BirStringObj*>(obj)->text;
    }
    const char* cs = nsstring_to_cstr(obj);
    return cs ? std::string(cs) : std::string();
}

// ============================================================================
// Part 1: NSData RFC 4648 Base64 编解码
// ============================================================================

constexpr char kBase64Alphabet[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int base64_char_value(unsigned char ch) {
    if (ch >= 'A' && ch <= 'Z') return static_cast<int>(ch - 'A');
    if (ch >= 'a' && ch <= 'z') return static_cast<int>(ch - 'a') + 26;
    if (ch >= '0' && ch <= '9') return static_cast<int>(ch - '0') + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

bool is_ascii_whitespace(unsigned char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

std::string base64_encode_rfc4648(const uint8_t* data, size_t len, uint64_t options) {
    if (!data || len == 0) return "";

    const size_t encoded_len = ((len + 2u) / 3u) * 4u;
    std::string raw;
    raw.reserve(encoded_len);

    size_t i = 0;
    while (i + 3u <= len) {
        const uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) |
                                (static_cast<uint32_t>(data[i + 1u]) << 8) |
                                static_cast<uint32_t>(data[i + 2u]);
        raw.push_back(kBase64Alphabet[(triple >> 18) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[(triple >> 12) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[(triple >> 6) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[triple & 0x3Fu]);
        i += 3u;
    }

    const size_t rem = len - i;
    if (rem == 1u) {
        const uint32_t triple = static_cast<uint32_t>(data[i]) << 16;
        raw.push_back(kBase64Alphabet[(triple >> 18) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[(triple >> 12) & 0x3Fu]);
        raw.push_back('=');
        raw.push_back('=');
    } else if (rem == 2u) {
        const uint32_t triple = (static_cast<uint32_t>(data[i]) << 16) |
                                (static_cast<uint32_t>(data[i + 1u]) << 8);
        raw.push_back(kBase64Alphabet[(triple >> 18) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[(triple >> 12) & 0x3Fu]);
        raw.push_back(kBase64Alphabet[(triple >> 6) & 0x3Fu]);
        raw.push_back('=');
    }

    size_t line_len = 0;
    if (options & kB64OptLine64) {
        line_len = 64u;
    } else if (options & kB64OptLine76) {
        line_len = 76u;
    }
    if (line_len == 0 || raw.size() <= line_len) {
        return raw;
    }

    const bool want_cr = (options & kB64OptEndCR) != 0;
    const bool want_lf = (options & kB64OptEndLF) != 0;
    const char* eol = "\r\n";
    if (want_cr && !want_lf) eol = "\r";
    else if (!want_cr && want_lf) eol = "\n";

    std::string wrapped;
    wrapped.reserve(raw.size() + (raw.size() / line_len) * 2u);
    for (size_t pos = 0; pos < raw.size(); pos += line_len) {
        if (pos > 0) wrapped += eol;
        const size_t chunk = std::min(line_len, raw.size() - pos);
        wrapped.append(raw, pos, chunk);
    }
    return wrapped;
}

bool base64_decode_rfc4648(const char* str, size_t len, uint64_t options, std::vector<uint8_t>& out) {
    out.clear();
    if (!str) return false;

    const bool ignore_unknown = (options & kB64DecIgnoreUnknown) != 0;
    std::string clean;
    clean.reserve(len);

    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(str[i]);
        if (is_ascii_whitespace(ch)) continue;
        if (base64_char_value(ch) >= 0 || ch == '=') {
            clean.push_back(static_cast<char>(ch));
        } else if (ignore_unknown) {
            continue;
        } else {
            return false;
        }
    }

    if (clean.empty()) return true;

    const size_t n = clean.size();
    if ((n % 4u) == 1u) return false;
    if (!ignore_unknown && (n % 4u) != 0u) return false;

    // 仅允许 '=' 出现在末尾 1 或 2 位，且不得在中间出现
    size_t pad_count = 0;
    for (size_t i = 0; i < n; ++i) {
        if (clean[i] == '=') {
            if (i < n - 2u) return false;
            if (i == n - 2u && clean[n - 1u] != '=') return false;
            ++pad_count;
        }
    }
    if (pad_count > 2u) return false;
    if (pad_count > 0u && (n % 4u) != 0u) return false;

    out.reserve((n / 4u) * 3u + 3u);

    size_t pos = 0;
    while (pos + 4u <= n) {
        const int v0 = base64_char_value(static_cast<unsigned char>(clean[pos]));
        const int v1 = base64_char_value(static_cast<unsigned char>(clean[pos + 1u]));
        if (v0 < 0 || v1 < 0) return false;

        const bool p2 = (clean[pos + 2u] == '=');
        const bool p3 = (clean[pos + 3u] == '=');
        const int v2 = p2 ? 0 : base64_char_value(static_cast<unsigned char>(clean[pos + 2u]));
        const int v3 = p3 ? 0 : base64_char_value(static_cast<unsigned char>(clean[pos + 3u]));
        if ((!p2 && v2 < 0) || (!p3 && v3 < 0)) return false;

        out.push_back(static_cast<uint8_t>((v0 << 2) | (v1 >> 4)));
        if (!p2) {
            out.push_back(static_cast<uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
        }
        if (!p3) {
            out.push_back(static_cast<uint8_t>(((v2 & 0x03) << 6) | v3));
        }
        pos += 4u;
    }

    const size_t rem = n - pos;
    if (rem == 2u) {
        const int v0 = base64_char_value(static_cast<unsigned char>(clean[pos]));
        const int v1 = base64_char_value(static_cast<unsigned char>(clean[pos + 1u]));
        if (v0 < 0 || v1 < 0) return false;
        out.push_back(static_cast<uint8_t>((v0 << 2) | (v1 >> 4)));
    } else if (rem == 3u) {
        const int v0 = base64_char_value(static_cast<unsigned char>(clean[pos]));
        const int v1 = base64_char_value(static_cast<unsigned char>(clean[pos + 1u]));
        const int v2 = base64_char_value(static_cast<unsigned char>(clean[pos + 2u]));
        if (v0 < 0 || v1 < 0 || v2 < 0) return false;
        out.push_back(static_cast<uint8_t>((v0 << 2) | (v1 >> 4)));
        out.push_back(static_cast<uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
    }

    return true;
}

void* imp_NSData_alloc(void* cls, const char*) {
    auto* d = new BirDataObj();
    d->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : get_cls("NSData");
    d->hdr.refcount = 1;
    d->hdr.kind = kKindBirData;
    return d;
}

void* imp_NSData_data(void* cls, const char*) {
    return imp_NSData_alloc(cls, "alloc");
}

void* imp_NSData_base64EncodedStringWithOptions(void* self, const char*, uint64_t options) {
    if (!self) return nullptr;
    const auto* d = static_cast<const BirDataObj*>(self);
    return make_nsstr(base64_encode_rfc4648(d->bytes.data(), d->bytes.size(), options));
}

void* imp_NSData_base64EncodedDataWithOptions(void* self, const char*, uint64_t options) {
    if (!self) return nullptr;
    const auto* d = static_cast<const BirDataObj*>(self);
    std::string b64 = base64_encode_rfc4648(d->bytes.data(), d->bytes.size(), options);
    std::vector<uint8_t> out(b64.begin(), b64.end());
    return make_nsdata(std::move(out));
}

void* imp_NSData_initWithBase64EncodedStringOptions(void* self, const char*, void* ns_str, uint64_t options) {
    if (!ns_str) return nullptr;
    std::string text = extract_nsstring_text(ns_str);
    std::vector<uint8_t> decoded;
    if (!base64_decode_rfc4648(text.data(), text.size(), options, decoded)) {
        return nullptr;
    }
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindBirData) {
        auto* d = static_cast<BirDataObj*>(self);
        d->bytes = std::move(decoded);
        return d;
    }
    auto* d = make_nsdata(std::move(decoded));
    if (self && static_cast<const ObjcObject*>(self)->isa) {
        d->hdr.isa = static_cast<const ObjcObject*>(self)->isa;
    }
    return d;
}

void* imp_NSData_initWithBase64EncodedDataOptions(void* self, const char*, void* ns_b64_data, uint64_t options) {
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    if (!extract_nsdata_bytes(ns_b64_data, ptr, len)) return nullptr;
    std::vector<uint8_t> decoded;
    if (!base64_decode_rfc4648(reinterpret_cast<const char*>(ptr ? ptr : reinterpret_cast<const uint8_t*>("")),
                               len, options, decoded)) {
        return nullptr;
    }
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindBirData) {
        auto* d = static_cast<BirDataObj*>(self);
        d->bytes = std::move(decoded);
        return d;
    }
    auto* d = make_nsdata(std::move(decoded));
    if (self && static_cast<const ObjcObject*>(self)->isa) {
        d->hdr.isa = static_cast<const ObjcObject*>(self)->isa;
    }
    return d;
}

int imp_NSData_isEqualToData(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    const uint8_t* p1 = nullptr;
    size_t n1 = 0;
    const uint8_t* p2 = nullptr;
    size_t n2 = 0;
    if (!extract_nsdata_bytes(self, p1, n1) || !extract_nsdata_bytes(other, p2, n2)) return 0;
    if (n1 != n2) return 0;
    if (n1 == 0) return 1;
    return (p1 && p2 && memcmp(p1, p2, n1) == 0) ? 1 : 0;
}

// ============================================================================
// Part 2: NSKeyedArchiver & NSKeyedUnarchiver ("BIRA01" 二进制标签归档)
// ============================================================================

void write_u32_le(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void write_u64_le(std::vector<uint8_t>& buf, uint64_t v) {
    for (int shift = 0; shift < 64; shift += 8) {
        buf.push_back(static_cast<uint8_t>((v >> shift) & 0xFFu));
    }
}

void write_string_payload(std::vector<uint8_t>& buf, const std::string& s) {
    write_u32_le(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

bool read_u8(const uint8_t* data, size_t len, size_t& pos, uint8_t& out) {
    if (pos + 1u > len) return false;
    out = data[pos++];
    return true;
}

bool read_u32_le(const uint8_t* data, size_t len, size_t& pos, uint32_t& out) {
    if (pos + 4u > len) return false;
    out = static_cast<uint32_t>(data[pos]) |
          (static_cast<uint32_t>(data[pos + 1u]) << 8) |
          (static_cast<uint32_t>(data[pos + 2u]) << 16) |
          (static_cast<uint32_t>(data[pos + 3u]) << 24);
    pos += 4u;
    return true;
}

bool read_u64_le(const uint8_t* data, size_t len, size_t& pos, uint64_t& out) {
    if (pos + 8u > len) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(data[pos + static_cast<size_t>(i)]) << (i * 8);
    }
    pos += 8u;
    out = v;
    return true;
}

bool read_string_payload(const uint8_t* data, size_t len, size_t& pos, std::string& out) {
    uint32_t slen = 0;
    if (!read_u32_le(data, len, pos, slen)) return false;
    if (static_cast<size_t>(slen) > len - pos) return false;
    out.assign(reinterpret_cast<const char*>(data + pos), slen);
    pos += slen;
    return true;
}

bool archive_encode_value(void* obj, std::vector<uint8_t>& out, int depth) {
    if (depth > kArchiveMaxDepth) return false;
    if (!obj) {
        out.push_back(kArchiveTagNull);
        return true;
    }

    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1u ||
        obj_has_class_name(obj, "NSString") ||
        obj_has_class_name(obj, "NSConstantString") ||
        obj_has_class_name(obj, "NSMutableString")) {
        out.push_back(kArchiveTagString);
        write_string_payload(out, extract_nsstring_text(obj));
        return true;
    }

    if (obj_has_class_name(obj, "NSNumber")) {
        out.push_back(kArchiveTagNumber);
        const double val = static_cast<const BirNumberObj*>(obj)->val;
        uint64_t bits = 0;
        std::memcpy(&bits, &val, sizeof(bits));
        write_u64_le(out, bits);
        return true;
    }

    if (h->kind == kKindBirData ||
        obj_has_class_name(obj, "NSData") ||
        obj_has_class_name(obj, "NSMutableData")) {
        const uint8_t* ptr = nullptr;
        size_t len = 0;
        if (!extract_nsdata_bytes(obj, ptr, len)) return false;
        if (len > 0xFFFFFFFFu) return false;
        out.push_back(kArchiveTagData);
        write_u32_le(out, static_cast<uint32_t>(len));
        if (ptr && len > 0) {
            out.insert(out.end(), ptr, ptr + len);
        }
        return true;
    }

    if (h->kind == 4u ||
        obj_has_class_name(obj, "NSArray") ||
        obj_has_class_name(obj, "NSMutableArray")) {
        const auto& items = static_cast<const BirArrayObj*>(obj)->items;
        if (items.size() > kArchiveMaxContainerCnt) return false;
        out.push_back(kArchiveTagArray);
        write_u32_le(out, static_cast<uint32_t>(items.size()));
        for (void* item : items) {
            if (!archive_encode_value(item, out, depth + 1)) return false;
        }
        return true;
    }

    if (h->kind == 5u ||
        obj_has_class_name(obj, "NSDictionary") ||
        obj_has_class_name(obj, "NSMutableDictionary")) {
        const auto& kv = static_cast<const BirDictObj*>(obj)->kv;
        if (kv.size() > kArchiveMaxContainerCnt) return false;
        std::vector<std::string> keys;
        keys.reserve(kv.size());
        for (const auto& pair : kv) keys.push_back(pair.first);
        std::sort(keys.begin(), keys.end());

        out.push_back(kArchiveTagDict);
        write_u32_le(out, static_cast<uint32_t>(keys.size()));
        for (const auto& key : keys) {
            write_string_payload(out, key);
            auto it = kv.find(key);
            void* val = (it != kv.end()) ? it->second : nullptr;
            if (!archive_encode_value(val, out, depth + 1)) return false;
        }
        return true;
    }

    out.push_back(kArchiveTagNull);
    return true;
}

bool archive_decode_value(const uint8_t* data, size_t len, size_t& pos,
                          void*& out_obj, bool* out_has_int64, int64_t* out_int64, int depth) {
    out_obj = nullptr;
    if (out_has_int64) *out_has_int64 = false;
    if (depth > kArchiveMaxDepth) return false;

    uint8_t tag = 0;
    if (!read_u8(data, len, pos, tag)) return false;

    switch (tag) {
        case kArchiveTagNull:
            out_obj = nullptr;
            return true;

        case kArchiveTagString: {
            std::string s;
            if (!read_string_payload(data, len, pos, s)) return false;
            out_obj = make_nsstr(s);
            return out_obj != nullptr;
        }

        case kArchiveTagNumber: {
            uint64_t bits = 0;
            if (!read_u64_le(data, len, pos, bits)) return false;
            double v = 0.0;
            std::memcpy(&v, &bits, sizeof(v));
            out_obj = make_nsnum(v);
            return out_obj != nullptr;
        }

        case kArchiveTagInt64: {
            uint64_t raw = 0;
            if (!read_u64_le(data, len, pos, raw)) return false;
            int64_t signed_val = 0;
            std::memcpy(&signed_val, &raw, sizeof(signed_val));
            if (out_has_int64) *out_has_int64 = true;
            if (out_int64) *out_int64 = signed_val;
            out_obj = make_nsnum(static_cast<double>(signed_val));
            return out_obj != nullptr;
        }

        case kArchiveTagData: {
            uint32_t dlen = 0;
            if (!read_u32_le(data, len, pos, dlen)) return false;
            if (static_cast<size_t>(dlen) > len - pos) return false;
            std::vector<uint8_t> bytes;
            if (dlen > 0) {
                bytes.assign(data + pos, data + pos + dlen);
                pos += dlen;
            }
            out_obj = make_nsdata(std::move(bytes));
            return out_obj != nullptr;
        }

        case kArchiveTagArray: {
            uint32_t cnt = 0;
            if (!read_u32_le(data, len, pos, cnt)) return false;
            if (cnt > kArchiveMaxContainerCnt || static_cast<size_t>(cnt) > len - pos) return false;
            auto* arr = make_nsarray(true);
            arr->items.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                void* elem = nullptr;
                if (!archive_decode_value(data, len, pos, elem, nullptr, nullptr, depth + 1)) {
                    delete arr;
                    return false;
                }
                arr->items.push_back(elem);
            }
            out_obj = arr;
            return true;
        }

        case kArchiveTagDict: {
            uint32_t cnt = 0;
            if (!read_u32_le(data, len, pos, cnt)) return false;
            if (cnt > kArchiveMaxContainerCnt || static_cast<size_t>(cnt) > len - pos) return false;
            auto* dict = make_nsdict(true);
            for (uint32_t i = 0; i < cnt; ++i) {
                std::string key;
                if (!read_string_payload(data, len, pos, key)) {
                    delete dict;
                    return false;
                }
                void* val = nullptr;
                if (!archive_decode_value(data, len, pos, val, nullptr, nullptr, depth + 1)) {
                    delete dict;
                    return false;
                }
                dict->kv[std::move(key)] = val;
            }
            out_obj = dict;
            return true;
        }

        default:
            return false;
    }
}

void finalize_keyed_archiver(BirKeyedArchiverObj* arch) {
    if (!arch) return;
    arch->encoded_bytes.clear();
    arch->encoded_bytes.insert(arch->encoded_bytes.end(), kArchiveMagic, kArchiveMagic + kArchiveMagicLen);

    std::vector<std::string> keys;
    keys.reserve(arch->encoded_entries.size());
    for (const auto& pair : arch->encoded_entries) keys.push_back(pair.first);
    std::sort(keys.begin(), keys.end());

    arch->encoded_bytes.push_back(kArchiveTagDict);
    write_u32_le(arch->encoded_bytes, static_cast<uint32_t>(keys.size()));
    for (const auto& key : keys) {
        write_string_payload(arch->encoded_bytes, key);
        const auto& val_bytes = arch->encoded_entries[key];
        arch->encoded_bytes.insert(arch->encoded_bytes.end(), val_bytes.begin(), val_bytes.end());
    }
    arch->finished = true;
}

// ---- NSKeyedArchiver IMPs ----

void* imp_Archiver_alloc(void* cls, const char*) {
    auto* a = new BirKeyedArchiverObj();
    a->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_archiver_cls;
    a->hdr.refcount = 1;
    a->hdr.kind = kKindKeyedArchiver;
    return a;
}

void* imp_Archiver_init(void* self, const char*) {
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindKeyedArchiver) {
        return self;
    }
    return imp_Archiver_alloc(g_archiver_cls, "alloc");
}

void* imp_Archiver_initRequiringSecureCoding(void* self, const char*, int req_secure) {
    auto* a = static_cast<BirKeyedArchiverObj*>(imp_Archiver_init(self, "init"));
    if (a) a->requiring_secure_coding = (req_secure != 0);
    return a;
}

void* imp_Archiver_archivedDataWithRootObject(void*, const char*,
                                              void* root_obj, int /*req_secure*/, void** out_err) {
    clear_out_error(out_err);
    std::vector<uint8_t> buf;
    buf.reserve(64u);
    buf.insert(buf.end(), kArchiveMagic, kArchiveMagic + kArchiveMagicLen);
    if (!archive_encode_value(root_obj, buf, 0)) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4866);
        return nullptr;
    }
    return make_nsdata(std::move(buf));
}

void* imp_Archiver_archivedDataWithRootObjectLegacy(void* cls, const char* sel, void* root_obj) {
    return imp_Archiver_archivedDataWithRootObject(cls, sel, root_obj, 0, nullptr);
}

void imp_Archiver_encodeObjectForKey(void* self, const char*, void* obj, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return;
    auto* arch = static_cast<BirKeyedArchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    std::vector<uint8_t> val_bytes;
    if (!archive_encode_value(obj, val_bytes, 0)) return;
    arch->encoded_entries[std::move(key)] = std::move(val_bytes);
    arch->finished = false;
}

void imp_Archiver_encodeIntForKey(void* self, const char*, int32_t val, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return;
    auto* arch = static_cast<BirKeyedArchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    std::vector<uint8_t> val_bytes;
    val_bytes.push_back(kArchiveTagInt64);
    const int64_t v64 = static_cast<int64_t>(val);
    uint64_t raw = 0;
    std::memcpy(&raw, &v64, sizeof(raw));
    write_u64_le(val_bytes, raw);
    arch->encoded_entries[std::move(key)] = std::move(val_bytes);
    arch->finished = false;
}

void imp_Archiver_encodeInt64ForKey(void* self, const char*, int64_t val, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return;
    auto* arch = static_cast<BirKeyedArchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    std::vector<uint8_t> val_bytes;
    val_bytes.push_back(kArchiveTagInt64);
    uint64_t raw = 0;
    std::memcpy(&raw, &val, sizeof(raw));
    write_u64_le(val_bytes, raw);
    arch->encoded_entries[std::move(key)] = std::move(val_bytes);
    arch->finished = false;
}

void imp_Archiver_encodeDoubleForKey(void* self, const char*, double val, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return;
    auto* arch = static_cast<BirKeyedArchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    std::vector<uint8_t> val_bytes;
    val_bytes.push_back(kArchiveTagNumber);
    uint64_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    write_u64_le(val_bytes, bits);
    arch->encoded_entries[std::move(key)] = std::move(val_bytes);
    arch->finished = false;
}

void imp_Archiver_encodeBoolForKey(void* self, const char* sel, int val, void* ns_key) {
    imp_Archiver_encodeIntForKey(self, sel, val ? 1 : 0, ns_key);
}

void imp_Archiver_finishEncoding(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return;
    finalize_keyed_archiver(static_cast<BirKeyedArchiverObj*>(self));
}

void* imp_Archiver_encodedData(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindKeyedArchiver) return nullptr;
    auto* arch = static_cast<BirKeyedArchiverObj*>(self);
    if (!arch->finished) {
        finalize_keyed_archiver(arch);
    }
    return make_nsdata(arch->encoded_bytes);
}

int imp_Coder_allowsKeyedCoding(void*, const char*) { return 1; }

// ---- NSKeyedUnarchiver IMPs ----

void* imp_Unarchiver_alloc(void* cls, const char*) {
    auto* u = new BirKeyedUnarchiverObj();
    u->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_unarchiver_cls;
    u->hdr.refcount = 1;
    u->hdr.kind = kKindKeyedUnarchiver;
    return u;
}

void* imp_Unarchiver_init(void* self, const char*) {
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindKeyedUnarchiver) {
        return self;
    }
    return imp_Unarchiver_alloc(g_unarchiver_cls, "alloc");
}

bool populate_unarchiver_from_bytes(BirKeyedUnarchiverObj* u, const uint8_t* ptr, size_t len) {
    if (!u || !ptr || len < kArchiveMagicLen) return false;
    if (memcmp(ptr, kArchiveMagic, kArchiveMagicLen) != 0) return false;

    u->valid = false;
    u->root_obj = nullptr;
    u->keyed_objects.clear();
    u->keyed_int64s.clear();

    size_t pos = kArchiveMagicLen;
    if (pos >= len) return false;

    // 若根标签为字典，直接按顶层键值表解码并保留 int64 精确值
    if (ptr[pos] == kArchiveTagDict) {
        ++pos;
        uint32_t cnt = 0;
        if (!read_u32_le(ptr, len, pos, cnt)) return false;
        if (cnt > kArchiveMaxContainerCnt || static_cast<size_t>(cnt) > len - pos) return false;
        auto* root_dict = make_nsdict(true);
        for (uint32_t i = 0; i < cnt; ++i) {
            std::string key;
            if (!read_string_payload(ptr, len, pos, key)) {
                delete root_dict;
                return false;
            }
            void* val = nullptr;
            bool has_i64 = false;
            int64_t i64_val = 0;
            if (!archive_decode_value(ptr, len, pos, val, &has_i64, &i64_val, 1)) {
                delete root_dict;
                return false;
            }
            root_dict->kv[key] = val;
            u->keyed_objects[key] = val;
            if (has_i64) u->keyed_int64s[key] = i64_val;
        }
        if (pos != len) {
            delete root_dict;
            return false;
        }
        u->root_obj = root_dict;
        u->valid = true;
        return true;
    }

    void* root_val = nullptr;
    bool has_i64 = false;
    int64_t i64_val = 0;
    if (!archive_decode_value(ptr, len, pos, root_val, &has_i64, &i64_val, 0) || pos != len) {
        return false;
    }
    u->root_obj = root_val;
    u->keyed_objects["root"] = root_val;
    if (has_i64) u->keyed_int64s["root"] = i64_val;
    u->valid = true;
    return true;
}

void* imp_Unarchiver_initForReadingFromDataError(void* self, const char*, void* ns_data, void** out_err) {
    clear_out_error(out_err);
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    if (!extract_nsdata_bytes(ns_data, ptr, len) || !ptr || len < kArchiveMagicLen) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }

    auto* u = static_cast<BirKeyedUnarchiverObj*>(imp_Unarchiver_init(self, "init"));
    if (!populate_unarchiver_from_bytes(u, ptr, len)) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }
    return u;
}

void* imp_Unarchiver_initForReadingWithData(void* self, const char* sel, void* ns_data) {
    return imp_Unarchiver_initForReadingFromDataError(self, sel, ns_data, nullptr);
}

void* imp_Unarchiver_unarchivedObjectOfClass(void*, const char*,
                                             void* expected_cls, void* ns_data, void** out_err) {
    clear_out_error(out_err);
    const uint8_t* ptr = nullptr;
    size_t len = 0;
    if (!extract_nsdata_bytes(ns_data, ptr, len) || !ptr || len < kArchiveMagicLen) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }
    if (memcmp(ptr, kArchiveMagic, kArchiveMagicLen) != 0) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }

    size_t pos = kArchiveMagicLen;
    void* obj = nullptr;
    if (!archive_decode_value(ptr, len, pos, obj, nullptr, nullptr, 0) || pos != len) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }

    if (expected_cls && obj && !obj_is_kind_of_class(obj, static_cast<const ObjcClass*>(expected_cls))) {
        set_out_error(out_err, "NSCocoaErrorDomain", 4864);
        return nullptr;
    }
    return obj;
}

void* imp_Unarchiver_unarchiveObjectWithDataLegacy(void* cls, const char* sel, void* ns_data) {
    return imp_Unarchiver_unarchivedObjectOfClass(cls, sel, nullptr, ns_data, nullptr);
}

void* imp_Unarchiver_decodeObjectForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedUnarchiver) return nullptr;
    const auto* u = static_cast<const BirKeyedUnarchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    auto it = u->keyed_objects.find(key);
    return (it != u->keyed_objects.end()) ? it->second : nullptr;
}

void* imp_Unarchiver_decodeObjectOfClassForKey(void* self, const char* sel, void* expected_cls, void* ns_key) {
    void* obj = imp_Unarchiver_decodeObjectForKey(self, sel, ns_key);
    if (expected_cls && obj && !obj_is_kind_of_class(obj, static_cast<const ObjcClass*>(expected_cls))) {
        return nullptr;
    }
    return obj;
}

int32_t imp_Unarchiver_decodeIntForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedUnarchiver) return 0;
    const auto* u = static_cast<const BirKeyedUnarchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    auto i64_it = u->keyed_int64s.find(key);
    if (i64_it != u->keyed_int64s.end()) {
        return static_cast<int32_t>(i64_it->second);
    }
    auto it = u->keyed_objects.find(key);
    if (it != u->keyed_objects.end() && it->second && obj_has_class_name(it->second, "NSNumber")) {
        return static_cast<int32_t>(static_cast<const BirNumberObj*>(it->second)->val);
    }
    return 0;
}

int64_t imp_Unarchiver_decodeInt64ForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedUnarchiver) return 0;
    const auto* u = static_cast<const BirKeyedUnarchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    auto i64_it = u->keyed_int64s.find(key);
    if (i64_it != u->keyed_int64s.end()) {
        return i64_it->second;
    }
    auto it = u->keyed_objects.find(key);
    if (it != u->keyed_objects.end() && it->second && obj_has_class_name(it->second, "NSNumber")) {
        return static_cast<int64_t>(static_cast<const BirNumberObj*>(it->second)->val);
    }
    return 0;
}

double imp_Unarchiver_decodeDoubleForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedUnarchiver) return 0.0;
    const auto* u = static_cast<const BirKeyedUnarchiverObj*>(self);
    std::string key = extract_nsstring_text(ns_key);
    auto it = u->keyed_objects.find(key);
    if (it != u->keyed_objects.end() && it->second && obj_has_class_name(it->second, "NSNumber")) {
        return static_cast<const BirNumberObj*>(it->second)->val;
    }
    auto i64_it = u->keyed_int64s.find(key);
    if (i64_it != u->keyed_int64s.end()) {
        return static_cast<double>(i64_it->second);
    }
    return 0.0;
}

int imp_Unarchiver_decodeBoolForKey(void* self, const char* sel, void* ns_key) {
    return imp_Unarchiver_decodeIntForKey(self, sel, ns_key) != 0 ? 1 : 0;
}

int imp_Unarchiver_containsValueForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key || static_cast<const ObjcObject*>(self)->kind != kKindKeyedUnarchiver) return 0;
    const auto* u = static_cast<const BirKeyedUnarchiverObj*>(self);
    return u->keyed_objects.find(extract_nsstring_text(ns_key)) != u->keyed_objects.end() ? 1 : 0;
}

void imp_Unarchiver_finishDecoding(void*, const char*) {}

// ============================================================================
// Part 3: NSURLQueryItem & NSURLComponents（RFC 3986 解析与百分号编解码）
// ============================================================================

int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool is_rfc3986_unreserved(unsigned char ch) {
    return (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') ||
           ch == '-' || ch == '.' || ch == '_' || ch == '~';
}

bool is_query_item_allowed(unsigned char ch) {
    if (is_rfc3986_unreserved(ch)) return true;
    switch (ch) {
        case '!':
        case '$':
        case '\'':
        case '(':
        case ')':
        case '*':
        case ',':
        case ';':
        case ':':
        case '@':
        case '/':
        case '?':
            return true;
        default:
            return false;
    }
}

bool is_query_allowed(unsigned char ch) {
    return is_query_item_allowed(ch) || ch == '&' || ch == '=' || ch == '+';
}

std::string percent_encode(const std::string& input, bool (*allow_fn)(unsigned char)) {
    static constexpr char kHexUpper[17] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        if (allow_fn(ch)) {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(kHexUpper[(ch >> 4) & 0x0Fu]);
            out.push_back(kHexUpper[ch & 0x0Fu]);
        }
    }
    return out;
}

std::string percent_decode(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size();) {
        if (input[i] == '%' && i + 2u < input.size()) {
            const int hi = hex_digit_val(input[i + 1u]);
            const int lo = hex_digit_val(input[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 3u;
                continue;
            }
        }
        out.push_back(input[i++]);
    }
    return out;
}

// ---- NSURLQueryItem IMPs ----

BirUrlQueryItemObj* make_query_item(const std::string& name, bool has_value, const std::string& value) {
    auto* qi = new BirUrlQueryItemObj();
    qi->hdr.isa = g_query_item_cls;
    qi->hdr.refcount = 1;
    qi->hdr.kind = kKindUrlQueryItem;
    qi->name = name;
    qi->has_value = has_value;
    qi->value = has_value ? value : std::string();
    return qi;
}

void* imp_QueryItem_alloc(void* cls, const char*) {
    auto* qi = new BirUrlQueryItemObj();
    qi->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_query_item_cls;
    qi->hdr.refcount = 1;
    qi->hdr.kind = kKindUrlQueryItem;
    return qi;
}

void* imp_QueryItem_initWithNameValue(void* self, const char*, void* ns_name, void* ns_value) {
    std::string name = ns_name ? extract_nsstring_text(ns_name) : std::string();
    const bool has_val = (ns_value != nullptr);
    std::string val = has_val ? extract_nsstring_text(ns_value) : std::string();
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindUrlQueryItem) {
        auto* qi = static_cast<BirUrlQueryItemObj*>(self);
        qi->name = std::move(name);
        qi->has_value = has_val;
        qi->value = std::move(val);
        return qi;
    }
    return make_query_item(name, has_val, val);
}

void* imp_QueryItem_withNameValue(void*, const char*, void* ns_name, void* ns_value) {
    std::string name = ns_name ? extract_nsstring_text(ns_name) : std::string();
    const bool has_val = (ns_value != nullptr);
    std::string val = has_val ? extract_nsstring_text(ns_value) : std::string();
    return make_query_item(name, has_val, val);
}

void* imp_QueryItem_name(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlQueryItem) return make_nsstr("");
    return make_nsstr(static_cast<const BirUrlQueryItemObj*>(self)->name);
}

void* imp_QueryItem_value(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlQueryItem) return nullptr;
    const auto* qi = static_cast<const BirUrlQueryItemObj*>(self);
    return qi->has_value ? make_nsstr(qi->value) : nullptr;
}

int imp_QueryItem_isEqual(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    if (static_cast<const ObjcObject*>(self)->kind != kKindUrlQueryItem ||
        static_cast<const ObjcObject*>(other)->kind != kKindUrlQueryItem) {
        return 0;
    }
    const auto* a = static_cast<const BirUrlQueryItemObj*>(self);
    const auto* b = static_cast<const BirUrlQueryItemObj*>(other);
    return (a->name == b->name && a->has_value == b->has_value && a->value == b->value) ? 1 : 0;
}

// ---- NSURLComponents 解析与拼装 ----

bool is_valid_scheme(const std::string& s) {
    if (s.empty()) return false;
    const unsigned char first = static_cast<unsigned char>(s[0]);
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'))) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '+' || ch == '-' || ch == '.';
        if (!ok) return false;
    }
    return true;
}

bool parse_port_str(const std::string& s, int32_t& out_port) {
    if (s.empty()) return false;
    int64_t acc = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        acc = acc * 10 + (c - '0');
        if (acc > 65535) return false;
    }
    out_port = static_cast<int32_t>(acc);
    return true;
}

bool parse_url_components(const std::string& raw, BirUrlComponentsObj& c) {
    c.has_scheme = false;
    c.scheme.clear();
    c.has_user = false;
    c.user.clear();
    c.has_password = false;
    c.password.clear();
    c.has_host = false;
    c.host.clear();
    c.has_port = false;
    c.port = 0;
    c.path.clear();
    c.has_query = false;
    c.percent_encoded_query.clear();
    c.has_fragment = false;
    c.fragment.clear();

    std::string work = raw;

    // 1. 提取 #fragment
    const size_t hash_pos = work.find('#');
    if (hash_pos != std::string::npos) {
        c.has_fragment = true;
        c.fragment = percent_decode(work.substr(hash_pos + 1u));
        work.resize(hash_pos);
    }

    // 2. 提取 ?query
    const size_t q_pos = work.find('?');
    if (q_pos != std::string::npos) {
        c.has_query = true;
        c.percent_encoded_query = work.substr(q_pos + 1u);
        work.resize(q_pos);
    }

    // 3. 提取 scheme:（须位于任意 '/' 之前）
    size_t pos = 0;
    const size_t colon_pos = work.find(':');
    const size_t first_slash = work.find('/');
    if (colon_pos != std::string::npos &&
        (first_slash == std::string::npos || colon_pos < first_slash)) {
        std::string cand = work.substr(0, colon_pos);
        if (is_valid_scheme(cand)) {
            c.has_scheme = true;
            c.scheme = std::move(cand);
            pos = colon_pos + 1u;
        }
    }

    // 4. 提取 //authority 与 path
    if (pos + 1u < work.size() && work[pos] == '/' && work[pos + 1u] == '/') {
        const size_t auth_start = pos + 2u;
        const size_t slash_pos = work.find('/', auth_start);
        std::string authority = (slash_pos == std::string::npos)
                                    ? work.substr(auth_start)
                                    : work.substr(auth_start, slash_pos - auth_start);
        c.path = (slash_pos == std::string::npos) ? std::string() : percent_decode(work.substr(slash_pos));

        std::string hostport = authority;
        const size_t at_pos = authority.rfind('@');
        if (at_pos != std::string::npos) {
            std::string userinfo = authority.substr(0, at_pos);
            hostport = authority.substr(at_pos + 1u);
            const size_t ucolon = userinfo.find(':');
            if (ucolon != std::string::npos) {
                c.has_user = true;
                c.user = percent_decode(userinfo.substr(0, ucolon));
                c.has_password = true;
                c.password = percent_decode(userinfo.substr(ucolon + 1u));
            } else {
                c.has_user = true;
                c.user = percent_decode(userinfo);
            }
        }

        c.has_host = true;
        if (!hostport.empty() && hostport[0] == '[') {
            const size_t rb = hostport.find(']');
            if (rb == std::string::npos) return false;
            c.host = hostport.substr(1u, rb - 1u);
            if (rb + 1u < hostport.size()) {
                if (hostport[rb + 1u] != ':') return false;
                std::string pstr = hostport.substr(rb + 2u);
                if (!pstr.empty()) {
                    if (!parse_port_str(pstr, c.port)) return false;
                    c.has_port = true;
                }
            }
        } else {
            const size_t pcolon = hostport.rfind(':');
            if (pcolon != std::string::npos) {
                c.host = percent_decode(hostport.substr(0, pcolon));
                std::string pstr = hostport.substr(pcolon + 1u);
                if (!pstr.empty()) {
                    if (!parse_port_str(pstr, c.port)) return false;
                    c.has_port = true;
                }
            } else {
                c.host = percent_decode(hostport);
            }
        }
    } else {
        c.path = percent_decode(work.substr(pos));
    }

    return true;
}

std::string build_url_string(const BirUrlComponentsObj& c) {
    std::string out;
    if (c.has_scheme) {
        out += c.scheme;
        out.push_back(':');
    }
    const bool has_authority = c.has_host || c.has_user || c.has_password || c.has_port;
    if (has_authority) {
        out += "//";
        if (c.has_user || c.has_password) {
            if (c.has_user) out += percent_encode(c.user, is_rfc3986_unreserved);
            if (c.has_password) {
                out.push_back(':');
                out += percent_encode(c.password, is_rfc3986_unreserved);
            }
            out.push_back('@');
        }
        if (c.has_host) {
            if (c.host.find(':') != std::string::npos) {
                out.push_back('[');
                out += c.host;
                out.push_back(']');
            } else {
                out += c.host;
            }
        }
        if (c.has_port) {
            out.push_back(':');
            out += std::to_string(c.port);
        }
    }
    if (!c.path.empty()) {
        if (has_authority && c.path[0] != '/') {
            out.push_back('/');
        }
        out += c.path;
    }
    if (c.has_query) {
        out.push_back('?');
        out += c.percent_encoded_query;
    }
    if (c.has_fragment) {
        out.push_back('#');
        out += c.fragment;
    }
    return out;
}

// ---- NSURLComponents IMPs ----

void* imp_URLComp_alloc(void* cls, const char*) {
    auto* c = new BirUrlComponentsObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_url_comp_cls;
    c->hdr.refcount = 1;
    c->hdr.kind = kKindUrlComponents;
    return c;
}

void* imp_URLComp_init(void* self, const char*) {
    if (self && static_cast<const ObjcObject*>(self)->kind == kKindUrlComponents) {
        return self;
    }
    return imp_URLComp_alloc(g_url_comp_cls, "alloc");
}

void* imp_URLComp_initWithString(void* self, const char*, void* ns_str) {
    if (!ns_str) return nullptr;
    auto* c = static_cast<BirUrlComponentsObj*>(imp_URLComp_init(self, "init"));
    if (!parse_url_components(extract_nsstring_text(ns_str), *c)) {
        return nullptr;
    }
    return c;
}

void* imp_URLComp_componentsWithString(void* cls, const char*, void* ns_str) {
    if (!ns_str) return nullptr;
    auto* c = static_cast<BirUrlComponentsObj*>(imp_URLComp_alloc(cls, "alloc"));
    if (!parse_url_components(extract_nsstring_text(ns_str), *c)) {
        delete c;
        return nullptr;
    }
    return c;
}

void* imp_URLComp_initWithURL(void* self, const char* sel, void* ns_url, int /*resolving*/) {
    if (!ns_url) return nullptr;
    void* abs_imp = bir_objc_lookup_imp(ns_url, "absoluteString");
    if (!abs_imp) return nullptr;
    void* abs_str = reinterpret_cast<void* (*)(void*, const char*)>(abs_imp)(ns_url, "absoluteString");
    return imp_URLComp_initWithString(self, sel, abs_str);
}

void* imp_URLComp_componentsWithURL(void* cls, const char* sel, void* ns_url, int resolving) {
    void* inst = imp_URLComp_alloc(cls, "alloc");
    void* res = imp_URLComp_initWithURL(inst, sel, ns_url, resolving);
    if (!res) delete static_cast<BirUrlComponentsObj*>(inst);
    return res;
}

void* imp_URLComp_scheme(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_scheme ? make_nsstr(c->scheme) : nullptr;
}

void imp_URLComp_setScheme(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_str) {
        c->has_scheme = false;
        c->scheme.clear();
    } else {
        c->has_scheme = true;
        c->scheme = extract_nsstring_text(ns_str);
    }
}

void* imp_URLComp_host(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_host ? make_nsstr(c->host) : nullptr;
}

void imp_URLComp_setHost(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_str) {
        c->has_host = false;
        c->host.clear();
    } else {
        c->has_host = true;
        c->host = extract_nsstring_text(ns_str);
    }
}

void* imp_URLComp_port(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_port ? make_nsnum(static_cast<double>(c->port)) : nullptr;
}

void imp_URLComp_setPort(void* self, const char*, void* ns_num) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_num) {
        c->has_port = false;
        c->port = 0;
    } else if (obj_has_class_name(ns_num, "NSNumber")) {
        c->has_port = true;
        c->port = static_cast<int32_t>(static_cast<const BirNumberObj*>(ns_num)->val);
    }
}

void* imp_URLComp_path(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return make_nsstr("");
    return make_nsstr(static_cast<const BirUrlComponentsObj*>(self)->path);
}

void imp_URLComp_setPath(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    static_cast<BirUrlComponentsObj*>(self)->path = ns_str ? extract_nsstring_text(ns_str) : std::string();
}

void* imp_URLComp_query(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_query ? make_nsstr(percent_decode(c->percent_encoded_query)) : nullptr;
}

void imp_URLComp_setQuery(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_str) {
        c->has_query = false;
        c->percent_encoded_query.clear();
    } else {
        c->has_query = true;
        c->percent_encoded_query = percent_encode(extract_nsstring_text(ns_str), is_query_allowed);
    }
}

void* imp_URLComp_percentEncodedQuery(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_query ? make_nsstr(c->percent_encoded_query) : nullptr;
}

void imp_URLComp_setPercentEncodedQuery(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_str) {
        c->has_query = false;
        c->percent_encoded_query.clear();
    } else {
        c->has_query = true;
        c->percent_encoded_query = extract_nsstring_text(ns_str);
    }
}

void* imp_URLComp_fragment(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    return c->has_fragment ? make_nsstr(c->fragment) : nullptr;
}

void imp_URLComp_setFragment(void* self, const char*, void* ns_str) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_str) {
        c->has_fragment = false;
        c->fragment.clear();
    } else {
        c->has_fragment = true;
        c->fragment = extract_nsstring_text(ns_str);
    }
}

void* imp_URLComp_queryItems(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    const auto* c = static_cast<const BirUrlComponentsObj*>(self);
    if (!c->has_query) return nullptr;

    auto* arr = make_nsarray(false);
    const std::string& q = c->percent_encoded_query;
    if (q.empty()) return arr;

    size_t pos = 0;
    while (pos <= q.size()) {
        const size_t amp = q.find('&', pos);
        const std::string pair = (amp == std::string::npos) ? q.substr(pos) : q.substr(pos, amp - pos);
        const size_t eq = pair.find('=');
        if (eq == std::string::npos) {
            arr->items.push_back(make_query_item(percent_decode(pair), false, ""));
        } else {
            arr->items.push_back(make_query_item(
                percent_decode(pair.substr(0, eq)),
                true,
                percent_decode(pair.substr(eq + 1u))));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1u;
    }
    return arr;
}

void imp_URLComp_setQueryItems(void* self, const char*, void* ns_items) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return;
    auto* c = static_cast<BirUrlComponentsObj*>(self);
    if (!ns_items) {
        c->has_query = false;
        c->percent_encoded_query.clear();
        return;
    }

    uint64_t count = 0;
    void* count_imp = bir_objc_lookup_imp(ns_items, "count");
    void* at_imp = bir_objc_lookup_imp(ns_items, "objectAtIndex:");
    if (count_imp && at_imp) {
        count = reinterpret_cast<uint64_t (*)(void*, const char*)>(count_imp)(ns_items, "count");
    } else if (static_cast<const ObjcObject*>(ns_items)->kind == 4u) {
        count = static_cast<const BirArrayObj*>(ns_items)->items.size();
    }

    std::string encoded;
    for (uint64_t i = 0; i < count; ++i) {
        void* item = nullptr;
        if (count_imp && at_imp) {
            item = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(at_imp)(
                ns_items, "objectAtIndex:", i);
        } else if (static_cast<const ObjcObject*>(ns_items)->kind == 4u) {
            item = static_cast<const BirArrayObj*>(ns_items)->items[static_cast<size_t>(i)];
        }
        if (!item) continue;

        std::string name;
        bool has_val = false;
        std::string val;
        if (static_cast<const ObjcObject*>(item)->kind == kKindUrlQueryItem) {
            const auto* qi = static_cast<const BirUrlQueryItemObj*>(item);
            name = qi->name;
            has_val = qi->has_value;
            val = qi->value;
        } else {
            if (void* name_imp = bir_objc_lookup_imp(item, "name")) {
                void* nstr = reinterpret_cast<void* (*)(void*, const char*)>(name_imp)(item, "name");
                if (nstr) name = extract_nsstring_text(nstr);
            }
            if (void* val_imp = bir_objc_lookup_imp(item, "value")) {
                void* vstr = reinterpret_cast<void* (*)(void*, const char*)>(val_imp)(item, "value");
                if (vstr) {
                    has_val = true;
                    val = extract_nsstring_text(vstr);
                }
            }
        }

        if (!encoded.empty()) encoded.push_back('&');
        encoded += percent_encode(name, is_query_item_allowed);
        if (has_val) {
            encoded.push_back('=');
            encoded += percent_encode(val, is_query_item_allowed);
        }
    }

    c->has_query = true;
    c->percent_encoded_query = std::move(encoded);
}

void* imp_URLComp_string(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    return make_nsstr(build_url_string(*static_cast<const BirUrlComponentsObj*>(self)));
}

void* imp_URLComp_URL(void* self, const char*) {
    if (!self || static_cast<const ObjcObject*>(self)->kind != kKindUrlComponents) return nullptr;
    ObjcClass* url_cls = get_cls("NSURL");
    if (!url_cls) return nullptr;
    void* make_imp = bir_objc_lookup_imp(url_cls, "URLWithString:");
    if (!make_imp) return nullptr;
    void* url_nsstr = make_nsstr(build_url_string(*static_cast<const BirUrlComponentsObj*>(self)));
    return reinterpret_cast<void* (*)(void*, const char*, void*)>(make_imp)(
        url_cls, "URLWithString:", url_nsstr);
}

} // namespace

void register_foundation_archiver_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // 1. 挂载 RFC 4648 Base64 与安全 alloc 方法到现有 NSData 类
    ObjcClass* nsData = get_cls("NSData");
    if (!nsData) nsData = objc_register_builtin_class("NSData", nsObj);
    objc_add_class_method(nsData, "alloc", reinterpret_cast<void*>(imp_NSData_alloc));
    objc_add_class_method(nsData, "data", reinterpret_cast<void*>(imp_NSData_data));
    objc_add_instance_method(nsData, "base64EncodedStringWithOptions:",
                             reinterpret_cast<void*>(imp_NSData_base64EncodedStringWithOptions));
    objc_add_instance_method(nsData, "base64EncodedDataWithOptions:",
                             reinterpret_cast<void*>(imp_NSData_base64EncodedDataWithOptions));
    objc_add_instance_method(nsData, "initWithBase64EncodedString:options:",
                             reinterpret_cast<void*>(imp_NSData_initWithBase64EncodedStringOptions));
    objc_add_instance_method(nsData, "initWithBase64EncodedData:options:",
                             reinterpret_cast<void*>(imp_NSData_initWithBase64EncodedDataOptions));
    objc_add_instance_method(nsData, "isEqualToData:",
                             reinterpret_cast<void*>(imp_NSData_isEqualToData));

    // 2. NSCoder / NSKeyedArchiver / NSKeyedUnarchiver
    g_coder_cls = objc_register_builtin_class("NSCoder", nsObj);
    objc_add_instance_method(g_coder_cls, "allowsKeyedCoding",
                             reinterpret_cast<void*>(imp_Coder_allowsKeyedCoding));

    g_archiver_cls = objc_register_builtin_class("NSKeyedArchiver", g_coder_cls);
    objc_add_class_method(g_archiver_cls, "alloc", reinterpret_cast<void*>(imp_Archiver_alloc));
    objc_add_class_method(g_archiver_cls, "new", reinterpret_cast<void*>(imp_Archiver_alloc));
    objc_add_class_method(g_archiver_cls, "archivedDataWithRootObject:requiringSecureCoding:error:",
                          reinterpret_cast<void*>(imp_Archiver_archivedDataWithRootObject));
    objc_add_class_method(g_archiver_cls, "archivedDataWithRootObject:",
                          reinterpret_cast<void*>(imp_Archiver_archivedDataWithRootObjectLegacy));
    objc_add_instance_method(g_archiver_cls, "init", reinterpret_cast<void*>(imp_Archiver_init));
    objc_add_instance_method(g_archiver_cls, "initRequiringSecureCoding:",
                             reinterpret_cast<void*>(imp_Archiver_initRequiringSecureCoding));
    objc_add_instance_method(g_archiver_cls, "encodeObject:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeObjectForKey));
    objc_add_instance_method(g_archiver_cls, "encodeInt:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeIntForKey));
    objc_add_instance_method(g_archiver_cls, "encodeInt32:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeIntForKey));
    objc_add_instance_method(g_archiver_cls, "encodeInt64:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeInt64ForKey));
    objc_add_instance_method(g_archiver_cls, "encodeInteger:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeInt64ForKey));
    objc_add_instance_method(g_archiver_cls, "encodeDouble:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeDoubleForKey));
    objc_add_instance_method(g_archiver_cls, "encodeBool:forKey:",
                             reinterpret_cast<void*>(imp_Archiver_encodeBoolForKey));
    objc_add_instance_method(g_archiver_cls, "finishEncoding",
                             reinterpret_cast<void*>(imp_Archiver_finishEncoding));
    objc_add_instance_method(g_archiver_cls, "encodedData",
                             reinterpret_cast<void*>(imp_Archiver_encodedData));

    g_unarchiver_cls = objc_register_builtin_class("NSKeyedUnarchiver", g_coder_cls);
    objc_add_class_method(g_unarchiver_cls, "alloc", reinterpret_cast<void*>(imp_Unarchiver_alloc));
    objc_add_class_method(g_unarchiver_cls, "new", reinterpret_cast<void*>(imp_Unarchiver_alloc));
    objc_add_class_method(g_unarchiver_cls, "unarchivedObjectOfClass:fromData:error:",
                          reinterpret_cast<void*>(imp_Unarchiver_unarchivedObjectOfClass));
    objc_add_class_method(g_unarchiver_cls, "unarchiveObjectWithData:",
                          reinterpret_cast<void*>(imp_Unarchiver_unarchiveObjectWithDataLegacy));
    objc_add_instance_method(g_unarchiver_cls, "init", reinterpret_cast<void*>(imp_Unarchiver_init));
    objc_add_instance_method(g_unarchiver_cls, "initForReadingFromData:error:",
                             reinterpret_cast<void*>(imp_Unarchiver_initForReadingFromDataError));
    objc_add_instance_method(g_unarchiver_cls, "initForReadingWithData:",
                             reinterpret_cast<void*>(imp_Unarchiver_initForReadingWithData));
    objc_add_instance_method(g_unarchiver_cls, "decodeObjectForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeObjectForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeObjectOfClass:forKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeObjectOfClassForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeIntForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeIntForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeInt32ForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeIntForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeInt64ForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeInt64ForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeIntegerForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeInt64ForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeDoubleForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeDoubleForKey));
    objc_add_instance_method(g_unarchiver_cls, "decodeBoolForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_decodeBoolForKey));
    objc_add_instance_method(g_unarchiver_cls, "containsValueForKey:",
                             reinterpret_cast<void*>(imp_Unarchiver_containsValueForKey));
    objc_add_instance_method(g_unarchiver_cls, "finishDecoding",
                             reinterpret_cast<void*>(imp_Unarchiver_finishDecoding));

    // 3. NSURLQueryItem
    g_query_item_cls = objc_register_builtin_class("NSURLQueryItem", nsObj);
    objc_add_class_method(g_query_item_cls, "alloc", reinterpret_cast<void*>(imp_QueryItem_alloc));
    objc_add_class_method(g_query_item_cls, "new", reinterpret_cast<void*>(imp_QueryItem_alloc));
    objc_add_class_method(g_query_item_cls, "queryItemWithName:value:",
                          reinterpret_cast<void*>(imp_QueryItem_withNameValue));
    objc_add_instance_method(g_query_item_cls, "initWithName:value:",
                             reinterpret_cast<void*>(imp_QueryItem_initWithNameValue));
    objc_add_instance_method(g_query_item_cls, "name", reinterpret_cast<void*>(imp_QueryItem_name));
    objc_add_instance_method(g_query_item_cls, "value", reinterpret_cast<void*>(imp_QueryItem_value));
    objc_add_instance_method(g_query_item_cls, "isEqual:", reinterpret_cast<void*>(imp_QueryItem_isEqual));

    // 4. NSURLComponents
    g_url_comp_cls = objc_register_builtin_class("NSURLComponents", nsObj);
    objc_add_class_method(g_url_comp_cls, "alloc", reinterpret_cast<void*>(imp_URLComp_alloc));
    objc_add_class_method(g_url_comp_cls, "new", reinterpret_cast<void*>(imp_URLComp_alloc));
    objc_add_class_method(g_url_comp_cls, "componentsWithString:",
                          reinterpret_cast<void*>(imp_URLComp_componentsWithString));
    objc_add_class_method(g_url_comp_cls, "componentsWithURL:resolvingAgainstBaseURL:",
                          reinterpret_cast<void*>(imp_URLComp_componentsWithURL));
    objc_add_instance_method(g_url_comp_cls, "init", reinterpret_cast<void*>(imp_URLComp_init));
    objc_add_instance_method(g_url_comp_cls, "initWithString:",
                             reinterpret_cast<void*>(imp_URLComp_initWithString));
    objc_add_instance_method(g_url_comp_cls, "initWithURL:resolvingAgainstBaseURL:",
                             reinterpret_cast<void*>(imp_URLComp_initWithURL));
    objc_add_instance_method(g_url_comp_cls, "scheme", reinterpret_cast<void*>(imp_URLComp_scheme));
    objc_add_instance_method(g_url_comp_cls, "setScheme:", reinterpret_cast<void*>(imp_URLComp_setScheme));
    objc_add_instance_method(g_url_comp_cls, "host", reinterpret_cast<void*>(imp_URLComp_host));
    objc_add_instance_method(g_url_comp_cls, "setHost:", reinterpret_cast<void*>(imp_URLComp_setHost));
    objc_add_instance_method(g_url_comp_cls, "port", reinterpret_cast<void*>(imp_URLComp_port));
    objc_add_instance_method(g_url_comp_cls, "setPort:", reinterpret_cast<void*>(imp_URLComp_setPort));
    objc_add_instance_method(g_url_comp_cls, "path", reinterpret_cast<void*>(imp_URLComp_path));
    objc_add_instance_method(g_url_comp_cls, "setPath:", reinterpret_cast<void*>(imp_URLComp_setPath));
    objc_add_instance_method(g_url_comp_cls, "query", reinterpret_cast<void*>(imp_URLComp_query));
    objc_add_instance_method(g_url_comp_cls, "setQuery:", reinterpret_cast<void*>(imp_URLComp_setQuery));
    objc_add_instance_method(g_url_comp_cls, "percentEncodedQuery",
                             reinterpret_cast<void*>(imp_URLComp_percentEncodedQuery));
    objc_add_instance_method(g_url_comp_cls, "setPercentEncodedQuery:",
                             reinterpret_cast<void*>(imp_URLComp_setPercentEncodedQuery));
    objc_add_instance_method(g_url_comp_cls, "fragment", reinterpret_cast<void*>(imp_URLComp_fragment));
    objc_add_instance_method(g_url_comp_cls, "setFragment:",
                             reinterpret_cast<void*>(imp_URLComp_setFragment));
    objc_add_instance_method(g_url_comp_cls, "queryItems",
                             reinterpret_cast<void*>(imp_URLComp_queryItems));
    objc_add_instance_method(g_url_comp_cls, "setQueryItems:",
                             reinterpret_cast<void*>(imp_URLComp_setQueryItems));
    objc_add_instance_method(g_url_comp_cls, "string", reinterpret_cast<void*>(imp_URLComp_string));
    objc_add_instance_method(g_url_comp_cls, "URL", reinterpret_cast<void*>(imp_URLComp_URL));
}

} // namespace bir
