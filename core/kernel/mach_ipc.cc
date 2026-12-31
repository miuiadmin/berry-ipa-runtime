// Darwin XNU Mach Trap 与轻量 IPC 模拟层（mach_task_self_ / mach_absolute_time / mach_port）
#include "bir/objc.h"

#include <atomic>
#include <stdint.h>
#include <string.h>
#include <time.h>

namespace {

uint32_t g_mach_task_self = 0x103u;
std::atomic<uint32_t> g_next_port{0x200u};

uint64_t darwin_mach_absolute_time() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct MachTimebaseInfo { uint32_t numer, denom; };
int darwin_mach_timebase_info(MachTimebaseInfo* info) {
    if (info) { info->numer = 1; info->denom = 1; }
    return 0;
}

int darwin_mach_port_allocate(uint32_t, int, uint32_t* out_port) {
    if (!out_port) return -1;
    *out_port = g_next_port.fetch_add(1u);
    return 0;
}

int darwin_mach_port_deallocate(uint32_t, uint32_t) { return 0; }

} // namespace

extern "C" void* bir_resolve_mach_symbol(const char* s) {
    if (strcmp(s, "mach_task_self_") == 0) return &g_mach_task_self;
    if (strcmp(s, "mach_absolute_time") == 0) return reinterpret_cast<void*>(darwin_mach_absolute_time);
    if (strcmp(s, "mach_continuous_time") == 0) return reinterpret_cast<void*>(darwin_mach_absolute_time);
    if (strcmp(s, "mach_timebase_info") == 0) return reinterpret_cast<void*>(darwin_mach_timebase_info);
    if (strcmp(s, "mach_port_allocate") == 0) return reinterpret_cast<void*>(darwin_mach_port_allocate);
    if (strcmp(s, "mach_port_deallocate") == 0) return reinterpret_cast<void*>(darwin_mach_port_deallocate);
    return nullptr;
}
