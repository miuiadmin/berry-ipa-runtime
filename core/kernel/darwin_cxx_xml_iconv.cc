// Pure C++20 Darwin system library compatibility layer for Berry IPA Runtime:
//   - Itanium / ARM64 libc++abi guards (__cxa_guard_*), __cxa_atexit, __cxa_finalize,
//     __cxa_pure_virtual, __cxa_deleted_virtual, __cxa_demangle
//   - Pure C++20 libiconv.2.dylib (UTF-8 / UTF-16LE / UTF-16BE / UTF-16 / UTF-32 / ASCII / ISO-8859-1)
//     with case-insensitive encoding matching and //IGNORE, //TRANSLIT suffix support
//   - Clean-room, exception-free libxml2.2.dylib DOM subset (ABI-compatible xmlDoc/xmlNode/xmlAttr)
#include "bir/darwin.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <pthread.h>
#include <string>
#include <vector>

namespace {

static_assert(sizeof(std::atomic<uint8_t>) == sizeof(uint8_t) &&
                  alignof(std::atomic<uint8_t>) == alignof(uint8_t),
              "std::atomic<uint8_t> must match uint8_t layout");

// ===========================================================================
// 1. Itanium / ARM64 libc++abi
// ===========================================================================
// ARM64 Darwin C++ ABI & Itanium C++ ABI guard variable (64-bit, zero-init):
//   byte 0 (bit 0): 1 => initialization complete (matches ARM64 `ldarb + tbnz #0`)
//   byte 1 (bit 0): 1 => initialization currently in progress

pthread_mutex_t g_cxa_guard_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  g_cxa_guard_cond  = PTHREAD_COND_INITIALIZER;

struct ActiveGuardEntry {
    uint64_t* guard;
    pthread_t owner;
};

std::vector<ActiveGuardEntry>* g_active_guards = nullptr;

std::vector<ActiveGuardEntry>& active_guards_locked() {
    if (!g_active_guards) {
        g_active_guards = new std::vector<ActiveGuardEntry>();
    }
    return *g_active_guards;
}

inline std::atomic<uint8_t>* guard_byte(uint64_t* guard, size_t byte_index) {
    return reinterpret_cast<std::atomic<uint8_t>*>(
        reinterpret_cast<uint8_t*>(guard) + byte_index);
}

int bir_cxa_guard_acquire(uint64_t* guard) {
    if (!guard) return 0;

    // Lock-free fast path matching ARM64 ldarb + tbnz #0.
    if ((guard_byte(guard, 0)->load(std::memory_order_acquire) & 1u) != 0u) {
        return 0;
    }

    pthread_mutex_lock(&g_cxa_guard_mutex);
    const pthread_t self = pthread_self();

    for (;;) {
        if ((guard_byte(guard, 0)->load(std::memory_order_acquire) & 1u) != 0u) {
            pthread_mutex_unlock(&g_cxa_guard_mutex);
            return 0;
        }

        if (guard_byte(guard, 1)->load(std::memory_order_relaxed) == 0u) {
            guard_byte(guard, 1)->store(1u, std::memory_order_relaxed);
            active_guards_locked().push_back(ActiveGuardEntry{guard, self});
            pthread_mutex_unlock(&g_cxa_guard_mutex);
            return 1;
        }

        // Detect recursive initialization on the same thread to avoid deadlock.
        const auto& active = active_guards_locked();
        for (const auto& entry : active) {
            if (entry.guard == guard && pthread_equal(entry.owner, self)) {
                pthread_mutex_unlock(&g_cxa_guard_mutex);
                std::fprintf(stderr, "bir: recursive static local initialization detected\n");
                std::abort();
            }
        }

        pthread_cond_wait(&g_cxa_guard_cond, &g_cxa_guard_mutex);
    }
}

void remove_active_guard_locked(uint64_t* guard) {
    auto& active = active_guards_locked();
    for (size_t i = active.size(); i > 0; --i) {
        if (active[i - 1].guard == guard) {
            active.erase(active.begin() + static_cast<std::ptrdiff_t>(i - 1));
            break;
        }
    }
}

void bir_cxa_guard_release(uint64_t* guard) {
    if (!guard) return;

    pthread_mutex_lock(&g_cxa_guard_mutex);
    remove_active_guard_locked(guard);
    guard_byte(guard, 1)->store(0u, std::memory_order_relaxed);
    // Release-store byte 0 = 1 last so lock-free acquire readers observe
    // all writes performed during static initialization.
    guard_byte(guard, 0)->store(1u, std::memory_order_release);
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_mutex);
}

void bir_cxa_guard_abort(uint64_t* guard) {
    if (!guard) return;

    pthread_mutex_lock(&g_cxa_guard_mutex);
    remove_active_guard_locked(guard);
    guard_byte(guard, 1)->store(0u, std::memory_order_release);
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_mutex);
}

struct CxaAtExitEntry {
    void (*func)(void*);
    void* arg;
    void* dso_handle;
    bool invoked;
};

pthread_mutex_t g_cxa_atexit_mutex = PTHREAD_MUTEX_INITIALIZER;
std::vector<CxaAtExitEntry>* g_atexit_entries = nullptr;

std::vector<CxaAtExitEntry>& atexit_entries_locked() {
    if (!g_atexit_entries) {
        g_atexit_entries = new std::vector<CxaAtExitEntry>();
    }
    return *g_atexit_entries;
}

int bir_cxa_atexit(void (*func)(void*), void* arg, void* dso_handle) {
    if (!func) return 0;
    pthread_mutex_lock(&g_cxa_atexit_mutex);
    atexit_entries_locked().push_back(CxaAtExitEntry{func, arg, dso_handle, false});
    pthread_mutex_unlock(&g_cxa_atexit_mutex);
    return 0;
}

void bir_cxa_finalize(void* dso_handle) {
    for (;;) {
        void (*fn)(void*) = nullptr;
        void* arg = nullptr;

        pthread_mutex_lock(&g_cxa_atexit_mutex);
        auto& entries = atexit_entries_locked();
        for (size_t i = entries.size(); i > 0; --i) {
            auto& e = entries[i - 1];
            if (!e.invoked && (dso_handle == nullptr || e.dso_handle == dso_handle)) {
                e.invoked = true;
                fn = e.func;
                arg = e.arg;
                break;
            }
        }
        pthread_mutex_unlock(&g_cxa_atexit_mutex);

        if (!fn) break;
        fn(arg);
    }
}

[[noreturn]] void bir_cxa_pure_virtual() {
    std::fprintf(stderr, "bir: pure virtual function called\n");
    std::abort();
}

[[noreturn]] void bir_cxa_deleted_virtual() {
    std::fprintf(stderr, "bir: deleted virtual function called\n");
    std::abort();
}

char* bir_cxa_demangle(const char* mangled_name,
                       char* output_buffer,
                       size_t* length,
                       int* status) {
    if (!mangled_name) {
        if (status) *status = -3; // invalid argument
        return nullptr;
    }

    const size_t name_len = std::strlen(mangled_name);
    const size_t needed = name_len + 1;

    if (output_buffer != nullptr) {
        if (!length) {
            if (status) *status = -3;
            return nullptr;
        }
        char* out = output_buffer;
        if (*length < needed) {
            char* resized = static_cast<char*>(std::realloc(output_buffer, needed));
            if (!resized) {
                if (status) *status = -1; // allocation failure
                return nullptr;
            }
            out = resized;
            *length = needed;
        }
        std::memcpy(out, mangled_name, needed);
        if (status) *status = 0;
        return out;
    }

    // strdup fallback using malloc so caller can free() per Itanium ABI.
    char* dup = static_cast<char*>(std::malloc(needed));
    if (!dup) {
        if (status) *status = -1;
        return nullptr;
    }
    std::memcpy(dup, mangled_name, needed);
    if (length) *length = needed;
    if (status) *status = 0;
    return dup;
}

// ===========================================================================
// 2. Pure C++20 libiconv.2.dylib
// ===========================================================================

enum class IconvEncoding : uint8_t {
    Unknown = 0,
    Utf8,
    Utf16Le,
    Utf16Be,
    Utf16Auto,
    Utf32Le,
    Utf32Be,
    Ascii,
    Latin1,
};

struct BirIconvDesc {
    IconvEncoding from = IconvEncoding::Unknown;
    IconvEncoding to = IconvEncoding::Unknown;
    bool ignore_errors = false;
    bool translit = false;
    // Runtime BOM-resolved endianness for generic UTF-16 input.
    bool utf16_auto_resolved = false;
    bool utf16_auto_be = false;
};

void* const kIconvInvalid = reinterpret_cast<void*>(static_cast<uintptr_t>(-1));

std::string to_upper_ascii(const char* s, size_t len) {
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

IconvEncoding parse_iconv_encoding(const char* raw, bool* out_ignore, bool* out_translit) {
    if (!raw) return IconvEncoding::Unknown;

    std::string s = to_upper_ascii(raw, std::strlen(raw));

    // Trim leading/trailing ASCII whitespace.
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    s = s.substr(start, end - start);

    // Strip //IGNORE and //TRANSLIT suffixes in any order.
    bool ignore = false;
    bool translit = false;
    size_t slash_pos = s.find("//");
    if (slash_pos != std::string::npos) {
        std::string opts = s.substr(slash_pos);
        s.resize(slash_pos);
        size_t pos = 0;
        while (pos < opts.size()) {
            while (pos < opts.size() && opts[pos] == '/') ++pos;
            size_t next = opts.find("//", pos);
            std::string tok = (next == std::string::npos)
                                  ? opts.substr(pos)
                                  : opts.substr(pos, next - pos);
            if (tok == "IGNORE") ignore = true;
            else if (tok == "TRANSLIT") translit = true;
            if (next == std::string::npos) break;
            pos = next;
        }
    }

    if (out_ignore) *out_ignore = ignore;
    if (out_translit) *out_translit = translit;

    // Trim again after stripping options.
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();

    // Canonicalize by removing '-', '_', and '.' for alias comparison.
    std::string canon;
    canon.reserve(s.size());
    for (char c : s) {
        if (c != '-' && c != '_' && c != '.' && c != ' ') canon.push_back(c);
    }

    if (canon.empty() || canon == "CHAR" || canon == "UTF8") return IconvEncoding::Utf8;
    if (canon == "UTF16LE" || canon == "UCS2LE") return IconvEncoding::Utf16Le;
    if (canon == "UTF16BE" || canon == "UCS2BE") return IconvEncoding::Utf16Be;
    if (canon == "UTF16" || canon == "UCS2") return IconvEncoding::Utf16Auto;
    if (canon == "UTF32LE" || canon == "UCS4LE") return IconvEncoding::Utf32Le;
    if (canon == "UTF32BE" || canon == "UCS4BE") return IconvEncoding::Utf32Be;
    if (canon == "ASCII" || canon == "USASCII" || canon == "ANSIX341968" || canon == "646") {
        return IconvEncoding::Ascii;
    }
    if (canon == "ISO88591" || canon == "LATIN1" || canon == "L1" ||
        canon == "CP819" || canon == "IBM819" || canon == "ISOIR100") {
        return IconvEncoding::Latin1;
    }

    return IconvEncoding::Unknown;
}

enum class DecodeStatus : uint8_t {
    Ok = 0,
    Incomplete,
    Illegal,
};

uint16_t read_u16(const uint8_t* p, bool big_endian) {
    if (big_endian) {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    }
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t read_u32(const uint8_t* p, bool big_endian) {
    if (big_endian) {
        return (static_cast<uint32_t>(p[0]) << 24) |
               (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) |
               static_cast<uint32_t>(p[3]);
    }
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void write_u16(uint8_t* p, uint16_t v, bool big_endian) {
    if (big_endian) {
        p[0] = static_cast<uint8_t>(v >> 8);
        p[1] = static_cast<uint8_t>(v & 0xFFu);
    } else {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>(v >> 8);
    }
}

void write_u32(uint8_t* p, uint32_t v, bool big_endian) {
    if (big_endian) {
        p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[3] = static_cast<uint8_t>(v & 0xFFu);
    } else {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }
}

DecodeStatus decode_utf8(const uint8_t* in, size_t inleft, uint32_t& cp, size_t& consumed) {
    const uint8_t b0 = in[0];
    if (b0 <= 0x7Fu) {
        cp = b0;
        consumed = 1;
        return DecodeStatus::Ok;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (inleft < 2) return DecodeStatus::Incomplete;
        const uint8_t b1 = in[1];
        if ((b1 & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
        cp = ((static_cast<uint32_t>(b0 & 0x1Fu) << 6) |
              static_cast<uint32_t>(b1 & 0x3Fu));
        consumed = 2;
        return DecodeStatus::Ok;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (inleft >= 2) {
            const uint8_t b1 = in[1];
            if ((b1 & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
            if (b0 == 0xE0u && b1 < 0xA0u) return DecodeStatus::Illegal; // overlong
            if (b0 == 0xEDu && b1 >= 0xA0u) return DecodeStatus::Illegal; // UTF-16 surrogate
        }
        if (inleft < 3) return DecodeStatus::Incomplete;
        const uint8_t b1 = in[1];
        const uint8_t b2 = in[2];
        if ((b2 & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
        cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
             (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
             static_cast<uint32_t>(b2 & 0x3Fu);
        consumed = 3;
        return DecodeStatus::Ok;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (inleft >= 2) {
            const uint8_t b1 = in[1];
            if ((b1 & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
            if (b0 == 0xF0u && b1 < 0x90u) return DecodeStatus::Illegal; // overlong
            if (b0 == 0xF4u && b1 >= 0x90u) return DecodeStatus::Illegal; // > U+10FFFF
        }
        if (inleft >= 3) {
            if ((in[2] & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
        }
        if (inleft < 4) return DecodeStatus::Incomplete;
        const uint8_t b1 = in[1];
        const uint8_t b2 = in[2];
        const uint8_t b3 = in[3];
        if ((b3 & 0xC0u) != 0x80u) return DecodeStatus::Illegal;
        cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
             (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
             (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
             static_cast<uint32_t>(b3 & 0x3Fu);
        consumed = 4;
        return DecodeStatus::Ok;
    }
    return DecodeStatus::Illegal;
}

DecodeStatus decode_utf16(const uint8_t* in, size_t inleft, bool big_endian,
                          uint32_t& cp, size_t& consumed) {
    if (inleft < 2) return DecodeStatus::Incomplete;
    const uint16_t u1 = read_u16(in, big_endian);
    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
        if (inleft < 4) return DecodeStatus::Incomplete;
        const uint16_t u2 = read_u16(in + 2, big_endian);
        if (u2 < 0xDC00u || u2 > 0xDFFFu) return DecodeStatus::Illegal;
        cp = 0x10000u +
             ((static_cast<uint32_t>(u1 - 0xD800u) << 10) |
              static_cast<uint32_t>(u2 - 0xDC00u));
        consumed = 4;
        return DecodeStatus::Ok;
    }
    if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
        return DecodeStatus::Illegal;
    }
    cp = u1;
    consumed = 2;
    return DecodeStatus::Ok;
}

DecodeStatus decode_codepoint(BirIconvDesc* desc,
                              const uint8_t* in,
                              size_t inleft,
                              uint32_t& cp,
                              size_t& consumed,
                              bool& skipped_bom) {
    skipped_bom = false;
    switch (desc->from) {
        case IconvEncoding::Utf8:
            return decode_utf8(in, inleft, cp, consumed);
        case IconvEncoding::Utf16Le:
            return decode_utf16(in, inleft, false, cp, consumed);
        case IconvEncoding::Utf16Be:
            return decode_utf16(in, inleft, true, cp, consumed);
        case IconvEncoding::Utf16Auto:
            if (!desc->utf16_auto_resolved) {
                if (inleft < 2) return DecodeStatus::Incomplete;
                if (in[0] == 0xFEu && in[1] == 0xFFu) {
                    desc->utf16_auto_resolved = true;
                    desc->utf16_auto_be = true;
                    consumed = 2;
                    skipped_bom = true;
                    return DecodeStatus::Ok;
                }
                if (in[0] == 0xFFu && in[1] == 0xFEu) {
                    desc->utf16_auto_resolved = true;
                    desc->utf16_auto_be = false;
                    consumed = 2;
                    skipped_bom = true;
                    return DecodeStatus::Ok;
                }
                desc->utf16_auto_resolved = true;
                desc->utf16_auto_be = false;
            }
            return decode_utf16(in, inleft, desc->utf16_auto_be, cp, consumed);
        case IconvEncoding::Utf32Le:
        case IconvEncoding::Utf32Be: {
            if (inleft < 4) return DecodeStatus::Incomplete;
            const uint32_t v = read_u32(in, desc->from == IconvEncoding::Utf32Be);
            if (v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu)) {
                return DecodeStatus::Illegal;
            }
            cp = v;
            consumed = 4;
            return DecodeStatus::Ok;
        }
        case IconvEncoding::Ascii:
            if (in[0] > 0x7Fu) return DecodeStatus::Illegal;
            cp = in[0];
            consumed = 1;
            return DecodeStatus::Ok;
        case IconvEncoding::Latin1:
            cp = in[0];
            consumed = 1;
            return DecodeStatus::Ok;
        case IconvEncoding::Unknown:
            break;
    }
    return DecodeStatus::Illegal;
}

size_t illegal_skip_unit(IconvEncoding enc, size_t inleft) {
    switch (enc) {
        case IconvEncoding::Utf16Le:
        case IconvEncoding::Utf16Be:
        case IconvEncoding::Utf16Auto:
            return inleft >= 2 ? 2 : inleft;
        case IconvEncoding::Utf32Le:
        case IconvEncoding::Utf32Be:
            return inleft >= 4 ? 4 : inleft;
        default:
            return 1;
    }
}

enum class EncodeStatus : uint8_t {
    Ok = 0,
    TooBig,
    Unconvertible,
};

EncodeStatus encode_codepoint(const BirIconvDesc* desc,
                              uint32_t cp,
                              uint8_t* out,
                              size_t outleft,
                              size_t& produced,
                              bool& non_reversible) {
    non_reversible = false;
    produced = 0;

    switch (desc->to) {
        case IconvEncoding::Utf8: {
            if (cp <= 0x7Fu) {
                if (outleft < 1) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(cp);
                produced = 1;
                return EncodeStatus::Ok;
            }
            if (cp <= 0x7FFu) {
                if (outleft < 2) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(0xC0u | (cp >> 6));
                out[1] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
                produced = 2;
                return EncodeStatus::Ok;
            }
            if (cp <= 0xFFFFu) {
                if (outleft < 3) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(0xE0u | (cp >> 12));
                out[1] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
                out[2] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
                produced = 3;
                return EncodeStatus::Ok;
            }
            if (cp <= 0x10FFFFu) {
                if (outleft < 4) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(0xF0u | (cp >> 18));
                out[1] = static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu));
                out[2] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
                out[3] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
                produced = 4;
                return EncodeStatus::Ok;
            }
            return EncodeStatus::Unconvertible;
        }
        case IconvEncoding::Utf16Le:
        case IconvEncoding::Utf16Be:
        case IconvEncoding::Utf16Auto: {
            const bool be = (desc->to == IconvEncoding::Utf16Be);
            if (cp <= 0xFFFFu) {
                if (outleft < 2) return EncodeStatus::TooBig;
                write_u16(out, static_cast<uint16_t>(cp), be);
                produced = 2;
                return EncodeStatus::Ok;
            }
            if (cp <= 0x10FFFFu) {
                if (outleft < 4) return EncodeStatus::TooBig;
                const uint32_t v = cp - 0x10000u;
                const uint16_t hi = static_cast<uint16_t>(0xD800u | (v >> 10));
                const uint16_t lo = static_cast<uint16_t>(0xDC00u | (v & 0x3FFu));
                write_u16(out, hi, be);
                write_u16(out + 2, lo, be);
                produced = 4;
                return EncodeStatus::Ok;
            }
            return EncodeStatus::Unconvertible;
        }
        case IconvEncoding::Utf32Le:
        case IconvEncoding::Utf32Be: {
            if (outleft < 4) return EncodeStatus::TooBig;
            write_u32(out, cp, desc->to == IconvEncoding::Utf32Be);
            produced = 4;
            return EncodeStatus::Ok;
        }
        case IconvEncoding::Ascii: {
            if (cp <= 0x7Fu) {
                if (outleft < 1) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(cp);
                produced = 1;
                return EncodeStatus::Ok;
            }
            if (desc->ignore_errors) {
                non_reversible = true;
                produced = 0;
                return EncodeStatus::Ok;
            }
            if (desc->translit) {
                if (outleft < 1) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>('?');
                produced = 1;
                non_reversible = true;
                return EncodeStatus::Ok;
            }
            return EncodeStatus::Unconvertible;
        }
        case IconvEncoding::Latin1: {
            if (cp <= 0xFFu) {
                if (outleft < 1) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>(cp);
                produced = 1;
                return EncodeStatus::Ok;
            }
            if (desc->ignore_errors) {
                non_reversible = true;
                produced = 0;
                return EncodeStatus::Ok;
            }
            if (desc->translit) {
                if (outleft < 1) return EncodeStatus::TooBig;
                out[0] = static_cast<uint8_t>('?');
                produced = 1;
                non_reversible = true;
                return EncodeStatus::Ok;
            }
            return EncodeStatus::Unconvertible;
        }
        case IconvEncoding::Unknown:
            break;
    }
    return EncodeStatus::Unconvertible;
}

void* bir_iconv_open(const char* tocode, const char* fromcode) {
    bool to_ignore = false;
    bool to_translit = false;
    bool from_ignore = false;
    bool from_translit = false;

    const IconvEncoding to_enc = parse_iconv_encoding(tocode, &to_ignore, &to_translit);
    const IconvEncoding from_enc = parse_iconv_encoding(fromcode, &from_ignore, &from_translit);

    if (to_enc == IconvEncoding::Unknown || from_enc == IconvEncoding::Unknown) {
        errno = EINVAL;
        return kIconvInvalid;
    }

    auto* desc = new (std::nothrow) BirIconvDesc();
    if (!desc) {
        errno = ENOMEM;
        return kIconvInvalid;
    }
    desc->from = from_enc;
    desc->to = to_enc;
    desc->ignore_errors = to_ignore || from_ignore;
    desc->translit = to_translit;
    return desc;
}

size_t bir_iconv(void* cd,
                 char** inbuf,
                 size_t* inbytesleft,
                 char** outbuf,
                 size_t* outbytesleft) {
    if (!cd || cd == kIconvInvalid) {
        errno = EBADF;
        return static_cast<size_t>(-1);
    }

    auto* desc = static_cast<BirIconvDesc*>(cd);

    // POSIX reset call when inbuf == nullptr or *inbuf == nullptr.
    if (!inbuf || !*inbuf) {
        desc->utf16_auto_resolved = false;
        desc->utf16_auto_be = false;
        return 0;
    }

    if (!inbytesleft || !outbuf || !*outbuf || !outbytesleft) {
        errno = EINVAL;
        return static_cast<size_t>(-1);
    }

    size_t non_reversible = 0;

    while (*inbytesleft > 0) {
        const auto* in_ptr = reinterpret_cast<const uint8_t*>(*inbuf);
        uint32_t cp = 0;
        size_t consumed = 0;
        bool skipped_bom = false;

        const DecodeStatus ds = decode_codepoint(
            desc, in_ptr, *inbytesleft, cp, consumed, skipped_bom);

        if (ds == DecodeStatus::Incomplete) {
            errno = EINVAL;
            return static_cast<size_t>(-1);
        }
        if (ds == DecodeStatus::Illegal) {
            if (desc->ignore_errors) {
                const size_t skip = illegal_skip_unit(desc->from, *inbytesleft);
                *inbuf += skip;
                *inbytesleft -= skip;
                ++non_reversible;
                continue;
            }
            errno = EILSEQ;
            return static_cast<size_t>(-1);
        }

        if (skipped_bom) {
            *inbuf += consumed;
            *inbytesleft -= consumed;
            continue;
        }

        auto* out_ptr = reinterpret_cast<uint8_t*>(*outbuf);
        size_t produced = 0;
        bool lossy = false;
        const EncodeStatus es = encode_codepoint(
            desc, cp, out_ptr, *outbytesleft, produced, lossy);

        if (es == EncodeStatus::TooBig) {
            errno = E2BIG;
            return static_cast<size_t>(-1);
        }
        if (es == EncodeStatus::Unconvertible) {
            errno = EILSEQ;
            return static_cast<size_t>(-1);
        }

        *inbuf += consumed;
        *inbytesleft -= consumed;
        *outbuf += produced;
        *outbytesleft -= produced;
        if (lossy) ++non_reversible;
    }

    return non_reversible;
}

int bir_iconv_close(void* cd) {
    if (!cd || cd == kIconvInvalid) {
        errno = EBADF;
        return -1;
    }
    delete static_cast<BirIconvDesc*>(cd);
    return 0;
}

// ===========================================================================
// 3. Clean-Room libxml2.2.dylib DOM Subset (Zero external -lxml2)
// ===========================================================================
// Field layout matches libxml2 64-bit ABI (xmlNode / xmlAttr / xmlDoc) so both
// API calls and direct struct dereferences (node->name, children, next, type,
// content, properties) behave identically to Apple's libxml2.2.dylib.

enum BirXmlElementType : int {
    kXmlElementNode      = 1,
    kXmlAttributeNode    = 2,
    kXmlTextNode         = 3,
    kXmlCDataSectionNode = 4,
    kXmlEntityRefNode    = 5,
    kXmlEntityNode       = 6,
    kXmlPiNode           = 7,
    kXmlCommentNode      = 8,
    kXmlDocumentNode     = 9,
};

struct BirXmlNode;
struct BirXmlAttr;
struct BirXmlDoc;

struct BirXmlNode {
    void*             _private   = nullptr;
    BirXmlElementType type       = kXmlElementNode;
    const uint8_t*    name       = nullptr;
    BirXmlNode*       children   = nullptr;
    BirXmlNode*       last       = nullptr;
    BirXmlNode*       parent     = nullptr;
    BirXmlNode*       next       = nullptr;
    BirXmlNode*       prev       = nullptr;
    BirXmlDoc*        doc        = nullptr;
    void*             ns         = nullptr;
    uint8_t*          content    = nullptr;
    BirXmlAttr*       properties = nullptr;
    void*             nsDef      = nullptr;
    void*             psvi       = nullptr;
    unsigned short    line       = 0;
    unsigned short    extra      = 0;
};

struct BirXmlAttr {
    void*             _private = nullptr;
    BirXmlElementType type     = kXmlAttributeNode;
    const uint8_t*    name     = nullptr;
    BirXmlNode*       children = nullptr; // text node containing decoded value
    BirXmlNode*       last     = nullptr;
    BirXmlNode*       parent   = nullptr;
    BirXmlAttr*       next     = nullptr;
    BirXmlAttr*       prev     = nullptr;
    BirXmlDoc*        doc      = nullptr;
    void*             ns       = nullptr;
    int               atype    = 0;
    void*             psvi     = nullptr;
};

struct BirXmlDoc {
    void*             _private    = nullptr;
    BirXmlElementType type        = kXmlDocumentNode;
    char*             name        = nullptr;
    BirXmlNode*       children    = nullptr;
    BirXmlNode*       last        = nullptr;
    BirXmlNode*       parent      = nullptr;
    BirXmlNode*       next        = nullptr;
    BirXmlNode*       prev        = nullptr;
    BirXmlDoc*        doc         = nullptr;
    int               compression = -1;
    int               standalone  = -1;
    void*             intSubset   = nullptr;
    void*             extSubset   = nullptr;
    void*             oldNs       = nullptr;
    const uint8_t*    version     = nullptr;
    const uint8_t*    encoding    = nullptr;
    void*             ids         = nullptr;
    void*             refs        = nullptr;
    const uint8_t*    URL         = nullptr;
    int               charset     = 1; // XML_CHAR_ENCODING_UTF8
    void*             dict        = nullptr;
    void*             psvi        = nullptr;
    int               parseFlags  = 0;
    int               properties  = 1; // XML_DOC_WELLFORMED
};

constexpr int kXmlParseRecover = 1 << 0;
constexpr size_t kXmlMaxNestingDepth = 512;

uint8_t* xml_malloc_copy(const char* src, size_t len) {
    auto* p = static_cast<uint8_t*>(std::malloc(len + 1));
    if (!p) return nullptr;
    if (len > 0) std::memcpy(p, src, len);
    p[len] = '\0';
    return p;
}

uint8_t* xml_malloc_copy(const std::string& s) {
    return xml_malloc_copy(s.data(), s.size());
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return;
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string decode_xml_entities(const char* data, size_t len) {
    std::string out;
    out.reserve(len);
    size_t i = 0;
    while (i < len) {
        if (data[i] != '&') {
            out.push_back(data[i++]);
            continue;
        }
        size_t semi = i + 1;
        while (semi < len && data[semi] != ';' && semi - i < 16) ++semi;
        if (semi >= len || data[semi] != ';') {
            out.push_back(data[i++]);
            continue;
        }
        const size_t elen = semi - (i + 1);
        const char* ent = data + i + 1;
        if (elen == 3 && std::memcmp(ent, "amp", 3) == 0) {
            out.push_back('&');
        } else if (elen == 2 && std::memcmp(ent, "lt", 2) == 0) {
            out.push_back('<');
        } else if (elen == 2 && std::memcmp(ent, "gt", 2) == 0) {
            out.push_back('>');
        } else if (elen == 4 && std::memcmp(ent, "quot", 4) == 0) {
            out.push_back('"');
        } else if (elen == 4 && std::memcmp(ent, "apos", 4) == 0) {
            out.push_back('\'');
        } else if (elen >= 2 && ent[0] == '#') {
            uint32_t cp = 0;
            bool ok = true;
            if (ent[1] == 'x' || ent[1] == 'X') {
                if (elen < 3) ok = false;
                for (size_t k = 2; k < elen && ok; ++k) {
                    const char c = ent[k];
                    uint32_t d = 0;
                    if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
                    else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + (c - 'a'));
                    else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + (c - 'A'));
                    else { ok = false; break; }
                    if (cp > 0x10FFFFu) { ok = false; break; }
                    cp = (cp << 4) | d;
                }
            } else {
                for (size_t k = 1; k < elen && ok; ++k) {
                    const char c = ent[k];
                    if (c < '0' || c > '9') { ok = false; break; }
                    if (cp > 0x10FFFFu) { ok = false; break; }
                    cp = cp * 10u + static_cast<uint32_t>(c - '0');
                }
            }
            if (ok && cp > 0 && cp <= 0x10FFFFu) {
                append_utf8_cp(out, cp);
            } else {
                out.append(data + i, semi - i + 1);
            }
        } else {
            out.append(data + i, semi - i + 1);
        }
        i = semi + 1;
    }
    return out;
}

bool is_xml_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool is_xml_name_start(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           c == '_' || c == ':' || c >= 0x80u;
}

bool is_xml_name_char(unsigned char c) {
    return is_xml_name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

void attach_child_node(BirXmlDoc* doc, BirXmlNode* parent, BirXmlNode* child) {
    child->doc = doc;
    child->parent = parent;
    if (parent) {
        if (!parent->children) {
            parent->children = child;
            parent->last = child;
        } else {
            child->prev = parent->last;
            parent->last->next = child;
            parent->last = child;
        }
    } else {
        if (!doc->children) {
            doc->children = child;
            doc->last = child;
        } else {
            child->prev = doc->last;
            doc->last->next = child;
            doc->last = child;
        }
    }
}

void attach_attr(BirXmlDoc* doc, BirXmlNode* elem, const std::string& name, const std::string& val) {
    auto* attr = new (std::nothrow) BirXmlAttr();
    auto* txt = new (std::nothrow) BirXmlNode();
    if (!attr || !txt) {
        delete attr;
        delete txt;
        return;
    }

    txt->type = kXmlTextNode;
    txt->name = xml_malloc_copy("text", 4);
    txt->content = xml_malloc_copy(val);
    txt->doc = doc;
    txt->parent = reinterpret_cast<BirXmlNode*>(attr);

    attr->type = kXmlAttributeNode;
    attr->name = xml_malloc_copy(name);
    attr->children = txt;
    attr->last = txt;
    attr->parent = elem;
    attr->doc = doc;

    if (!elem->properties) {
        elem->properties = attr;
    } else {
        BirXmlAttr* tail = elem->properties;
        while (tail->next) tail = tail->next;
        tail->next = attr;
        attr->prev = tail;
    }
}

void free_xml_attr_list(BirXmlAttr* attr) {
    while (attr) {
        BirXmlAttr* next = attr->next;
        if (attr->children) {
            BirXmlNode* c = attr->children;
            while (c) {
                BirXmlNode* cn = c->next;
                std::free(const_cast<uint8_t*>(c->name));
                std::free(c->content);
                delete c;
                c = cn;
            }
        }
        std::free(const_cast<uint8_t*>(attr->name));
        delete attr;
        attr = next;
    }
}

void free_xml_node_tree(BirXmlNode* root) {
    if (!root) return;
    std::vector<BirXmlNode*> stack;
    for (BirXmlNode* cur = root; cur != nullptr; cur = cur->next) {
        stack.push_back(cur);
    }
    while (!stack.empty()) {
        BirXmlNode* n = stack.back();
        stack.pop_back();
        for (BirXmlNode* ch = n->children; ch != nullptr; ch = ch->next) {
            stack.push_back(ch);
        }
        free_xml_attr_list(n->properties);
        std::free(const_cast<uint8_t*>(n->name));
        std::free(n->content);
        delete n;
    }
}

void bir_xml_free_doc(void* raw_doc) {
    if (!raw_doc) return;
    auto* doc = static_cast<BirXmlDoc*>(raw_doc);
    free_xml_node_tree(doc->children);
    std::free(doc->name);
    std::free(const_cast<uint8_t*>(doc->version));
    std::free(const_cast<uint8_t*>(doc->encoding));
    std::free(const_cast<uint8_t*>(doc->URL));
    delete doc;
}

bool transcode_to_utf8_if_needed(const char* buffer,
                                 size_t size,
                                 const char* encoding,
                                 std::string& converted) {
    const char* src_enc = nullptr;
    if (encoding && encoding[0] != '\0') {
        const IconvEncoding enc = parse_iconv_encoding(encoding, nullptr, nullptr);
        if (enc != IconvEncoding::Unknown && enc != IconvEncoding::Utf8 && enc != IconvEncoding::Ascii) {
            src_enc = encoding;
        }
    } else if (size >= 2) {
        const auto b0 = static_cast<uint8_t>(buffer[0]);
        const auto b1 = static_cast<uint8_t>(buffer[1]);
        if (b0 == 0xFFu && b1 == 0xFEu) src_enc = "UTF-16";
        else if (b0 == 0xFEu && b1 == 0xFFu) src_enc = "UTF-16";
    }

    if (!src_enc) return false;

    void* cd = bir_iconv_open("UTF-8//IGNORE", src_enc);
    if (cd == kIconvInvalid) return false;

    converted.resize(size * 4 + 16);
    char* in_p = const_cast<char*>(buffer);
    size_t in_left = size;
    char* out_p = converted.data();
    size_t out_left = converted.size();
    const size_t rc = bir_iconv(cd, &in_p, &in_left, &out_p, &out_left);
    bir_iconv_close(cd);
    if (rc == static_cast<size_t>(-1)) {
        converted.clear();
        return false;
    }
    converted.resize(converted.size() - out_left);
    return true;
}

void* bir_xml_read_memory(const char* buffer,
                          int size,
                          const char* url,
                          const char* encoding,
                          int options) {
    if (!buffer || size <= 0) return nullptr;

    const bool recover = (options & kXmlParseRecover) != 0;
    std::string transcoded;
    const char* data = buffer;
    size_t len = static_cast<size_t>(size);

    if (transcode_to_utf8_if_needed(buffer, len, encoding, transcoded)) {
        data = transcoded.data();
        len = transcoded.size();
    }

    size_t pos = 0;
    // Skip UTF-8 BOM if present.
    if (len >= 3 &&
        static_cast<uint8_t>(data[0]) == 0xEFu &&
        static_cast<uint8_t>(data[1]) == 0xBBu &&
        static_cast<uint8_t>(data[2]) == 0xBFu) {
        pos = 3;
    }

    auto* doc = new (std::nothrow) BirXmlDoc();
    if (!doc) return nullptr;
    doc->doc = doc;
    doc->parseFlags = options;
    if (url && url[0] != '\0') {
        doc->URL = xml_malloc_copy(url, std::strlen(url));
    }
    if (encoding && encoding[0] != '\0') {
        doc->encoding = xml_malloc_copy(encoding, std::strlen(encoding));
    }

    auto advance_pos = [&](size_t next, unsigned short& line_num) {
        while (pos < next) {
            if (data[pos] == '\n' && line_num < 65535u) ++line_num;
            ++pos;
        }
    };

    std::vector<BirXmlNode*> stack;
    unsigned short line = 1;
    bool has_root = false;

    while (pos < len) {
        if (data[pos] != '<') {
            const size_t text_start = pos;
            const unsigned short text_line = line;
            while (pos < len && data[pos] != '<') {
                if (data[pos] == '\n' && line < 65535u) ++line;
                ++pos;
            }
            if (!stack.empty()) {
                std::string decoded = decode_xml_entities(data + text_start, pos - text_start);
                if (!decoded.empty()) {
                    auto* txt = new (std::nothrow) BirXmlNode();
                    if (!txt) {
                        bir_xml_free_doc(doc);
                        return nullptr;
                    }
                    txt->type = kXmlTextNode;
                    txt->name = xml_malloc_copy("text", 4);
                    txt->content = xml_malloc_copy(decoded);
                    txt->line = text_line;
                    attach_child_node(doc, stack.back(), txt);
                }
            }
            continue;
        }

        // Comment: <!-- ... -->
        if (pos + 4 <= len && std::memcmp(data + pos, "<!--", 4) == 0) {
            advance_pos(pos + 4, line);
            bool closed = false;
            while (pos + 3 <= len) {
                if (std::memcmp(data + pos, "-->", 3) == 0) {
                    advance_pos(pos + 3, line);
                    closed = true;
                    break;
                }
                advance_pos(pos + 1, line);
            }
            if (!closed && !recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            }
            continue;
        }

        // CDATA: <![CDATA[ ... ]]>
        if (pos + 9 <= len && std::memcmp(data + pos, "<![CDATA[", 9) == 0) {
            const unsigned short cdata_line = line;
            advance_pos(pos + 9, line);
            const size_t cdata_start = pos;
            bool closed = false;
            while (pos + 3 <= len) {
                if (std::memcmp(data + pos, "]]>", 3) == 0) {
                    const size_t cdata_len = pos - cdata_start;
                    if (!stack.empty()) {
                        auto* cd = new (std::nothrow) BirXmlNode();
                        if (!cd) {
                            bir_xml_free_doc(doc);
                            return nullptr;
                        }
                        cd->type = kXmlCDataSectionNode;
                        cd->name = xml_malloc_copy("cdata", 5);
                        cd->content = xml_malloc_copy(data + cdata_start, cdata_len);
                        cd->line = cdata_line;
                        attach_child_node(doc, stack.back(), cd);
                    }
                    advance_pos(pos + 3, line);
                    closed = true;
                    break;
                }
                advance_pos(pos + 1, line);
            }
            if (!closed && !recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            }
            continue;
        }

        // Processing instruction or XML declaration: <? ... ?>
        if (pos + 2 <= len && data[pos + 1] == '?') {
            advance_pos(pos + 2, line);
            const size_t pi_start = pos;
            bool closed = false;
            while (pos + 2 <= len) {
                if (data[pos] == '?' && data[pos + 1] == '>') {
                    const std::string pi_body(data + pi_start, pos - pi_start);
                    if (pi_body.size() >= 3 &&
                        std::tolower(static_cast<unsigned char>(pi_body[0])) == 'x' &&
                        std::tolower(static_cast<unsigned char>(pi_body[1])) == 'm' &&
                        std::tolower(static_cast<unsigned char>(pi_body[2])) == 'l') {
                        if (!doc->version) doc->version = xml_malloc_copy("1.0", 3);
                    }
                    advance_pos(pos + 2, line);
                    closed = true;
                    break;
                }
                advance_pos(pos + 1, line);
            }
            if (!closed && !recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            }
            continue;
        }

        // DOCTYPE / declaration: <! ... > (supports internal subset [...])
        if (pos + 2 <= len && data[pos + 1] == '!') {
            advance_pos(pos + 2, line);
            int bracket_depth = 0;
            char quote = '\0';
            bool closed = false;
            while (pos < len) {
                const char c = data[pos];
                if (quote != '\0') {
                    if (c == quote) quote = '\0';
                } else {
                    if (c == '"' || c == '\'') quote = c;
                    else if (c == '[') ++bracket_depth;
                    else if (c == ']' && bracket_depth > 0) --bracket_depth;
                    else if (c == '>' && bracket_depth == 0) {
                        advance_pos(pos + 1, line);
                        closed = true;
                        break;
                    }
                }
                advance_pos(pos + 1, line);
            }
            if (!closed && !recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            }
            continue;
        }

        // Closing tag: </name>
        if (pos + 2 <= len && data[pos + 1] == '/') {
            advance_pos(pos + 2, line);
            while (pos < len && is_xml_ws(data[pos])) advance_pos(pos + 1, line);
            const size_t name_start = pos;
            while (pos < len && is_xml_name_char(static_cast<unsigned char>(data[pos]))) {
                ++pos;
            }
            const std::string close_name(data + name_start, pos - name_start);
            while (pos < len && is_xml_ws(data[pos])) advance_pos(pos + 1, line);
            if (pos >= len || data[pos] != '>') {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                while (pos < len && data[pos] != '>') advance_pos(pos + 1, line);
                if (pos < len) advance_pos(pos + 1, line);
            } else {
                advance_pos(pos + 1, line);
            }

            if (stack.empty()) {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                continue;
            }

            const char* top_name = reinterpret_cast<const char*>(stack.back()->name);
            if (top_name && close_name == top_name) {
                stack.pop_back();
            } else if (!recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            } else {
                for (size_t k = stack.size(); k > 0; --k) {
                    const char* nm = reinterpret_cast<const char*>(stack[k - 1]->name);
                    if (nm && close_name == nm) {
                        stack.resize(k - 1);
                        break;
                    }
                }
            }
            continue;
        }

        // Opening or self-closing element tag: <name attr="val" ... [/]>
        const unsigned short elem_line = line;
        advance_pos(pos + 1, line); // consume '<'
        if (pos >= len || !is_xml_name_start(static_cast<unsigned char>(data[pos]))) {
            if (!recover) {
                bir_xml_free_doc(doc);
                return nullptr;
            }
            continue;
        }

        const size_t name_start = pos;
        while (pos < len && is_xml_name_char(static_cast<unsigned char>(data[pos]))) {
            ++pos;
        }
        const std::string tag_name(data + name_start, pos - name_start);

        if (stack.size() >= kXmlMaxNestingDepth) {
            bir_xml_free_doc(doc);
            return nullptr;
        }

        auto* elem = new (std::nothrow) BirXmlNode();
        if (!elem) {
            bir_xml_free_doc(doc);
            return nullptr;
        }
        elem->type = kXmlElementNode;
        elem->name = xml_malloc_copy(tag_name);
        elem->line = elem_line;

        BirXmlNode* parent = stack.empty() ? nullptr : stack.back();
        attach_child_node(doc, parent, elem);
        if (!parent) has_root = true;

        bool self_closing = false;
        bool tag_closed = false;

        while (pos < len) {
            while (pos < len && is_xml_ws(data[pos])) advance_pos(pos + 1, line);
            if (pos >= len) break;

            if (data[pos] == '>') {
                advance_pos(pos + 1, line);
                tag_closed = true;
                break;
            }
            if (data[pos] == '/' && pos + 1 < len && data[pos + 1] == '>') {
                advance_pos(pos + 2, line);
                self_closing = true;
                tag_closed = true;
                break;
            }

            if (!is_xml_name_start(static_cast<unsigned char>(data[pos]))) {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                advance_pos(pos + 1, line);
                continue;
            }

            const size_t attr_start = pos;
            while (pos < len && is_xml_name_char(static_cast<unsigned char>(data[pos]))) {
                ++pos;
            }
            const std::string attr_name(data + attr_start, pos - attr_start);

            while (pos < len && is_xml_ws(data[pos])) advance_pos(pos + 1, line);
            if (pos >= len || data[pos] != '=') {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                attach_attr(doc, elem, attr_name, std::string());
                continue;
            }
            advance_pos(pos + 1, line); // consume '='
            while (pos < len && is_xml_ws(data[pos])) advance_pos(pos + 1, line);

            if (pos >= len || (data[pos] != '"' && data[pos] != '\'')) {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                const size_t vstart = pos;
                while (pos < len && !is_xml_ws(data[pos]) && data[pos] != '>' && data[pos] != '/') {
                    ++pos;
                }
                attach_attr(doc, elem, attr_name, decode_xml_entities(data + vstart, pos - vstart));
                continue;
            }

            const char quote = data[pos];
            advance_pos(pos + 1, line);
            const size_t vstart = pos;
            while (pos < len && data[pos] != quote) {
                if (data[pos] == '\n' && line < 65535u) ++line;
                ++pos;
            }
            if (pos >= len) {
                if (!recover) {
                    bir_xml_free_doc(doc);
                    return nullptr;
                }
                attach_attr(doc, elem, attr_name, decode_xml_entities(data + vstart, pos - vstart));
                break;
            }
            const size_t vlen = pos - vstart;
            advance_pos(pos + 1, line); // consume closing quote
            attach_attr(doc, elem, attr_name, decode_xml_entities(data + vstart, vlen));
        }

        if (!tag_closed && !recover) {
            bir_xml_free_doc(doc);
            return nullptr;
        }

        if (!self_closing) {
            stack.push_back(elem);
        }
    }

    if (!has_root || (!stack.empty() && !recover)) {
        bir_xml_free_doc(doc);
        return nullptr;
    }

    return doc;
}

void* bir_xml_parse_memory(const char* buffer, int size) {
    return bir_xml_read_memory(buffer, size, nullptr, nullptr, 0);
}

void* bir_xml_read_doc(const uint8_t* cur, const char* url, const char* encoding, int options) {
    if (!cur) return nullptr;
    const char* s = reinterpret_cast<const char*>(cur);
    return bir_xml_read_memory(s, static_cast<int>(std::strlen(s)), url, encoding, options);
}

void* bir_xml_doc_get_root_element(void* raw_doc) {
    if (!raw_doc) return nullptr;
    auto* doc = static_cast<BirXmlDoc*>(raw_doc);
    for (BirXmlNode* cur = doc->children; cur != nullptr; cur = cur->next) {
        if (cur->type == kXmlElementNode) return cur;
    }
    return nullptr;
}

void collect_node_text(const BirXmlNode* node, std::string& acc) {
    if (!node) return;
    // Iterative DFS in document order so arbitrarily nested trees never overflow stack.
    std::vector<const BirXmlNode*> stack;
    stack.push_back(node);
    while (!stack.empty()) {
        const BirXmlNode* cur = stack.back();
        stack.pop_back();
        if (cur->type == kXmlTextNode || cur->type == kXmlCDataSectionNode) {
            if (cur->content) {
                acc.append(reinterpret_cast<const char*>(cur->content));
            }
            continue;
        }
        if (cur->type == kXmlElementNode ||
            cur->type == kXmlDocumentNode ||
            cur->type == kXmlAttributeNode) {
            // Push children in reverse order so leftmost child is visited first.
            std::vector<const BirXmlNode*> rev;
            for (const BirXmlNode* ch = cur->children; ch != nullptr; ch = ch->next) {
                rev.push_back(ch);
            }
            for (size_t i = rev.size(); i > 0; --i) {
                stack.push_back(rev[i - 1]);
            }
        }
    }
}

uint8_t* bir_xml_node_get_content(void* raw_node) {
    if (!raw_node) return nullptr;
    const auto* node = static_cast<const BirXmlNode*>(raw_node);

    if (node->type == kXmlTextNode ||
        node->type == kXmlCDataSectionNode ||
        node->type == kXmlCommentNode ||
        node->type == kXmlPiNode) {
        if (!node->content) return xml_malloc_copy("", 0);
        const char* s = reinterpret_cast<const char*>(node->content);
        return xml_malloc_copy(s, std::strlen(s));
    }

    std::string acc;
    collect_node_text(node, acc);
    return xml_malloc_copy(acc);
}

BirXmlAttr* bir_xml_has_prop(void* raw_node, const uint8_t* name) {
    if (!raw_node || !name) return nullptr;
    const auto* node = static_cast<const BirXmlNode*>(raw_node);
    if (node->type != kXmlElementNode) return nullptr;
    const char* target = reinterpret_cast<const char*>(name);
    for (BirXmlAttr* attr = node->properties; attr != nullptr; attr = attr->next) {
        if (attr->name && std::strcmp(reinterpret_cast<const char*>(attr->name), target) == 0) {
            return attr;
        }
    }
    return nullptr;
}

uint8_t* bir_xml_get_prop(void* raw_node, const uint8_t* name) {
    BirXmlAttr* attr = bir_xml_has_prop(raw_node, name);
    if (!attr) return nullptr;
    if (attr->children && attr->children->content) {
        const char* val = reinterpret_cast<const char*>(attr->children->content);
        return xml_malloc_copy(val, std::strlen(val));
    }
    return xml_malloc_copy("", 0);
}

void bir_xml_free(void* ptr) {
    std::free(ptr);
}

using BirXmlFreeFunc = void (*)(void*);
BirXmlFreeFunc g_xml_free_func = bir_xml_free;

BirXmlFreeFunc* bir_xml_free_getter() {
    return &g_xml_free_func;
}

void bir_xml_cleanup_parser() {}
void bir_xml_init_parser() {}
void bir_xml_check_version(int) {}

int bir_xml_strcmp(const uint8_t* str1, const uint8_t* str2) {
    if (str1 == str2) return 0;
    if (!str1) return -1;
    if (!str2) return 1;
    return std::strcmp(reinterpret_cast<const char*>(str1),
                       reinterpret_cast<const char*>(str2));
}

int bir_xml_str_equal(const uint8_t* str1, const uint8_t* str2) {
    return bir_xml_strcmp(str1, str2) == 0 ? 1 : 0;
}

int bir_xml_strlen(const uint8_t* str) {
    if (!str) return 0;
    return static_cast<int>(std::strlen(reinterpret_cast<const char*>(str)));
}

uint8_t* bir_xml_strdup(const uint8_t* cur) {
    if (!cur) return nullptr;
    const char* s = reinterpret_cast<const char*>(cur);
    return xml_malloc_copy(s, std::strlen(s));
}

unsigned long bir_xml_child_element_count(void* raw_parent) {
    if (!raw_parent) return 0;
    const auto* parent = static_cast<const BirXmlNode*>(raw_parent);
    unsigned long count = 0;
    for (const BirXmlNode* cur = parent->children; cur != nullptr; cur = cur->next) {
        if (cur->type == kXmlElementNode) ++count;
    }
    return count;
}

void* bir_xml_first_element_child(void* raw_parent) {
    if (!raw_parent) return nullptr;
    const auto* parent = static_cast<const BirXmlNode*>(raw_parent);
    for (BirXmlNode* cur = parent->children; cur != nullptr; cur = cur->next) {
        if (cur->type == kXmlElementNode) return cur;
    }
    return nullptr;
}

void* bir_xml_next_element_sibling(void* raw_node) {
    if (!raw_node) return nullptr;
    const auto* node = static_cast<const BirXmlNode*>(raw_node);
    for (BirXmlNode* cur = node->next; cur != nullptr; cur = cur->next) {
        if (cur->type == kXmlElementNode) return cur;
    }
    return nullptr;
}

// ===========================================================================
// 4. Symbol Resolver
// ===========================================================================

void* resolve_exact(const char* s) {
    // Itanium / ARM64 libc++abi
    if (std::strcmp(s, "__cxa_guard_acquire") == 0) return reinterpret_cast<void*>(bir_cxa_guard_acquire);
    if (std::strcmp(s, "__cxa_guard_release") == 0) return reinterpret_cast<void*>(bir_cxa_guard_release);
    if (std::strcmp(s, "__cxa_guard_abort") == 0) return reinterpret_cast<void*>(bir_cxa_guard_abort);
    if (std::strcmp(s, "__cxa_atexit") == 0) return reinterpret_cast<void*>(bir_cxa_atexit);
    if (std::strcmp(s, "__cxa_finalize") == 0) return reinterpret_cast<void*>(bir_cxa_finalize);
    if (std::strcmp(s, "__cxa_pure_virtual") == 0) return reinterpret_cast<void*>(bir_cxa_pure_virtual);
    if (std::strcmp(s, "__cxa_deleted_virtual") == 0) return reinterpret_cast<void*>(bir_cxa_deleted_virtual);
    if (std::strcmp(s, "__cxa_demangle") == 0) return reinterpret_cast<void*>(bir_cxa_demangle);

    // Pure C++20 libiconv.2.dylib (both iconv_* and Darwin libiconv_* aliases)
    if (std::strcmp(s, "iconv_open") == 0) return reinterpret_cast<void*>(bir_iconv_open);
    if (std::strcmp(s, "libiconv_open") == 0) return reinterpret_cast<void*>(bir_iconv_open);
    if (std::strcmp(s, "iconv") == 0) return reinterpret_cast<void*>(bir_iconv);
    if (std::strcmp(s, "libiconv") == 0) return reinterpret_cast<void*>(bir_iconv);
    if (std::strcmp(s, "iconv_close") == 0) return reinterpret_cast<void*>(bir_iconv_close);
    if (std::strcmp(s, "libiconv_close") == 0) return reinterpret_cast<void*>(bir_iconv_close);

    // Clean-room libxml2.2.dylib DOM subset
    if (std::strcmp(s, "xmlReadMemory") == 0) return reinterpret_cast<void*>(bir_xml_read_memory);
    if (std::strcmp(s, "xmlParseMemory") == 0) return reinterpret_cast<void*>(bir_xml_parse_memory);
    if (std::strcmp(s, "xmlReadDoc") == 0) return reinterpret_cast<void*>(bir_xml_read_doc);
    if (std::strcmp(s, "xmlDocGetRootElement") == 0) return reinterpret_cast<void*>(bir_xml_doc_get_root_element);
    if (std::strcmp(s, "xmlNodeGetContent") == 0) return reinterpret_cast<void*>(bir_xml_node_get_content);
    if (std::strcmp(s, "xmlGetProp") == 0) return reinterpret_cast<void*>(bir_xml_get_prop);
    if (std::strcmp(s, "xmlGetNoNsProp") == 0) return reinterpret_cast<void*>(bir_xml_get_prop);
    if (std::strcmp(s, "xmlHasProp") == 0) return reinterpret_cast<void*>(bir_xml_has_prop);
    if (std::strcmp(s, "xmlFreeDoc") == 0) return reinterpret_cast<void*>(bir_xml_free_doc);
    if (std::strcmp(s, "xmlFree") == 0) return reinterpret_cast<void*>(bir_xml_free);
    if (std::strcmp(s, "__xmlFree") == 0) return reinterpret_cast<void*>(bir_xml_free_getter);
    if (std::strcmp(s, "xmlCleanupParser") == 0) return reinterpret_cast<void*>(bir_xml_cleanup_parser);
    if (std::strcmp(s, "xmlInitParser") == 0) return reinterpret_cast<void*>(bir_xml_init_parser);
    if (std::strcmp(s, "xmlCheckVersion") == 0) return reinterpret_cast<void*>(bir_xml_check_version);
    if (std::strcmp(s, "xmlStrcmp") == 0) return reinterpret_cast<void*>(bir_xml_strcmp);
    if (std::strcmp(s, "xmlStrEqual") == 0) return reinterpret_cast<void*>(bir_xml_str_equal);
    if (std::strcmp(s, "xmlStrlen") == 0) return reinterpret_cast<void*>(bir_xml_strlen);
    if (std::strcmp(s, "xmlStrdup") == 0) return reinterpret_cast<void*>(bir_xml_strdup);
    if (std::strcmp(s, "xmlChildElementCount") == 0) return reinterpret_cast<void*>(bir_xml_child_element_count);
    if (std::strcmp(s, "xmlFirstElementChild") == 0) return reinterpret_cast<void*>(bir_xml_first_element_child);
    if (std::strcmp(s, "xmlNextElementSibling") == 0) return reinterpret_cast<void*>(bir_xml_next_element_sibling);

    return nullptr;
}

} // namespace

extern "C" void* bir_resolve_syslibs_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;
    if (void* p = resolve_exact(sym)) return p;
    if (sym[0] == '_') return resolve_exact(sym + 1);
    return nullptr;
}
