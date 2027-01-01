// Authentic Apple Darwin Thread-Local Variables (_tlv_bootstrap / __tlv_atexit / tlv_get_addr)
// & ARM64e Pointer Authentication (PAC) / Top-Byte-Ignore (TBI) stripping
#include "bir/macho.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

static_assert(sizeof(DarwinTlvDescriptor) == 3u * sizeof(uintptr_t),
              "DarwinTlvDescriptor must match 64-bit Mach-O 24-byte ABI");

namespace bir {

void init_macho_tlv_sections(const std::vector<const Section64*>& all_sections, int64_t slide);
uint64_t strip_arm64e_pac(uint64_t ptr);

namespace {

// Mach-O Section64::flags & 0xFF section types for Darwin TLV
constexpr uint32_t kSecTypeMask                 = 0xFFu;
constexpr uint32_t kSecTypeThreadLocalRegular   = 0x11u; // S_THREAD_LOCAL_REGULAR (__thread_data)
constexpr uint32_t kSecTypeThreadLocalZerofill  = 0x12u; // S_THREAD_LOCAL_ZEROFILL (__thread_bss)
constexpr uint32_t kSecTypeThreadLocalVariables = 0x13u; // S_THREAD_LOCAL_VARIABLES (__thread_vars)
constexpr uint32_t kSecTypeThreadLocalInitFuncs = 0x15u; // S_THREAD_LOCAL_INIT_FUNCTION_POINTERS

// Canonical 48-bit ARM64 user-space VA mask (strips bits 48..63: PAC + TBI)
constexpr uint64_t kArm64CanonicalUserVaMask = 0x0000FFFFFFFFFFFFULL;

constexpr size_t kMinTlsAlignment     = 16u;
constexpr size_t kMaxTlsAlignment     = 4096u;
constexpr size_t kFallbackTlsMinBytes = 64u;
constexpr size_t kMaxAtexitDrainLoops = 65536u;

using TlvInitFn = void (*)();

struct TlvImageTemplate {
    size_t total_size = kFallbackTlsMinBytes;
    size_t alignment = kMinTlsAlignment;
    std::vector<uint8_t> init_bytes;
    std::vector<TlvInitFn> init_funcs;
};

struct TlvAtexitNode {
    void (*dtor)(void*);
    void* obj;
    TlvAtexitNode* next;
};

struct TlvAtexitList {
    TlvAtexitNode* head;
};

template <typename Fn>
void* fn_to_voidp(Fn fn) {
    static_assert(sizeof(Fn) == sizeof(void*), "function pointer must fit in void*");
    void* out = nullptr;
    memcpy(&out, &fn, sizeof(out));
    return out;
}

std::mutex g_tlv_mutex;
std::unordered_map<uintptr_t, TlvImageTemplate> g_tlv_templates;

pthread_once_t g_atexit_key_once = PTHREAD_ONCE_INIT;
pthread_key_t g_atexit_key{};
std::atomic<bool> g_atexit_key_ready{false};

void drain_atexit_list(TlvAtexitList* list) {
    if (!list) {
        return;
    }
    // Keep the list reachable via g_atexit_key while running destructors so that
    // any destructor invoking bir_tlv_atexit() appends to the active LIFO chain.
    if (g_atexit_key_ready.load(std::memory_order_acquire)) {
        (void)pthread_setspecific(g_atexit_key, list);
    }

    size_t iterations = 0;
    while (list->head != nullptr && iterations < kMaxAtexitDrainLoops) {
        TlvAtexitNode* node = list->head;
        list->head = node->next;
        void (*fn)(void*) = node->dtor;
        void* arg = node->obj;
        free(node);
        ++iterations;
        if (fn) {
            fn(arg);
        }
    }

    // Free any remaining nodes if iteration cap was reached
    while (list->head != nullptr) {
        TlvAtexitNode* node = list->head;
        list->head = node->next;
        free(node);
    }

    if (g_atexit_key_ready.load(std::memory_order_acquire)) {
        (void)pthread_setspecific(g_atexit_key, nullptr);
    }
    free(list);
}

void tlv_atexit_thread_destructor(void* raw_list) {
    drain_atexit_list(static_cast<TlvAtexitList*>(raw_list));
}

void init_atexit_key_once() {
    if (pthread_key_create(&g_atexit_key, &tlv_atexit_thread_destructor) == 0) {
        g_atexit_key_ready.store(true, std::memory_order_release);
    }
}

void tlv_block_destructor(void* tls_block) {
    // Run pending per-thread _tlv_atexit destructors BEFORE freeing any TLS block
    // so destructors referencing objects inside TLS blocks never see freed memory.
    if (g_atexit_key_ready.load(std::memory_order_acquire)) {
        void* raw_list = pthread_getspecific(g_atexit_key);
        if (raw_list != nullptr) {
            drain_atexit_list(static_cast<TlvAtexitList*>(raw_list));
        }
    }
    free(tls_block);
}

void* alloc_zeroed_aligned(size_t alignment, size_t size) {
    if (size == 0u) {
        size = kFallbackTlsMinBytes;
    }
    size_t align = alignment;
    if (align < kMinTlsAlignment || (align & (align - 1u)) != 0u) {
        align = kMinTlsAlignment;
    }
    if (align > kMaxTlsAlignment) {
        align = kMaxTlsAlignment;
    }
    void* mem = nullptr;
    if (posix_memalign(&mem, align, size) != 0 || mem == nullptr) {
        return nullptr;
    }
    memset(mem, 0, size);
    return mem;
}

uintptr_t slide_section_addr(uint64_t vmaddr, int64_t slide) {
    return static_cast<uintptr_t>(vmaddr + static_cast<uint64_t>(slide));
}

} // namespace

uint64_t strip_arm64e_pac(uint64_t ptr) {
    return ptr & kArm64CanonicalUserVaMask;
}

void init_macho_tlv_sections(const std::vector<const Section64*>& all_sections, int64_t slide) {
    std::vector<const Section64*> regular_secs;
    std::vector<const Section64*> zerofill_secs;
    std::vector<const Section64*> tlv_var_secs;
    std::vector<const Section64*> init_func_secs;

    for (const Section64* sec : all_sections) {
        if (!sec) {
            continue;
        }
        const uint32_t stype = sec->flags & kSecTypeMask;
        if (stype == kSecTypeThreadLocalRegular && sec->size > 0u) {
            regular_secs.push_back(sec);
        } else if (stype == kSecTypeThreadLocalZerofill && sec->size > 0u) {
            zerofill_secs.push_back(sec);
        } else if (stype == kSecTypeThreadLocalVariables &&
                   sec->size >= sizeof(DarwinTlvDescriptor)) {
            tlv_var_secs.push_back(sec);
        } else if (stype == kSecTypeThreadLocalInitFuncs &&
                   sec->size >= sizeof(uint64_t)) {
            init_func_secs.push_back(sec);
        }
    }

    if (tlv_var_secs.empty()) {
        return;
    }

    // Compute contiguous TLS template layout covering __thread_data + __thread_bss
    uint64_t min_tpl_addr = UINT64_MAX;
    uint64_t max_tpl_end = 0u;
    size_t tpl_align = kMinTlsAlignment;

    auto absorb_template_section = [&](const Section64* sec) {
        if (sec->addr < min_tpl_addr) {
            min_tpl_addr = sec->addr;
        }
        const uint64_t sec_end = sec->addr + sec->size;
        if (sec_end > max_tpl_end) {
            max_tpl_end = sec_end;
        }
        if (sec->align > 0u && sec->align <= 12u) {
            const size_t a = size_t{1} << sec->align;
            if (a > tpl_align && a <= kMaxTlsAlignment) {
                tpl_align = a;
            }
        }
    };

    for (const Section64* sec : regular_secs) {
        absorb_template_section(sec);
    }
    for (const Section64* sec : zerofill_secs) {
        absorb_template_section(sec);
    }

    TlvImageTemplate tpl{};
    tpl.alignment = tpl_align;
    tpl.total_size = (min_tpl_addr < max_tpl_end)
                         ? static_cast<size_t>(max_tpl_end - min_tpl_addr)
                         : 0u;

    // Snapshot initial template bytes from S_THREAD_LOCAL_REGULAR (__thread_data)
    if (!regular_secs.empty() && min_tpl_addr < max_tpl_end) {
        size_t init_end = 0u;
        for (const Section64* sec : regular_secs) {
            const size_t rel_off = static_cast<size_t>(sec->addr - min_tpl_addr);
            const size_t sec_end = rel_off + static_cast<size_t>(sec->size);
            if (sec_end > init_end) {
                init_end = sec_end;
            }
        }
        tpl.init_bytes.assign(init_end, 0u);
        for (const Section64* sec : regular_secs) {
            const size_t rel_off = static_cast<size_t>(sec->addr - min_tpl_addr);
            const uintptr_t mapped = slide_section_addr(sec->addr, slide);
            memcpy(tpl.init_bytes.data() + rel_off,
                   reinterpret_cast<const void*>(mapped),
                   static_cast<size_t>(sec->size));
        }
    }

    // Collect optional S_THREAD_LOCAL_INIT_FUNCTION_POINTERS (stripping arm64e PAC bits)
    for (const Section64* sec : init_func_secs) {
        const uintptr_t mapped = slide_section_addr(sec->addr, slide);
        const size_t count = static_cast<size_t>(sec->size / sizeof(uint64_t));
        const auto* base = reinterpret_cast<const uint8_t*>(mapped);
        for (size_t i = 0; i < count; ++i) {
            uint64_t raw_ptr = 0u;
            memcpy(&raw_ptr, base + i * sizeof(uint64_t), sizeof(raw_ptr));
            const uint64_t clean_ptr = strip_arm64e_pac(raw_ptr);
            if (clean_ptr != 0u) {
                tpl.init_funcs.push_back(
                    reinterpret_cast<TlvInitFn>(static_cast<uintptr_t>(clean_ptr)));
            }
        }
    }

    // Ensure total_size covers all descriptor offsets even if template sections were omitted
    for (const Section64* sec : tlv_var_secs) {
        const uintptr_t mapped = slide_section_addr(sec->addr, slide);
        const size_t count = static_cast<size_t>(sec->size / sizeof(DarwinTlvDescriptor));
        const auto* descs = reinterpret_cast<const DarwinTlvDescriptor*>(mapped);
        for (size_t i = 0; i < count; ++i) {
            const size_t min_needed = static_cast<size_t>(descs[i].offset) + sizeof(uintptr_t);
            if (min_needed > tpl.total_size) {
                tpl.total_size = static_cast<size_t>(descs[i].offset) + kFallbackTlsMinBytes;
            }
        }
    }
    if (tpl.total_size == 0u) {
        tpl.total_size = kFallbackTlsMinBytes;
    }

    // Allocate one shared pthread_key_t for this Mach-O image
    pthread_key_t image_key{};
    if (pthread_key_create(&image_key, &tlv_block_destructor) != 0) {
        return;
    }
    const uintptr_t key_val = static_cast<uintptr_t>(image_key);

    {
        std::lock_guard<std::mutex> lock(g_tlv_mutex);
        g_tlv_templates[key_val] = std::move(tpl);
    }

    // Patch every DarwinTlvDescriptor in S_THREAD_LOCAL_VARIABLES:
    //   .thunk -> bir_tlv_get_addr
    //   .key   -> shared image pthread_key_t
    for (const Section64* sec : tlv_var_secs) {
        const uintptr_t mapped = slide_section_addr(sec->addr, slide);
        const size_t count = static_cast<size_t>(sec->size / sizeof(DarwinTlvDescriptor));
        auto* descs = reinterpret_cast<DarwinTlvDescriptor*>(mapped);
        for (size_t i = 0; i < count; ++i) {
            descs[i].thunk = &bir_tlv_get_addr;
            descs[i].key = key_val;
        }
    }
}

} // namespace bir

extern "C" void* bir_tlv_get_addr(DarwinTlvDescriptor* desc) {
    if (!desc) {
        return nullptr;
    }

    uintptr_t key_val = __atomic_load_n(&desc->key, __ATOMIC_ACQUIRE);

    // Lock-free fast path for non-zero keys whose per-thread TLS block already exists
    if (key_val != 0u) {
        void* existing = pthread_getspecific(static_cast<pthread_key_t>(key_val));
        if (existing != nullptr) {
            return static_cast<uint8_t*>(existing) + desc->offset;
        }
    }

    size_t alloc_size = 0u;
    size_t alloc_align = bir::kMinTlsAlignment;
    std::vector<uint8_t> init_bytes;
    std::vector<bir::TlvInitFn> init_funcs;
    bool found_template = false;

    {
        std::lock_guard<std::mutex> lock(bir::g_tlv_mutex);
        key_val = __atomic_load_n(&desc->key, __ATOMIC_ACQUIRE);
        auto it = bir::g_tlv_templates.find(key_val);

        if (it == bir::g_tlv_templates.end() && key_val == 0u) {
            // Standalone / unpatched descriptor (e.g., _tlv_bootstrap invoked directly):
            // lazily allocate and register a pthread_key_t for this descriptor.
            pthread_key_t new_key{};
            if (pthread_key_create(&new_key, &bir::tlv_block_destructor) != 0) {
                return nullptr;
            }
            key_val = static_cast<uintptr_t>(new_key);

            bir::TlvImageTemplate fallback{};
            fallback.alignment = bir::kMinTlsAlignment;
            fallback.total_size = static_cast<size_t>(desc->offset) + bir::kFallbackTlsMinBytes;
            auto inserted = bir::g_tlv_templates.emplace(key_val, std::move(fallback));
            it = inserted.first;

            __atomic_store_n(&desc->key, key_val, __ATOMIC_RELEASE);
            desc->thunk = &bir_tlv_get_addr;
        }

        if (it != bir::g_tlv_templates.end()) {
            found_template = true;
            alloc_size = it->second.total_size;
            alloc_align = it->second.alignment;
            init_bytes = it->second.init_bytes;
            init_funcs = it->second.init_funcs;
        }
    }

    // Re-check per-thread value (covers key_val == 0 when key 0 is a valid registered key)
    const pthread_key_t pkey = static_cast<pthread_key_t>(key_val);
    void* existing = pthread_getspecific(pkey);
    if (existing != nullptr) {
        return static_cast<uint8_t*>(existing) + desc->offset;
    }

    if (!found_template) {
        alloc_size = static_cast<size_t>(desc->offset) + bir::kFallbackTlsMinBytes;
        alloc_align = bir::kMinTlsAlignment;
    }
    const size_t min_needed = static_cast<size_t>(desc->offset) + sizeof(uintptr_t);
    if (alloc_size < min_needed) {
        alloc_size = static_cast<size_t>(desc->offset) + bir::kFallbackTlsMinBytes;
    }

    void* tls_block = bir::alloc_zeroed_aligned(alloc_align, alloc_size);
    if (!tls_block) {
        return nullptr;
    }

    if (!init_bytes.empty()) {
        const size_t copy_len = (init_bytes.size() <= alloc_size) ? init_bytes.size() : alloc_size;
        memcpy(tls_block, init_bytes.data(), copy_len);
    }

    if (pthread_setspecific(pkey, tls_block) != 0) {
        free(tls_block);
        return nullptr;
    }

    // Run per-image thread-local initializers after publishing tls_block
    for (bir::TlvInitFn init_fn : init_funcs) {
        if (init_fn) {
            init_fn();
        }
    }

    return static_cast<uint8_t*>(tls_block) + desc->offset;
}

extern "C" void bir_tlv_atexit(void (*dtor)(void*), void* obj) {
    if (!dtor) {
        return;
    }
    pthread_once(&bir::g_atexit_key_once, &bir::init_atexit_key_once);
    if (!bir::g_atexit_key_ready.load(std::memory_order_acquire)) {
        return;
    }

    auto* list = static_cast<bir::TlvAtexitList*>(pthread_getspecific(bir::g_atexit_key));
    if (!list) {
        list = static_cast<bir::TlvAtexitList*>(calloc(1u, sizeof(bir::TlvAtexitList)));
        if (!list) {
            return;
        }
        if (pthread_setspecific(bir::g_atexit_key, list) != 0) {
            free(list);
            return;
        }
    }

    auto* node = static_cast<bir::TlvAtexitNode*>(malloc(sizeof(bir::TlvAtexitNode)));
    if (!node) {
        return;
    }
    node->dtor = dtor;
    node->obj = obj;
    node->next = list->head;
    list->head = node;
}

extern "C" void* bir_resolve_tlv_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') {
        return nullptr;
    }
    if (strcmp(sym, "_tlv_bootstrap") == 0 ||
        strcmp(sym, "tlv_bootstrap") == 0 ||
        strcmp(sym, "__tlv_bootstrap") == 0) {
        return bir::fn_to_voidp(&bir_tlv_get_addr);
    }
    if (strcmp(sym, "_tlv_atexit") == 0 ||
        strcmp(sym, "tlv_atexit") == 0 ||
        strcmp(sym, "__tlv_atexit") == 0) {
        return bir::fn_to_voidp(&bir_tlv_atexit);
    }
    if (strcmp(sym, "tlv_get_addr") == 0 ||
        strcmp(sym, "_tlv_get_addr") == 0 ||
        strcmp(sym, "__tlv_get_addr") == 0) {
        return bir::fn_to_voidp(&bir_tlv_get_addr);
    }
    return nullptr;
}
