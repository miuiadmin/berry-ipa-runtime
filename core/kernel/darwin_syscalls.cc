// Darwin XNU ARM64 svc #0x80 系统调用分发器 + iOS 沙箱路径映射 + O_*/MAP_*/errno 精确翻译
#include "bir/darwin.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <vector>

namespace bir {

namespace {

// 规范化绝对路径，消除 "." / ".."，杜绝沙箱逃逸
std::string normalize_guest_abs(const char* raw) {
    if (!raw || !raw[0]) return "/";
    std::vector<std::string> segs;
    const char* p = raw;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != '/') p++;
        std::string tok(s, (size_t)(p - s));
        if (tok == ".") continue;
        if (tok == "..") {
            if (!segs.empty()) segs.pop_back();
            continue;
        }
        segs.push_back(std::move(tok));
    }
    std::string out = "/";
    for (size_t i = 0; i < segs.size(); i++) {
        if (i) out.push_back('/');
        out += segs[i];
    }
    return out;
}

bool starts_with(const std::string& s, const char* pre) {
    size_t n = strlen(pre);
    return s.size() >= n && s.compare(0, n, pre) == 0;
}

} // namespace

bool translate_darwin_path(const char* guest_path, std::string& host_out) {
    if (!guest_path || !guest_path[0]) return false;
    // 相对路径直接透传
    if (guest_path[0] != '/') {
        host_out = guest_path;
        return true;
    }

    std::string norm = normalize_guest_abs(guest_path);
    // Apple 经典 /private/var -> /var 与 /private/tmp -> /tmp 归一
    if (starts_with(norm, "/private/var/")) norm = norm.substr(8);
    else if (norm == "/private/var") norm = "/var";
    else if (starts_with(norm, "/private/tmp/")) norm = norm.substr(8);
    else if (norm == "/private/tmp") norm = "/tmp";

    // 安全宿主设备直通
    if (norm == "/dev/null" || norm == "/dev/zero" || norm == "/dev/urandom" || norm == "/dev/random") {
        host_out = norm;
        return true;
    }

    const std::string& data_dir = runtime_data_dir();
    const std::string& bundle_dir = runtime_bundle_dir();
    const std::string& base_dir = runtime_optional_base_dir();

    // 1. iOS 应用数据容器 (/Documents, /Library, /tmp 或 /var/mobile/Containers/Data/Application/<UUID>/...)
    if (!data_dir.empty()) {
        if (starts_with(norm, "/Documents") || starts_with(norm, "/Library") || starts_with(norm, "/tmp")) {
            host_out = data_dir + norm;
            return true;
        }
        const char* data_pre = "/var/mobile/Containers/Data/Application/";
        if (starts_with(norm, data_pre)) {
            size_t rest = strlen(data_pre);
            size_t slash = norm.find('/', rest);
            host_out = (slash == std::string::npos) ? data_dir : (data_dir + norm.substr(slash));
            return true;
        }
    }

    // 2. iOS 应用包容器 (/var/mobile/Containers/Bundle/Application/<ID>/...)
    if (!bundle_dir.empty()) {
        const char* bdl_pre = "/var/mobile/Containers/Bundle/Application/";
        if (starts_with(norm, bdl_pre)) {
            size_t rest = strlen(bdl_pre);
            size_t slash = norm.find('/', rest);
            host_out = (slash == std::string::npos) ? bundle_dir : (bundle_dir + norm.substr(slash));
            return true;
        }
    }

    // 3. 可选用户自备 iOS 系统底座（/System/Library/...、/usr/lib/...）
    if (!base_dir.empty() && (starts_with(norm, "/System/") || starts_with(norm, "/usr/"))) {
        host_out = base_dir + norm;
        return true;
    }

    host_out = norm;
    return true;
}

int darwin_open_flags_to_linux(int df) {
    int lf = df & 0x3; // O_RDONLY(0), O_WRONLY(1), O_RDWR(2) 一致
    if (df & 0x00000004) lf |= O_NONBLOCK;
    if (df & 0x00000008) lf |= O_APPEND;
    if (df & 0x00000080) lf |= O_SYNC;
    if (df & 0x00000100) lf |= O_NOFOLLOW;
    if (df & 0x00000200) lf |= O_CREAT;
    if (df & 0x00000400) lf |= O_TRUNC;
    if (df & 0x00000800) lf |= O_EXCL;
    if (df & 0x00100000) lf |= O_DIRECTORY;
    if (df & 0x01000000) lf |= O_CLOEXEC;
    return lf;
}

int darwin_mmap_flags_to_linux(int df) {
    int lf = 0;
    if (df & 0x0001) lf |= MAP_SHARED;
    if (df & 0x0002) lf |= MAP_PRIVATE;
    if (df & 0x0010) lf |= MAP_FIXED;
    if (df & 0x1000) lf |= MAP_ANONYMOUS; // Darwin MAP_ANON = 0x1000 -> Linux 0x20
    return lf;
}

int linux_errno_to_darwin(int e) {
    switch (e) {
        case 0: return 0;
        case EAGAIN: return 35;
        case ENAMETOOLONG: return 63;
        case ENOSYS: return 78;
        case ENOTEMPTY: return 66;
        case ELOOP: return 62;
        case EOPNOTSUPP: return 45;
        case EADDRINUSE: return 48;
        case ECONNRESET: return 54;
        case ETIMEDOUT: return 60;
        case ECONNREFUSED: return 61;
        case EINPROGRESS: return 36;
        default: return e;
    }
}

int64_t dispatch_darwin_syscall(int32_t num, const uint64_t a[6]) {
    // ---- 负号 Mach Traps ----
    switch (num) {
        case kMachTrapTaskSelf:   return 0x103;
        case kMachTrapThreadSelf: return 0x104;
        case kMachTrapHostSelf:   return 0x105;
        case kMachTrapReplyPort:  return 0x106;
        case kMachTrapSemSignal:
        case kMachTrapSemWait:
        case kMachTrapMsg:        return 0;
        default: break;
    }

    // ---- 正号 Darwin BSD Syscalls ----
    switch (num) {
        case kDarwinSysRead: {
            ssize_t r = read((int)a[0], reinterpret_cast<void*>(a[1]), (size_t)a[2]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : r;
        }
        case kDarwinSysWrite: {
            ssize_t r = write((int)a[0], reinterpret_cast<const void*>(a[1]), (size_t)a[2]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : r;
        }
        case kDarwinSysOpen: {
            std::string hp;
            if (!translate_darwin_path(reinterpret_cast<const char*>(a[0]), hp)) return -22;
            int fd = open(hp.c_str(), darwin_open_flags_to_linux((int)a[1]), (mode_t)a[2]);
            return (fd < 0) ? -linux_errno_to_darwin(errno) : fd;
        }
        case kDarwinSysClose: {
            int r = close((int)a[0]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : 0;
        }
        case kDarwinSysGetpid:  return getpid();
        case kDarwinSysGetuid:  return 501; // iOS mobile 用户标准 UID
        case kDarwinSysAccess: {
            std::string hp;
            if (!translate_darwin_path(reinterpret_cast<const char*>(a[0]), hp)) return -22;
            int r = access(hp.c_str(), (int)a[1]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : 0;
        }
        case kDarwinSysMkdir: {
            std::string hp;
            if (!translate_darwin_path(reinterpret_cast<const char*>(a[0]), hp)) return -22;
            int r = mkdir(hp.c_str(), (mode_t)a[1]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : 0;
        }
        case kDarwinSysMmap: {
            void* p = mmap(reinterpret_cast<void*>(a[0]), (size_t)a[1], (int)a[2],
                           darwin_mmap_flags_to_linux((int)a[3]), (int)a[4], (off_t)a[5]);
            return (p == MAP_FAILED) ? -linux_errno_to_darwin(errno) : reinterpret_cast<int64_t>(p);
        }
        case kDarwinSysMunmap: {
            int r = munmap(reinterpret_cast<void*>(a[0]), (size_t)a[1]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : 0;
        }
        case kDarwinSysMprotect: {
            int r = mprotect(reinterpret_cast<void*>(a[0]), (size_t)a[1], (int)a[2]);
            return (r < 0) ? -linux_errno_to_darwin(errno) : 0;
        }
        case kDarwinSysThreadSelf:
#ifdef __linux__
            return (int64_t)syscall(SYS_gettid);
#else
            return (int64_t)getpid();
#endif
        default:
            return -78; // Darwin ENOSYS
    }
}

} // namespace bir
