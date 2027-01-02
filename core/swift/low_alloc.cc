#include "bir/low_alloc.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace bir {
namespace {

constexpr size_t kChunkBytes = 4u << 20;
constexpr size_t kPageBytes  = 4096u;
constexpr uintptr_t kTopBit  = 1ull << 63;

std::mutex g_low_mu;
uint8_t* g_cur = nullptr;
uint8_t* g_end = nullptr;
struct LowRange { uintptr_t lo, hi; };
std::vector<LowRange> g_low_ranges;
struct LowRecentAlloc { uintptr_t ptr; size_t size; uintptr_t ra; };
constexpr size_t kLowRecentCap = 4096;
LowRecentAlloc g_low_recent[kLowRecentCap]{};
std::atomic<uint32_t> g_low_recent_next{0};

constexpr uint64_t kLowHeaderMagic = 0x4249524C4F57414Cull; // "BIRLOWAL"
struct LowAllocHeader { uint64_t magic; uint64_t size; uint64_t reserved0; uint64_t reserved1; };

bool map_chunk_locked(size_t min_bytes) {
    size_t chunk = (min_bytes > kChunkBytes) ? min_bytes : kChunkBytes;
    chunk = (chunk + kPageBytes - 1u) & ~(kPageBytes - 1u);
    static const uintptr_t kHints[] = {
        0x0000000200000000ull, 0x0000000400000000ull, 0x0000000800000000ull,
        0x0000001000000000ull, 0x0000002000000000ull, 0x0000004000000000ull,
        0x0000006000000000ull, 0x0000007000000000ull,
    };
    for (int pass = 0; pass < 2; ++pass) {
        for (uintptr_t hint : kHints) {
            void* want = reinterpret_cast<void*>(hint);
            int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
            if (pass == 0) flags |= MAP_FIXED_NOREPLACE;
#endif
            void* got = mmap(want, chunk, PROT_READ | PROT_WRITE, flags, -1, 0);
            if (got == MAP_FAILED) continue;
            if ((reinterpret_cast<uintptr_t>(got) & kTopBit) != 0u) {
                munmap(got, chunk);
                continue;
            }
            g_cur = static_cast<uint8_t*>(got);
            g_end = g_cur + chunk;
            g_low_ranges.push_back({reinterpret_cast<uintptr_t>(got),
                                    reinterpret_cast<uintptr_t>(got) + chunk});
            return true;
        }
    }
    // 最后回退：普通匿名映射；若仍高位标签则不可用于 guest 指针。
    void* got = mmap(nullptr, chunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (got == MAP_FAILED) return false;
    if ((reinterpret_cast<uintptr_t>(got) & kTopBit) != 0u) {
        munmap(got, chunk);
        return false;
    }
    g_cur = static_cast<uint8_t*>(got);
    g_end = g_cur + chunk;
    g_low_ranges.push_back({reinterpret_cast<uintptr_t>(got),
                            reinterpret_cast<uintptr_t>(got) + chunk});
    return true;
}

} // namespace

void* low_alloc(size_t size, size_t align) {
    if (size == 0u) size = 1u;
    if (align < 16u) align = 16u;
    if ((align & (align - 1u)) != 0u || align > 4096u) align = 16u;
    std::lock_guard<std::mutex> lk(g_low_mu);
    uintptr_t cur = reinterpret_cast<uintptr_t>(g_cur);
    uintptr_t aligned = (cur + sizeof(LowAllocHeader) + align - 1u) &
                        ~(static_cast<uintptr_t>(align) - 1u);
    size_t need = size + align + sizeof(LowAllocHeader);
    if (!g_cur || g_end - g_cur < static_cast<ptrdiff_t>(need)) {
        if (!map_chunk_locked(need)) return nullptr;
        cur = reinterpret_cast<uintptr_t>(g_cur);
        aligned = (cur + sizeof(LowAllocHeader) + align - 1u) &
                  ~(static_cast<uintptr_t>(align) - 1u);
    }
    auto* hdr = reinterpret_cast<LowAllocHeader*>(aligned - sizeof(LowAllocHeader));
    hdr->magic = kLowHeaderMagic;
    hdr->size = size;
    hdr->reserved0 = 0;
    hdr->reserved1 = 0;
    g_cur = reinterpret_cast<uint8_t*>(aligned + size);
    {
        const uint32_t idx = g_low_recent_next.fetch_add(1, std::memory_order_relaxed) % kLowRecentCap;
        g_low_recent[idx].ptr = aligned;
        g_low_recent[idx].size = size;
        g_low_recent[idx].ra = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    }
    return reinterpret_cast<void*>(aligned);
}

void low_free(void* ptr) {
    // Bump 分配器不回收；仅用于运行期进程内生命周期，避免误用系统 free 损坏堆。
    (void)ptr;
}

bool low_contains(const void* ptr) {
    if (!ptr) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
    std::lock_guard<std::mutex> lk(g_low_mu);
    for (const auto& r : g_low_ranges) {
        if (a >= r.lo && a < r.hi) return true;
    }
    return false;
}

size_t low_alloc_size(const void* ptr) {
    if (!ptr) return 0;
    const uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
    std::lock_guard<std::mutex> lk(g_low_mu);
    bool in_range = false;
    for (const auto& r : g_low_ranges) {
        if (a >= r.lo && a < r.hi) { in_range = true; break; }
    }
    if (!in_range || (a & 0xFu) != 0u) return 0;
    const auto* hdr = reinterpret_cast<const LowAllocHeader*>(a - sizeof(LowAllocHeader));
    if (hdr->magic != kLowHeaderMagic) return 0;
    return static_cast<size_t>(hdr->size);
}

} // namespace bir

extern "C" size_t bir_low_recent_lookup(uintptr_t probe, uintptr_t* out_ra, size_t* out_size) {
    if (!out_ra || !out_size) return 0;
    for (size_t i = 0; i < bir::kLowRecentCap; ++i) {
        const auto& r = bir::g_low_recent[i];
        if (r.ptr && probe >= r.ptr && probe < r.ptr + r.size) {
            *out_ra = r.ra;
            *out_size = r.size;
            return 1;
        }
    }
    return 0;
}
