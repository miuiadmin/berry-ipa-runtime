// Security.framework 持久化 Keychain 垫片 + CommonCrypto (纯 C++20 FIPS 180-4 SHA-256 / RFC 1321 MD5) +
// QuartzCore CADisplayLink 60Hz 帧回调支持
#include "bir/darwin.h"
#include "bir/objc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

struct BirDictObj { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirDataObj { ObjcObject hdr; std::vector<uint8_t> bytes; };

namespace {

// ---- CommonCrypto: 标准 FIPS 180-4 SHA-256（零外部加密库依赖）----
constexpr uint32_t kSha256K[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
inline uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

uint8_t* darwin_CC_SHA256(const void* data, uint32_t len, uint8_t* md) {
    static uint8_t fallback[32];
    uint8_t* out = md ? md : fallback;

    uint32_t h[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };

    std::vector<uint8_t> msg(len);
    if (data && len) memcpy(msg.data(), data, len);
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    uint64_t bit_len = (uint64_t)len * 8ull;
    for (int i = 7; i >= 0; i--) msg.push_back((uint8_t)((bit_len >> (i * 8)) & 0xffu));

    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            const uint8_t* p = msg.data() + off + i * 4;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
    return out;
}

// ---- CommonCrypto: 标准 RFC 1321 MD5（零外部加密库依赖）----
constexpr uint32_t kMd5K[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
};

constexpr int kMd5S[64] = {
    7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,
    5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,
    4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,
    6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21
};

uint8_t* darwin_CC_MD5(const void* data, uint32_t len, uint8_t* md) {
    static uint8_t fallback[16];
    uint8_t* out = md ? md : fallback;

    uint32_t h[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};

    std::vector<uint8_t> msg(len);
    if (data && len) memcpy(msg.data(), data, len);
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    uint64_t bit_len = static_cast<uint64_t>(len) * 8ull;
    for (int i = 0; i < 8; i++) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffu));

    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t m[16];
        for (int i = 0; i < 16; i++) {
            const uint8_t* p = msg.data() + off + static_cast<size_t>(i) * 4u;
            m[i] = static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f = 0;
            int g = 0;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | (~d));
                g = (7 * i) % 16;
            }
            uint32_t tmp = d;
            d = c;
            c = b;
            b = b + rotl32(a + f + kMd5K[i] + m[g], kMd5S[i]);
            a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }

    for (int i = 0; i < 4; i++) {
        out[i * 4 + 0] = static_cast<uint8_t>(h[i]);
        out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 8);
        out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 16);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i] >> 24);
    }
    return out;
}

// ---- Security.framework Keychain（按虚拟空间持久化存储 Library/Keychain/items.kv）----
std::mutex g_kc_mu;
std::unordered_map<std::string, std::vector<uint8_t>> g_keychain;
std::string g_kc_loaded_dir;
bool g_kc_loaded = false;

void kc_mkdir_p(const std::string& path) {
    if (path.empty()) return;
    for (size_t i = 1; i < path.size(); ++i) {
        if (path[i] == '/') {
            std::string sub = path.substr(0, i);
            if (!sub.empty()) mkdir(sub.c_str(), 0755);
        }
    }
    mkdir(path.c_str(), 0755);
}

std::string kc_hex_encode(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (uint8_t byte_val : bytes) {
        out.push_back(kHex[(byte_val >> 4) & 0x0fu]);
        out.push_back(kHex[byte_val & 0x0fu]);
    }
    return out;
}

int kc_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool kc_hex_decode(const std::string& hex, std::vector<uint8_t>& out) {
    if ((hex.size() & 1u) != 0u) return false;
    out.clear();
    out.reserve(hex.size() / 2u);
    for (size_t i = 0; i < hex.size(); i += 2u) {
        int hi = kc_hex_nibble(hex[i]);
        int lo = kc_hex_nibble(hex[i + 1u]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

void kc_load_from_disk_locked(const std::string& dd) {
    g_keychain.clear();
    g_kc_loaded_dir = dd;
    g_kc_loaded = true;
    if (dd.empty()) return;
    std::string path = dd + "/Library/Keychain/items.kv";
    std::ifstream f(path);
    if (!f.is_open()) return;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.rfind('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string hex = line.substr(eq + 1u);
        std::vector<uint8_t> raw_bytes;
        if (kc_hex_decode(hex, raw_bytes)) {
            g_keychain[std::move(key)] = std::move(raw_bytes);
        }
    }
}

void kc_ensure_loaded_locked() {
    const std::string& dd = runtime_data_dir();
    if (!g_kc_loaded || g_kc_loaded_dir != dd) {
        kc_load_from_disk_locked(dd);
    }
}

void kc_save_to_disk_locked() {
    const std::string& dd = runtime_data_dir();
    if (dd.empty()) return;
    std::string kc_dir = dd + "/Library/Keychain";
    kc_mkdir_p(kc_dir);
    std::string path = kc_dir + "/items.kv";
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return;
    for (const auto& entry : g_keychain) {
        f << entry.first << '=' << kc_hex_encode(entry.second) << '\n';
    }
}

std::string kc_key(const void* query) {
    if (!query) return "";
    const auto& m = static_cast<const BirDictObj*>(query)->kv;
    std::string svc, acct;
    auto it1 = m.find("svce"); if (it1 != m.end()) svc = nsstring_to_cstr(it1->second);
    auto it2 = m.find("acct"); if (it2 != m.end()) acct = nsstring_to_cstr(it2->second);
    return svc + "::" + acct;
}

int32_t sec_SecItemAdd(const void* attrs, void**) {
    if (!attrs) return -50;
    const auto& m = static_cast<const BirDictObj*>(attrs)->kv;
    auto it = m.find("v_Data");
    if (it == m.end() || !it->second) return -50;
    std::string k = kc_key(attrs);
    std::lock_guard<std::mutex> lk(g_kc_mu);
    kc_ensure_loaded_locked();
    if (g_keychain.count(k)) return -25299; // errSecDuplicateItem
    g_keychain[k] = static_cast<const BirDataObj*>(it->second)->bytes;
    kc_save_to_disk_locked();
    return 0;
}

int32_t sec_SecItemCopyMatching(const void* query, void** result) {
    if (!query) return -50;
    std::string k = kc_key(query);
    std::lock_guard<std::mutex> lk(g_kc_mu);
    kc_ensure_loaded_locked();
    auto it = g_keychain.find(k);
    if (it == g_keychain.end()) return -25300; // errSecItemNotFound
    if (result) {
        auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
        auto* d = new BirDataObj();
        d->hdr.isa = getCls ? static_cast<ObjcClass*>(getCls("NSData")) : nullptr;
        d->bytes = it->second;
        *result = d;
    }
    return 0;
}

int32_t sec_SecItemUpdate(const void* query, const void* attrs) {
    if (!query || !attrs) return -50;
    const auto& m = static_cast<const BirDictObj*>(attrs)->kv;
    auto vit = m.find("v_Data");
    if (vit == m.end() || !vit->second) return -50;
    std::string k = kc_key(query);
    std::lock_guard<std::mutex> lk(g_kc_mu);
    kc_ensure_loaded_locked();
    if (!g_keychain.count(k)) return -25300;
    g_keychain[k] = static_cast<const BirDataObj*>(vit->second)->bytes;
    kc_save_to_disk_locked();
    return 0;
}

int32_t sec_SecItemDelete(const void* query) {
    if (!query) return -50;
    std::string k = kc_key(query);
    std::lock_guard<std::mutex> lk(g_kc_mu);
    kc_ensure_loaded_locked();
    if (!g_keychain.erase(k)) return -25300;
    kc_save_to_disk_locked();
    return 0;
}

// ---- QuartzCore CADisplayLink ----
struct BirDisplayLink {
    ObjcObject hdr;
    void* target = nullptr;
    std::string sel;
    bool paused = false;
    bool valid = true;
};

ObjcClass* g_dl_cls = nullptr;
std::vector<BirDisplayLink*> g_display_links;

void* imp_DL_make(void*, const char*, void* target, const char* sel) {
    auto* dl = new BirDisplayLink();
    dl->hdr.isa = g_dl_cls;
    dl->target = target;
    dl->sel = sel ? sel : "";
    g_display_links.push_back(dl);
    return dl;
}
void imp_DL_addToRL(void*, const char*, void*, void*) {}
void imp_DL_invalidate(void* self, const char*) {
    if (self) static_cast<BirDisplayLink*>(self)->valid = false;
}

} // namespace

void register_security_and_displaylink_classes() {
    {
        std::lock_guard<std::mutex> lk(g_kc_mu);
        kc_load_from_disk_locked(runtime_data_dir());
    }
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    g_dl_cls = objc_register_builtin_class("CADisplayLink", nsObj);
    objc_add_class_method(g_dl_cls, "displayLinkWithTarget:selector:", reinterpret_cast<void*>(imp_DL_make));
    objc_add_instance_method(g_dl_cls, "addToRunLoop:forMode:", reinterpret_cast<void*>(imp_DL_addToRL));
    objc_add_instance_method(g_dl_cls, "invalidate", reinterpret_cast<void*>(imp_DL_invalidate));
}

size_t displaylink_tick_vsync() {
    size_t fired = 0;
    for (auto* dl : g_display_links) {
        if (dl->valid && !dl->paused && dl->target && !dl->sel.empty()) {
            if (void* imp = bir_objc_lookup_imp(dl->target, dl->sel.c_str())) {
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(dl->target, dl->sel.c_str(), dl);
                fired++;
            }
        }
    }
    return fired;
}

} // namespace bir

namespace {
uint64_t g_sec_random_default_obj = 0x53454352414E44ull;
void*    g_sec_random_default_cell = &g_sec_random_default_obj;
} // namespace

extern "C" void* bir_resolve_security_symbol(const char* s) {
    if (strcmp(s, "kSecRandomDefault") == 0) return &g_sec_random_default_cell;
    if (strcmp(s, "CC_SHA256") == 0) return reinterpret_cast<void*>(bir::darwin_CC_SHA256);
    if (strcmp(s, "CC_MD5") == 0) return reinterpret_cast<void*>(bir::darwin_CC_MD5);
    if (strcmp(s, "SecItemAdd") == 0) return reinterpret_cast<void*>(bir::sec_SecItemAdd);
    if (strcmp(s, "SecItemCopyMatching") == 0) return reinterpret_cast<void*>(bir::sec_SecItemCopyMatching);
    if (strcmp(s, "SecItemUpdate") == 0) return reinterpret_cast<void*>(bir::sec_SecItemUpdate);
    if (strcmp(s, "SecItemDelete") == 0) return reinterpret_cast<void*>(bir::sec_SecItemDelete);
    return nullptr;
}
