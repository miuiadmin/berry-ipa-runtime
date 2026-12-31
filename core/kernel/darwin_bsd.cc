// Darwin XNU BSD 兼容层（libSystem.B.dylib）：sysctlbyname、沙箱路径重映射、标准 C/POSIX 桥接
#include "bir/objc.h"
#include "bir/runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <string>

namespace bir {

static std::string g_space_id = "default";
static std::string g_bundle_dir;
static std::string g_data_dir;

void set_runtime_config(const BirRuntimeConfig* cfg) {
    if (!cfg) return;
    g_space_id = (cfg->space_id && cfg->space_id[0]) ? cfg->space_id : "default";
    g_bundle_dir = cfg->bundle_dir ? cfg->bundle_dir : "";
    g_data_dir = cfg->data_dir ? cfg->data_dir : "";
}

const std::string& runtime_space_id() { return g_space_id; }
const std::string& runtime_data_dir() { return g_data_dir; }

} // namespace bir

namespace {

int darwin_sysctlbyname(const char* name, void* oldp, size_t* oldlenp, void*, size_t) {
    if (!name || !oldlenp) return -1;
    const char* val = nullptr;
    if (strcmp(name, "hw.machine") == 0) val = "iPhone15,2";
    else if (strcmp(name, "kern.osversion") == 0) val = "22A3354";
    else if (strcmp(name, "kern.ostype") == 0) val = "Darwin";
    if (!val) { errno = ENOENT; return -1; }
    size_t len = strlen(val) + 1;
    if (oldp) {
        size_t n = (*oldlenp < len) ? *oldlenp : len;
        memcpy(oldp, val, n);
    }
    *oldlenp = len;
    return 0;
}

} // namespace

extern "C" void* bir_resolve_darwin_symbol(const char* s) {
    if (strcmp(s, "sysctlbyname") == 0) return reinterpret_cast<void*>(darwin_sysctlbyname);
    if (strcmp(s, "printf") == 0) return reinterpret_cast<void*>(printf);
    if (strcmp(s, "puts") == 0) return reinterpret_cast<void*>(puts);
    if (strcmp(s, "malloc") == 0) return reinterpret_cast<void*>(malloc);
    if (strcmp(s, "calloc") == 0) return reinterpret_cast<void*>(calloc);
    if (strcmp(s, "realloc") == 0) return reinterpret_cast<void*>(realloc);
    if (strcmp(s, "free") == 0) return reinterpret_cast<void*>(free);
    if (strcmp(s, "memcpy") == 0) return reinterpret_cast<void*>(memcpy);
    if (strcmp(s, "memset") == 0) return reinterpret_cast<void*>(memset);
    if (strcmp(s, "strlen") == 0) return reinterpret_cast<void*>(strlen);
    if (strcmp(s, "strcmp") == 0) return reinterpret_cast<void*>(strcmp);
    if (strcmp(s, "getpid") == 0) return reinterpret_cast<void*>(getpid);
    if (strcmp(s, "usleep") == 0) return reinterpret_cast<void*>(usleep);
    return nullptr;
}
