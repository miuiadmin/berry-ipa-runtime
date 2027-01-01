// Darwin XNU BSD 兼容层（libSystem.B.dylib）：sysctlbyname、沙箱路径重映射、标准 C/POSIX 桥接
#include "bir/darwin.h"
#include "bir/objc.h"
#include "bir/runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string>

namespace bir {

static std::string g_space_id = "default";
static std::string g_bundle_dir;
static std::string g_data_dir;
static std::string g_optional_base_dir;

void set_runtime_config(const BirRuntimeConfig* cfg) {
    if (!cfg) return;
    g_space_id = (cfg->space_id && cfg->space_id[0]) ? cfg->space_id : "default";
    g_bundle_dir = cfg->bundle_dir ? cfg->bundle_dir : "";
    g_data_dir = cfg->data_dir ? cfg->data_dir : "";
    g_optional_base_dir = cfg->optional_base_dir ? cfg->optional_base_dir : "";
}

const std::string& runtime_space_id() { return g_space_id; }
const std::string& runtime_bundle_dir() { return g_bundle_dir; }
const std::string& runtime_data_dir() { return g_data_dir; }
const std::string& runtime_optional_base_dir() { return g_optional_base_dir; }

} // namespace bir

namespace {

int darwin_open(const char* path, int darwin_flags, ...) {
    mode_t mode = 0644;
    if (darwin_flags & 0x200 /* Darwin O_CREAT */) {
        va_list ap;
        va_start(ap, darwin_flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    std::string hp;
    if (!bir::translate_darwin_path(path, hp)) { errno = EINVAL; return -1; }
    return open(hp.c_str(), bir::darwin_open_flags_to_linux(darwin_flags), mode);
}

FILE* darwin_fopen(const char* path, const char* mode) {
    std::string hp;
    if (!bir::translate_darwin_path(path, hp)) return nullptr;
    return fopen(hp.c_str(), mode);
}

void* darwin_mmap(void* addr, size_t len, int prot, int darwin_flags, int fd, off_t off) {
    return mmap(addr, len, prot, bir::darwin_mmap_flags_to_linux(darwin_flags), fd, off);
}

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

int darwin_close(int fd) {
    if (fd >= 0x400000) return bir_kqueue_close(fd);
    return close(fd);
}

} // namespace

extern "C" void* bir_resolve_darwin_symbol(const char* s) {
    if (strcmp(s, "sysctlbyname") == 0) return reinterpret_cast<void*>(darwin_sysctlbyname);
    if (strcmp(s, "open") == 0) return reinterpret_cast<void*>(darwin_open);
    if (strcmp(s, "fopen") == 0) return reinterpret_cast<void*>(darwin_fopen);
    if (strcmp(s, "mmap") == 0) return reinterpret_cast<void*>(darwin_mmap);
    if (strcmp(s, "read") == 0) return reinterpret_cast<void*>(read);
    if (strcmp(s, "write") == 0) return reinterpret_cast<void*>(write);
    if (strcmp(s, "close") == 0) return reinterpret_cast<void*>(darwin_close);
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
