#include <sys/statvfs.h>
// Darwin XNU BSD 兼容层（libSystem.B.dylib）：sysctlbyname、沙箱路径重映射、标准 C/POSIX 桥接
#include "bir/darwin.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"
#include "bir/runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__ANDROID__) || defined(__linux__)
#include <malloc.h>
#endif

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

// Darwin 版 struct utsname：每个字段 256 字节（host Linux/Android 的 65 字节布局不同）
struct DarwinUtsname {
    char sysname[256];
    char nodename[256];
    char release[256];
    char version[256];
    char machine[256];
};

int darwin_uname(DarwinUtsname* out) {
    if (!out) { errno = EFAULT; return -1; }
    memset(out, 0, sizeof(*out));
    memcpy(out->sysname, "Darwin", 7);
    memcpy(out->nodename, "iPhone", 7);
    memcpy(out->release, "22.6.0", 7);
    memcpy(out->version, "Darwin Kernel Version 22.6.0: berry-ipa-runtime", 49);
    memcpy(out->machine, "iPhone15,2", 11);
    return 0;
}

struct DarwinStatfs64 {
    uint32_t f_bsize;
    int32_t  f_iosize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    uint32_t f_owner;
    uint32_t f_type;
    uint32_t f_flags;
    uint32_t f_fssubtype;
    char     f_fstypename[16];
    char     f_mntonname[1024];
    char     f_mntfromname[1024];
    uint32_t f_flags_ext;
    uint32_t f_reserved[7];
};
static_assert(offsetof(DarwinStatfs64, f_fstypename) == 72, "statfs fstypename layout");

static void fill_darwin_statfs(DarwinStatfs64* out, const struct statvfs* st) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->f_bsize = st ? static_cast<uint32_t>(st->f_frsize ? st->f_frsize : st->f_bsize) : 4096u;
    out->f_iosize = st ? static_cast<int32_t>(st->f_bsize) : 4096;
    out->f_blocks = st ? static_cast<uint64_t>(st->f_blocks) : 0u;
    out->f_bfree = st ? static_cast<uint64_t>(st->f_bfree) : 0u;
    out->f_bavail = st ? static_cast<uint64_t>(st->f_bavail) : 0u;
    out->f_files = st ? static_cast<uint64_t>(st->f_files) : 0u;
    out->f_ffree = st ? static_cast<uint64_t>(st->f_ffree) : 0u;
    out->f_fsid[0] = 1; out->f_fsid[1] = 2;
    out->f_owner = 0;
    out->f_type = 0x1a;
    out->f_flags = 0;
    strlcpy(out->f_fstypename, "apfs", sizeof(out->f_fstypename));
    strlcpy(out->f_mntonname, "/", sizeof(out->f_mntonname));
    strlcpy(out->f_mntfromname, "/dev/disk1", sizeof(out->f_mntfromname));
}

int darwin_fstatfs(int fd, DarwinStatfs64* out) {
    struct statvfs st{};
    if (fstatvfs(fd, &st) != 0) return -1;
    fill_darwin_statfs(out, &st);
    return 0;
}

int darwin_statfs(const char* path, DarwinStatfs64* out) {
    struct statvfs st{};
    if (statvfs(path ? path : "/", &st) != 0) return -1;
    fill_darwin_statfs(out, &st);
    return 0;
}

long darwin_sysconf(int name) {
    // Darwin: _SC_PAGESIZE = 29；Android 页大小 4096；常见处理器数按 4 返回
    if (name == 29 || name == 30) return 4096;
    if (name == 57 || name == 58) return 4;
    return 4096;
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

int darwin_sysctl(int* name, unsigned namelen, void* oldp, size_t* oldlenp,
                  void* newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (!name || namelen < 2 || !oldlenp) { errno = EFAULT; return -1; }
    if (name[0] == 1 && name[1] == 21) { // CTL_KERN / KERN_BOOTTIME
        struct timespec rt{}, mono{};
        clock_gettime(CLOCK_REALTIME, &rt);
        clock_gettime(CLOCK_MONOTONIC, &mono);
        int64_t sec = (int64_t)rt.tv_sec - (int64_t)mono.tv_sec;
        int32_t usec = (int32_t)(rt.tv_nsec / 1000) - (int32_t)(mono.tv_nsec / 1000);
        if (usec < 0) { usec += 1000000; sec -= 1; }
        struct { int64_t tv_sec; int32_t tv_usec; int32_t pad; } tv{sec, usec, 0};
        constexpr size_t kBootTimeSize = sizeof(tv);
        if (oldp) {
            size_t n = *oldlenp < kBootTimeSize ? *oldlenp : kBootTimeSize;
            memcpy(oldp, &tv, n);
        }
        *oldlenp = kBootTimeSize;
        return 0;
    }
    errno = ENOENT;
    return -1;
}

struct NXArchInfoCompat {
    const char* name;
    int32_t cputype;
    int32_t cpusubtype;
    const char* description;
    const NXArchInfoCompat* next;
};
static const NXArchInfoCompat g_arch_arm64 = {"arm64", 0x0100000c, 0, "ARM64", nullptr};
static const NXArchInfoCompat g_arch_arm64e = {"arm64e", 0x0100000c, 2, "ARM64e", nullptr};
static const NXArchInfoCompat g_arch_x86_64 = {"x86_64", 0x01000007, 3, "x86_64", nullptr};
const NXArchInfoCompat* darwin_NXGetArchInfoFromCpuType(int32_t cputype, int32_t cpusubtype) {
    if (cputype == 0x0100000c) return (cpusubtype == 2) ? &g_arch_arm64e : &g_arch_arm64;
    if (cputype == 0x01000007) return &g_arch_x86_64;
    return &g_arch_arm64;
}
const NXArchInfoCompat* darwin_NXGetArchInfoFromName(const char* name) {
    if (name && strcmp(name, "x86_64") == 0) return &g_arch_x86_64;
    return &g_arch_arm64;
}
const NXArchInfoCompat* darwin_NXGetLocalArchInfo() { return &g_arch_arm64; }

int darwin_munmap(void* addr, size_t len) { return ::munmap(addr, len); }
int darwin_msync(void* addr, size_t len, int flags) { return ::msync(addr, len, flags); }
int darwin_mprotect(void* addr, size_t len, int prot) { return ::mprotect(addr, len, prot); }
int darwin_mlock(const void*, size_t) { return 0; }
int darwin_munlock(const void*, size_t) { return 0; }
int darwin_madvise(void*, size_t, int) { return 0; }

size_t darwin_malloc_size(const void* ptr);

struct DarwinMallocZone {
    void* reserved1;
    void* reserved2;
    size_t (*zone_size)(struct DarwinMallocZone*, const void*);
    void* (*zone_malloc)(struct DarwinMallocZone*, size_t);
    void* (*zone_calloc)(struct DarwinMallocZone*, size_t, size_t);
    void* (*zone_valloc)(struct DarwinMallocZone*, size_t);
    void (*zone_free)(struct DarwinMallocZone*, void*);
    void* (*zone_realloc)(struct DarwinMallocZone*, void*, size_t);
    void (*zone_destroy)(struct DarwinMallocZone*);
    const char* zone_name;
    void* batch_malloc;
    void* batch_free;
    void* introspect;
    unsigned version;
    void* memalign;
    void* realloc_with_options;
    void* claimed_address;
    void* try_free_default;
};

static size_t dz_size(struct DarwinMallocZone*, const void* ptr) {
    return ptr ? darwin_malloc_size(ptr) : 0u;
}
static void* dz_malloc(struct DarwinMallocZone*, size_t size) { return malloc(size ? size : 1u); }
static void* dz_calloc(struct DarwinMallocZone*, size_t n, size_t size) { return calloc(n ? n : 1u, size ? size : 1u); }
static void* dz_valloc(struct DarwinMallocZone*, size_t size) { return malloc(size ? size : 1u); }
static void dz_free(struct DarwinMallocZone*, void* ptr) { free(ptr); }
static void* dz_realloc(struct DarwinMallocZone*, void* ptr, size_t size) { return realloc(ptr, size ? size : 1u); }
static void dz_destroy(struct DarwinMallocZone*) {}

static DarwinMallocZone g_dummy_malloc_zone = {
    nullptr, nullptr,
    &dz_size, &dz_malloc, &dz_calloc, &dz_valloc,
    &dz_free, &dz_realloc, &dz_destroy,
    "berry-zone",
    nullptr, nullptr, nullptr, 5u,
    nullptr, nullptr, nullptr, nullptr,
};

void* darwin_malloc_default_zone() { return &g_dummy_malloc_zone; }
void* darwin_malloc_create_zone(size_t, uint32_t) { return &g_dummy_malloc_zone; }
void darwin_malloc_set_zone_name(void*, const char*) {}
void* darwin_malloc_zone_malloc(void* zone, size_t size) {
    DarwinMallocZone* z = static_cast<DarwinMallocZone*>(zone ? zone : &g_dummy_malloc_zone);
    return z->zone_malloc ? z->zone_malloc(z, size) : malloc(size);
}
void* darwin_malloc_zone_realloc(void* zone, void* ptr, size_t size) {
    DarwinMallocZone* z = static_cast<DarwinMallocZone*>(zone ? zone : &g_dummy_malloc_zone);
    return z->zone_realloc ? z->zone_realloc(z, ptr, size) : realloc(ptr, size);
}
void darwin_malloc_zone_free(void* zone, void* ptr) {
    DarwinMallocZone* z = static_cast<DarwinMallocZone*>(zone ? zone : &g_dummy_malloc_zone);
    if (z->zone_free) z->zone_free(z, ptr); else free(ptr);
}
size_t darwin_malloc_good_size(size_t size) { return size; }

int darwin_close(int fd) {
    if (fd >= 0x400000) return bir_kqueue_close(fd);
    return close(fd);
}

size_t darwin_malloc_size(const void* ptr) {
    if (!ptr) return 0;
    if (const size_t low_sz = bir::low_alloc_size(ptr)) return low_sz;
#if defined(__APPLE__)
    return ::malloc_size(ptr);
#elif defined(__ANDROID__) || defined(__linux__)
    return ::malloc_usable_size(const_cast<void*>(ptr));
#else
    return 0;
#endif
}

} // namespace

extern "C" void* bir_resolve_darwin_symbol(const char* s) {
    if (strcmp(s, "sysctlbyname") == 0) return reinterpret_cast<void*>(darwin_sysctlbyname);
    if (strcmp(s, "sysctl") == 0) return reinterpret_cast<void*>(darwin_sysctl);
    if (strcmp(s, "NXGetArchInfoFromCpuType") == 0) return reinterpret_cast<void*>(darwin_NXGetArchInfoFromCpuType);
    if (strcmp(s, "NXGetArchInfoFromName") == 0) return reinterpret_cast<void*>(darwin_NXGetArchInfoFromName);
    if (strcmp(s, "NXGetLocalArchInfo") == 0) return reinterpret_cast<void*>(darwin_NXGetLocalArchInfo);
    if (strcmp(s, "sysconf") == 0) return reinterpret_cast<void*>(darwin_sysconf);
    if (strcmp(s, "fstatfs") == 0) return reinterpret_cast<void*>(darwin_fstatfs);
    if (strcmp(s, "fstatfs64") == 0) return reinterpret_cast<void*>(darwin_fstatfs);
    if (strcmp(s, "statfs") == 0) return reinterpret_cast<void*>(darwin_statfs);
    if (strcmp(s, "statfs64") == 0) return reinterpret_cast<void*>(darwin_statfs);
    if (strcmp(s, "uname") == 0) return reinterpret_cast<void*>(darwin_uname);
    if (strcmp(s, "open") == 0) return reinterpret_cast<void*>(darwin_open);
    if (strcmp(s, "fopen") == 0) return reinterpret_cast<void*>(darwin_fopen);
    if (strcmp(s, "mmap") == 0) return reinterpret_cast<void*>(darwin_mmap);
    if (strcmp(s, "munmap") == 0) return reinterpret_cast<void*>(darwin_munmap);
    if (strcmp(s, "msync") == 0) return reinterpret_cast<void*>(darwin_msync);
    if (strcmp(s, "mprotect") == 0) return reinterpret_cast<void*>(darwin_mprotect);
    if (strcmp(s, "mlock") == 0) return reinterpret_cast<void*>(darwin_mlock);
    if (strcmp(s, "munlock") == 0) return reinterpret_cast<void*>(darwin_munlock);
    if (strcmp(s, "madvise") == 0) return reinterpret_cast<void*>(darwin_madvise);
    if (strcmp(s, "read") == 0) return reinterpret_cast<void*>(read);
    if (strcmp(s, "write") == 0) return reinterpret_cast<void*>(write);
    if (strcmp(s, "close") == 0) return reinterpret_cast<void*>(darwin_close);
    if (strcmp(s, "printf") == 0) return reinterpret_cast<void*>(printf);
    if (strcmp(s, "puts") == 0) return reinterpret_cast<void*>(puts);
    if (strcmp(s, "malloc") == 0) return reinterpret_cast<void*>(malloc);
    if (strcmp(s, "calloc") == 0) return reinterpret_cast<void*>(calloc);
    if (strcmp(s, "realloc") == 0) return reinterpret_cast<void*>(realloc);
    if (strcmp(s, "free") == 0) return reinterpret_cast<void*>(free);
    if (strcmp(s, "malloc_size") == 0) return reinterpret_cast<void*>(darwin_malloc_size);
    if (strcmp(s, "malloc_default_zone") == 0) return reinterpret_cast<void*>(darwin_malloc_default_zone);
    if (strcmp(s, "malloc_create_zone") == 0) return reinterpret_cast<void*>(darwin_malloc_create_zone);
    if (strcmp(s, "malloc_set_zone_name") == 0) return reinterpret_cast<void*>(darwin_malloc_set_zone_name);
    if (strcmp(s, "malloc_zone_malloc") == 0) return reinterpret_cast<void*>(darwin_malloc_zone_malloc);
    if (strcmp(s, "malloc_zone_realloc") == 0) return reinterpret_cast<void*>(darwin_malloc_zone_realloc);
    if (strcmp(s, "malloc_zone_free") == 0) return reinterpret_cast<void*>(darwin_malloc_zone_free);
    if (strcmp(s, "malloc_good_size") == 0) return reinterpret_cast<void*>(darwin_malloc_good_size);
    if (strcmp(s, "memcpy") == 0) return reinterpret_cast<void*>(memcpy);
    if (strcmp(s, "memset") == 0) return reinterpret_cast<void*>(memset);
    if (strcmp(s, "strlen") == 0) return reinterpret_cast<void*>(strlen);
    if (strcmp(s, "strcmp") == 0) return reinterpret_cast<void*>(strcmp);
    if (strcmp(s, "getpid") == 0) return reinterpret_cast<void*>(getpid);
    if (strcmp(s, "usleep") == 0) return reinterpret_cast<void*>(usleep);
    return nullptr;
}
