// Apple libdyld.dylib 运行时接口（dlopen/dlsym/dlclose/dlerror/_dyld_*/_NSGetExecutablePath）
// 与 Wine 风格零 JIT/RWX 缺失符号诊断中继桩池（64 槽位编译期模板表）
#include "bir/darwin.h"
#include "bir/macho.h"
#include "bir/objc.h"
#include "bir/diag.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

extern "C" {
void*  bir_resolve_dyld_symbol(const char* sym);
void*  bir_get_or_create_missing_stub(const char* sym_name);
size_t bir_missing_stub_call_count(const char* sym_name);
}

namespace bir {
namespace {

template <typename Fn>
void* fn_to_voidp(Fn fn) {
    static_assert(sizeof(Fn) == sizeof(void*), "function pointer must fit in void*");
    void* out = nullptr;
    memcpy(&out, &fn, sizeof(out));
    return out;
}

bool has_prefix(const char* s, const char* pre) {
    if (!s || !pre) return false;
    size_t n = strlen(pre);
    return strncmp(s, pre, n) == 0;
}

bool match_c_sym(const char* sym, const char* c_name) {
    if (!sym || !c_name) return false;
    if (strcmp(sym, c_name) == 0) return true;
    if (sym[0] == '_' && strcmp(sym + 1, c_name) == 0) return true;
    if (c_name[0] == '_' && strcmp(sym, c_name + 1) == 0) return true;
    return false;
}

// ============================================================================
// 1. Apple libdyld.dylib Runtime APIs
// ============================================================================

constexpr uint32_t kMaxTrackedImages = 64;
constexpr size_t kMaxImagePathLen = 512;

int g_dlopen_main_sentinel = 1;
int g_dlopen_system_sentinel = 2;
int g_dlopen_bundled_sentinel = 3;

std::mutex g_dyld_mutex;
char g_loaded_image_paths[kMaxTrackedImages][kMaxImagePathLen]{};
std::atomic<uint32_t> g_loaded_image_count{0};

const char* current_executable_path() {
    const std::string& bdir = runtime_bundle_dir();
    return !bdir.empty() ? bdir.c_str() : "/var/mobile/App";
}

bool is_apple_system_dylib_path(const char* path) {
    return has_prefix(path, "/System/Library/") ||
           has_prefix(path, "/System/") ||
           has_prefix(path, "/usr/lib/") ||
           has_prefix(path, "/Library/Frameworks/") ||
           has_prefix(path, "/Developer/") ||
           has_prefix(path, "/private/var/db/dyld/");
}

void record_loaded_image_path(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_dyld_mutex);
    uint32_t count = g_loaded_image_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(g_loaded_image_paths[i], path.c_str()) == 0) {
            return;
        }
    }
    if (count < kMaxTrackedImages) {
        snprintf(g_loaded_image_paths[count], kMaxImagePathLen, "%s", path.c_str());
        g_loaded_image_count.store(count + 1, std::memory_order_release);
    }
}

void* darwin_dlopen(const char* path, int mode) {
    (void)mode;
    if (!path || path[0] == '\0') {
        return &g_dlopen_main_sentinel;
    }
    if (is_apple_system_dylib_path(path)) {
        return &g_dlopen_system_sentinel;
    }

    std::string exe_dir = runtime_bundle_dir();
    if (exe_dir.empty()) {
        exe_dir = ".";
    }
    const std::vector<std::string> default_rpaths = {
        "@executable_path/Frameworks",
        "@loader_path/Frameworks",
    };

    std::vector<std::string> candidates =
        expand_rpath_candidates(path, exe_dir, exe_dir, default_rpaths);

    if (path[0] != '/' && path[0] != '@') {
        candidates.push_back(exe_dir + "/" + path);
        candidates.push_back(exe_dir + "/Frameworks/" + path);
    }

    std::string translated;
    if (translate_darwin_path(path, translated) && !translated.empty()) {
        candidates.push_back(translated);
    }

    for (size_t i = 0; i < candidates.size(); ++i) {
        bool dup = false;
        for (size_t j = 0; j < i; ++j) {
            if (candidates[j] == candidates[i]) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (load_bundled_dylib_recursive(candidates[i], exe_dir, default_rpaths)) {
            record_loaded_image_path(candidates[i]);
            return &g_dlopen_bundled_sentinel;
        }
    }
    return nullptr;
}

void* darwin_dlsym(void* handle, const char* symbol) {
    (void)handle;
    if (!symbol || symbol[0] == '\0') {
        return nullptr;
    }
    void* p = bir_resolve_symbol(symbol);
    if (!p) {
        p = bir_resolve_dyld_symbol(symbol);
    }
    return p;
}

int darwin_dlclose(void* handle) {
    (void)handle;
    return 0;
}

char* darwin_dlerror() {
    return nullptr;
}

uint32_t darwin_dyld_image_count() {
    return 1u + g_loaded_image_count.load(std::memory_order_acquire);
}

const char* darwin_dyld_get_image_name(uint32_t image_index) {
    if (image_index == 0) {
        return current_executable_path();
    }
    uint32_t count = g_loaded_image_count.load(std::memory_order_acquire);
    uint32_t idx = image_index - 1u;
    if (idx < count) {
        return g_loaded_image_paths[idx];
    }
    return nullptr;
}

intptr_t darwin_dyld_get_image_vmaddr_slide(uint32_t image_index) {
    (void)image_index;
    return 0;
}

void darwin_dyld_register_func_for_add_image(void (*func)(const void*, intptr_t)) {
    (void)func;
}

void darwin_dyld_register_func_for_remove_image(void (*func)(const void*, intptr_t)) {
    (void)func;
}

const void* darwin_dyld_get_image_header(uint32_t image_index) {
    (void)image_index;
    return nullptr;
}

int darwin_NSGetExecutablePath(char* buf, uint32_t* bufsize) {
    if (!bufsize) {
        return -1;
    }
    const char* exe_path = current_executable_path();
    uint32_t needed = static_cast<uint32_t>(strlen(exe_path) + 1u);
    if (!buf || *bufsize < needed) {
        *bufsize = needed;
        return -1;
    }
    memcpy(buf, exe_path, needed);
    *bufsize = needed;
    return 0;
}

// ============================================================================
// 2. Wine-Style Diagnostic Missing-Symbol Relay Stub Pool (Zero JIT / RWX)
// ============================================================================

constexpr size_t kMaxMissingStubs = 64;
constexpr size_t kMaxStubNameLen = 512;

struct MissingStubSlot {
    char name[kMaxStubNameLen]{};
    std::atomic<size_t> call_count{0};
    std::atomic<bool> logged{false};
};

std::mutex g_stub_mutex;
std::array<MissingStubSlot, kMaxMissingStubs> g_stub_slots;
std::atomic<size_t> g_stub_used{0};
std::atomic<size_t> g_overflow_calls{0};
std::atomic<bool> g_overflow_logged{false};

__attribute__((noinline))
uintptr_t invoke_missing_stub(size_t idx) {
    MissingStubSlot& slot = g_stub_slots[idx];
    slot.call_count.fetch_add(1u, std::memory_order_relaxed);
    if (!slot.logged.exchange(true, std::memory_order_acq_rel)) {
        (void)g_stub_used.load(std::memory_order_acquire);
        fprintf(stderr, "[bir:stub] FIXME unimplemented Darwin symbol: %s\n", slot.name);
        bir_diag_log(BIR_DIAG_WARN, "stub", "unimplemented Darwin symbol: %s", slot.name);
    }
    return 0;
}

uintptr_t overflow_stub_fn() {
    g_overflow_calls.fetch_add(1u, std::memory_order_relaxed);
    if (!g_overflow_logged.exchange(true, std::memory_order_acq_rel)) {
        fprintf(stderr, "[bir:stub] FIXME unimplemented Darwin symbol: <stub pool exhausted>\n");
        bir_diag_log(BIR_DIAG_WARN, "stub", "unimplemented Darwin symbol: <stub pool exhausted>");
    }
    return 0;
}

template <size_t N>
uintptr_t stub_fn() {
    return invoke_missing_stub(N);
}

using StubEntryFn = uintptr_t (*)();

template <size_t... Is>
constexpr std::array<StubEntryFn, sizeof...(Is)> make_stub_table(std::index_sequence<Is...>) {
    return { &stub_fn<Is>... };
}

constexpr std::array<StubEntryFn, kMaxMissingStubs> kStubTable =
    make_stub_table(std::make_index_sequence<kMaxMissingStubs>{});

} // namespace
} // namespace bir

extern "C" void* bir_resolve_dyld_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    if (bir::match_c_sym(sym, "dlopen")) return bir::fn_to_voidp(&bir::darwin_dlopen);
    if (bir::match_c_sym(sym, "dlsym")) return bir::fn_to_voidp(&bir::darwin_dlsym);
    if (bir::match_c_sym(sym, "dlclose")) return bir::fn_to_voidp(&bir::darwin_dlclose);
    if (bir::match_c_sym(sym, "dlerror")) return bir::fn_to_voidp(&bir::darwin_dlerror);
    if (bir::match_c_sym(sym, "_dyld_image_count")) return bir::fn_to_voidp(&bir::darwin_dyld_image_count);
    if (bir::match_c_sym(sym, "_dyld_get_image_name")) return bir::fn_to_voidp(&bir::darwin_dyld_get_image_name);
    if (bir::match_c_sym(sym, "_dyld_get_image_vmaddr_slide")) return bir::fn_to_voidp(&bir::darwin_dyld_get_image_vmaddr_slide);
    if (bir::match_c_sym(sym, "_dyld_register_func_for_add_image")) return bir::fn_to_voidp(&bir::darwin_dyld_register_func_for_add_image);
    if (bir::match_c_sym(sym, "_dyld_register_func_for_remove_image")) return bir::fn_to_voidp(&bir::darwin_dyld_register_func_for_remove_image);
    if (bir::match_c_sym(sym, "_dyld_get_image_header")) return bir::fn_to_voidp(&bir::darwin_dyld_get_image_header);
    if (bir::match_c_sym(sym, "_NSGetExecutablePath")) return bir::fn_to_voidp(&bir::darwin_NSGetExecutablePath);
    return nullptr;
}

extern "C" void* bir_get_or_create_missing_stub(const char* sym_name) {
    if (!sym_name || sym_name[0] == '\0') {
        return bir::fn_to_voidp(&bir::overflow_stub_fn);
    }
    std::lock_guard<std::mutex> lk(bir::g_stub_mutex);
    size_t used = bir::g_stub_used.load(std::memory_order_relaxed);
    for (size_t i = 0; i < used; ++i) {
        if (strcmp(bir::g_stub_slots[i].name, sym_name) == 0) {
            return bir::fn_to_voidp(bir::kStubTable[i]);
        }
    }
    if (used >= bir::kMaxMissingStubs) {
        return bir::fn_to_voidp(&bir::overflow_stub_fn);
    }
    bir::MissingStubSlot& slot = bir::g_stub_slots[used];
    snprintf(slot.name, bir::kMaxStubNameLen, "%s", sym_name);
    slot.call_count.store(0u, std::memory_order_relaxed);
    slot.logged.store(false, std::memory_order_relaxed);
    bir::g_stub_used.store(used + 1u, std::memory_order_release);
    return bir::fn_to_voidp(bir::kStubTable[used]);
}

extern "C" size_t bir_missing_stub_call_count(const char* sym_name) {
    if (!sym_name || sym_name[0] == '\0') {
        return 0u;
    }
    std::lock_guard<std::mutex> lk(bir::g_stub_mutex);
    size_t used = bir::g_stub_used.load(std::memory_order_acquire);
    for (size_t i = 0; i < used; ++i) {
        if (strcmp(bir::g_stub_slots[i].name, sym_name) == 0) {
            return bir::g_stub_slots[i].call_count.load(std::memory_order_acquire);
        }
    }
    // 兼容调用方带/不带前导下划线查询（如 "_Foo" vs "Foo"）
    for (size_t i = 0; i < used; ++i) {
        const char* slot_name = bir::g_stub_slots[i].name;
        if (sym_name[0] == '_' && strcmp(slot_name, sym_name + 1) == 0) {
            return bir::g_stub_slots[i].call_count.load(std::memory_order_acquire);
        }
        if (slot_name[0] == '_' && strcmp(slot_name + 1, sym_name) == 0) {
            return bir::g_stub_slots[i].call_count.load(std::memory_order_acquire);
        }
    }
    return 0u;
}
