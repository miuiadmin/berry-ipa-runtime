// Authentic Darwin ARM64 filesystem & POSIX I/O ABI translator:
//   - Exact 144-byte Apple Darwin 64-bit struct stat (stat/lstat/fstat + $INODE64/64 aliases)
//   - Exact Apple Darwin 64-bit struct dirent (opendir/readdir/closedir/rewinddir + $INODE64)
//   - Path-sandboxed & flag-translated POSIX I/O wrappers (readlink, getcwd, chdir, chmod,
//     ftruncate, truncate, lseek, pread, pwrite, dup, dup2, pipe, fcntl)
#include "bir/darwin.h"
#include "bir/asm_sym.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

// ---------------------------------------------------------------------------
// 1. Exact Apple Darwin ARM64 64-bit struct stat (144 bytes)
// ---------------------------------------------------------------------------
struct DarwinTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
static_assert(sizeof(DarwinTimespec) == 16, "DarwinTimespec must be 16 bytes");

struct DarwinStat64 {
    int32_t st_dev;                  // 0
    uint16_t st_mode;                // 4
    uint16_t st_nlink;               // 6
    uint64_t st_ino;                 // 8
    uint32_t st_uid;                 // 16
    uint32_t st_gid;                 // 20
    int32_t st_rdev;                 // 24
    int32_t st_pad0;                 // 28
    DarwinTimespec st_atimespec;     // 32
    DarwinTimespec st_mtimespec;     // 48
    DarwinTimespec st_ctimespec;     // 64
    DarwinTimespec st_birthtimespec; // 80
    int64_t st_size;                 // 96
    int64_t st_blocks;               // 104
    int32_t st_blksize;              // 112
    uint32_t st_flags;               // 116
    uint32_t st_gen;                 // 120
    int32_t st_lspare;               // 124
    int64_t st_qspare[2];            // 128..143
};

static_assert(sizeof(DarwinStat64) == 144, "DarwinStat64 must be exactly 144 bytes");
static_assert(offsetof(DarwinStat64, st_dev) == 0);
static_assert(offsetof(DarwinStat64, st_mode) == 4);
static_assert(offsetof(DarwinStat64, st_nlink) == 6);
static_assert(offsetof(DarwinStat64, st_ino) == 8);
static_assert(offsetof(DarwinStat64, st_uid) == 16);
static_assert(offsetof(DarwinStat64, st_gid) == 20);
static_assert(offsetof(DarwinStat64, st_rdev) == 24);
static_assert(offsetof(DarwinStat64, st_pad0) == 28);
static_assert(offsetof(DarwinStat64, st_atimespec) == 32);
static_assert(offsetof(DarwinStat64, st_mtimespec) == 48);
static_assert(offsetof(DarwinStat64, st_ctimespec) == 64);
static_assert(offsetof(DarwinStat64, st_birthtimespec) == 80);
static_assert(offsetof(DarwinStat64, st_size) == 96);
static_assert(offsetof(DarwinStat64, st_blocks) == 104);
static_assert(offsetof(DarwinStat64, st_blksize) == 112);
static_assert(offsetof(DarwinStat64, st_flags) == 116);
static_assert(offsetof(DarwinStat64, st_gen) == 120);
static_assert(offsetof(DarwinStat64, st_lspare) == 124);
static_assert(offsetof(DarwinStat64, st_qspare) == 128);

#if defined(__APPLE__) && defined(__aarch64__)
static_assert(sizeof(DarwinStat64) == sizeof(struct stat),
              "DarwinStat64 must match native macOS ARM64 struct stat");
static_assert(offsetof(DarwinStat64, st_atimespec) == offsetof(struct stat, st_atimespec));
static_assert(offsetof(DarwinStat64, st_birthtimespec) == offsetof(struct stat, st_birthtimespec));
static_assert(offsetof(DarwinStat64, st_size) == offsetof(struct stat, st_size));
static_assert(offsetof(DarwinStat64, st_qspare) == offsetof(struct stat, st_qspare));
#endif

// ---------------------------------------------------------------------------
// 2. Exact Apple Darwin ARM64 64-bit struct dirent (1048 bytes)
// ---------------------------------------------------------------------------
constexpr size_t kDarwinMaxPathLen = 1024;

struct DarwinDirent64 {
    uint64_t d_ino;                 // 0
    uint64_t d_seekoff;             // 8
    uint16_t d_reclen;              // 16
    uint16_t d_namlen;              // 18
    uint8_t d_type;                 // 20
    char d_name[kDarwinMaxPathLen]; // 21..1044 (+ 3B tail pad -> 1048)
};

static_assert(offsetof(DarwinDirent64, d_ino) == 0);
static_assert(offsetof(DarwinDirent64, d_seekoff) == 8);
static_assert(offsetof(DarwinDirent64, d_reclen) == 16);
static_assert(offsetof(DarwinDirent64, d_namlen) == 18);
static_assert(offsetof(DarwinDirent64, d_type) == 20);
static_assert(offsetof(DarwinDirent64, d_name) == 21);
static_assert(sizeof(DarwinDirent64) == 1048, "DarwinDirent64 must be 1048 bytes");

#if defined(__APPLE__) && defined(__aarch64__)
static_assert(sizeof(DarwinDirent64) == sizeof(struct dirent),
              "DarwinDirent64 must match native macOS ARM64 struct dirent");
static_assert(offsetof(DarwinDirent64, d_namlen) == offsetof(struct dirent, d_namlen));
static_assert(offsetof(DarwinDirent64, d_name) == offsetof(struct dirent, d_name));
#endif

// ---------------------------------------------------------------------------
// 3. Darwin fcntl struct flock (24 bytes) & command/flag constants
// ---------------------------------------------------------------------------
struct DarwinFlock {
    int64_t l_start;  // 0
    int64_t l_len;    // 8
    int32_t l_pid;    // 16
    int16_t l_type;   // 20
    int16_t l_whence; // 22
};
static_assert(sizeof(DarwinFlock) == 24, "DarwinFlock must be 24 bytes");

#if defined(__APPLE__) && defined(__aarch64__)
static_assert(sizeof(DarwinFlock) == sizeof(struct flock),
              "DarwinFlock must match native macOS ARM64 struct flock");
static_assert(offsetof(DarwinFlock, l_type) == offsetof(struct flock, l_type));
#endif

constexpr int kDarwinFDupfd        = 0;
constexpr int kDarwinFGetfd        = 1;
constexpr int kDarwinFSetfd        = 2;
constexpr int kDarwinFGetfl        = 3;
constexpr int kDarwinFSetfl        = 4;
constexpr int kDarwinFGetown       = 5;
constexpr int kDarwinFSetown       = 6;
constexpr int kDarwinFGetlk        = 7;
constexpr int kDarwinFSetlk        = 8;
constexpr int kDarwinFSetlkw       = 9;
constexpr int kDarwinFPreallocate  = 42;
constexpr int kDarwinFNocache      = 48;
constexpr int kDarwinFGetpath      = 50;
constexpr int kDarwinFFullfsync    = 51;
constexpr int kDarwinFDupfdCloexec = 67;

constexpr int16_t kDarwinFRdlck = 1;
constexpr int16_t kDarwinFUnlck = 2;
constexpr int16_t kDarwinFWrlck = 3;

constexpr int kDarwinONonblock  = 0x00000004;
constexpr int kDarwinOAppend    = 0x00000008;
constexpr int kDarwinOAsync     = 0x00000040;
constexpr int kDarwinOSync      = 0x00000080;
constexpr int kDarwinONofollow  = 0x00000100;
constexpr int kDarwinODirectory = 0x00100000;
constexpr int kDarwinODsync     = 0x00400000;
constexpr int kDarwinOCloexec   = 0x01000000;

constexpr int kDarwinAtFdcwd           = -2;
constexpr int kDarwinAtSymlinkNofollow = 0x0020;

// ---------------------------------------------------------------------------
// 4. Helpers: path translation, stat translation, dirent translation, flags
// ---------------------------------------------------------------------------
bool translate_path_or_errno(const char* guest_path, std::string& host_out) {
    if (!guest_path) {
        errno = EFAULT;
        return false;
    }
    if (guest_path[0] == '\0') {
        errno = ENOENT;
        return false;
    }
    if (!bir::translate_darwin_path(guest_path, host_out)) {
        errno = EINVAL;
        return false;
    }
    return true;
}

void translate_host_stat_to_darwin(const struct stat& host_st, DarwinStat64* out) {
    std::memset(out, 0, sizeof(*out));
    out->st_dev = static_cast<int32_t>(host_st.st_dev);
    out->st_mode = static_cast<uint16_t>(host_st.st_mode & 0xFFFFu);
    out->st_nlink = (host_st.st_nlink > 0xFFFFu)
                        ? static_cast<uint16_t>(0xFFFFu)
                        : static_cast<uint16_t>(host_st.st_nlink);
    out->st_ino = static_cast<uint64_t>(host_st.st_ino);
    out->st_uid = static_cast<uint32_t>(host_st.st_uid);
    out->st_gid = static_cast<uint32_t>(host_st.st_gid);
    out->st_rdev = static_cast<int32_t>(host_st.st_rdev);
    out->st_pad0 = 0;

#if defined(__APPLE__)
    out->st_atimespec.tv_sec = static_cast<int64_t>(host_st.st_atimespec.tv_sec);
    out->st_atimespec.tv_nsec = static_cast<int64_t>(host_st.st_atimespec.tv_nsec);
    out->st_mtimespec.tv_sec = static_cast<int64_t>(host_st.st_mtimespec.tv_sec);
    out->st_mtimespec.tv_nsec = static_cast<int64_t>(host_st.st_mtimespec.tv_nsec);
    out->st_ctimespec.tv_sec = static_cast<int64_t>(host_st.st_ctimespec.tv_sec);
    out->st_ctimespec.tv_nsec = static_cast<int64_t>(host_st.st_ctimespec.tv_nsec);
    out->st_birthtimespec.tv_sec = static_cast<int64_t>(host_st.st_birthtimespec.tv_sec);
    out->st_birthtimespec.tv_nsec = static_cast<int64_t>(host_st.st_birthtimespec.tv_nsec);
    out->st_flags = static_cast<uint32_t>(host_st.st_flags);
    out->st_gen = static_cast<uint32_t>(host_st.st_gen);
#else
    out->st_atimespec.tv_sec = static_cast<int64_t>(host_st.st_atim.tv_sec);
    out->st_atimespec.tv_nsec = static_cast<int64_t>(host_st.st_atim.tv_nsec);
    out->st_mtimespec.tv_sec = static_cast<int64_t>(host_st.st_mtim.tv_sec);
    out->st_mtimespec.tv_nsec = static_cast<int64_t>(host_st.st_mtim.tv_nsec);
    out->st_ctimespec.tv_sec = static_cast<int64_t>(host_st.st_ctim.tv_sec);
    out->st_ctimespec.tv_nsec = static_cast<int64_t>(host_st.st_ctim.tv_nsec);
    if (out->st_mtimespec.tv_sec < out->st_ctimespec.tv_sec ||
        (out->st_mtimespec.tv_sec == out->st_ctimespec.tv_sec &&
         out->st_mtimespec.tv_nsec <= out->st_ctimespec.tv_nsec)) {
        out->st_birthtimespec = out->st_mtimespec;
    } else {
        out->st_birthtimespec = out->st_ctimespec;
    }
    out->st_flags = 0u;
    out->st_gen = 0u;
#endif

    out->st_size = static_cast<int64_t>(host_st.st_size);
    out->st_blocks = static_cast<int64_t>(host_st.st_blocks);
    out->st_blksize = static_cast<int32_t>(host_st.st_blksize);
    out->st_lspare = 0;
    out->st_qspare[0] = 0;
    out->st_qspare[1] = 0;
}

uint8_t translate_host_dtype_to_darwin(unsigned char host_type) {
    switch (host_type) {
        case DT_FIFO: return 1u;
        case DT_CHR:  return 2u;
        case DT_DIR:  return 4u;
        case DT_BLK:  return 6u;
        case DT_REG:  return 8u;
        case DT_LNK:  return 10u;
        case DT_SOCK: return 12u;
#ifdef DT_WHT
        case DT_WHT:  return 14u;
#endif
        default:      return 0u; // DT_UNKNOWN
    }
}

void translate_host_dirent_to_darwin(const struct dirent* host_ent, DarwinDirent64* out) {
    std::memset(out, 0, sizeof(*out));
    out->d_ino = static_cast<uint64_t>(host_ent->d_ino);
#if defined(__APPLE__)
    out->d_seekoff = static_cast<uint64_t>(host_ent->d_seekoff);
    size_t namlen = static_cast<size_t>(host_ent->d_namlen);
    if (namlen >= kDarwinMaxPathLen) {
        namlen = kDarwinMaxPathLen - 1;
    }
#else
    out->d_seekoff = static_cast<uint64_t>(host_ent->d_off);
    size_t namlen = std::strlen(host_ent->d_name);
    if (namlen >= kDarwinMaxPathLen) {
        namlen = kDarwinMaxPathLen - 1;
    }
#endif
    out->d_namlen = static_cast<uint16_t>(namlen);
    out->d_type = translate_host_dtype_to_darwin(host_ent->d_type);
    if (namlen > 0) {
        std::memcpy(out->d_name, host_ent->d_name, namlen);
    }
    out->d_name[namlen] = '\0';

    const size_t raw_reclen = offsetof(DarwinDirent64, d_name) + namlen + 1u;
    out->d_reclen = static_cast<uint16_t>((raw_reclen + 7u) & ~size_t{7u});
}

int darwin_status_flags_to_host(int df) {
    int hf = bir::darwin_open_flags_to_linux(df);
#ifdef O_ASYNC
    if (df & kDarwinOAsync) hf |= O_ASYNC;
#endif
#ifdef O_DSYNC
    if (df & kDarwinODsync) hf |= O_DSYNC;
#endif
    return hf;
}

int host_status_flags_to_darwin(int hf) {
    int df = 0;
    const int acc = hf & O_ACCMODE;
    if (acc == O_WRONLY) df |= 1;
    else if (acc == O_RDWR) df |= 2;

    if (hf & O_NONBLOCK) df |= kDarwinONonblock;
    if (hf & O_APPEND) df |= kDarwinOAppend;
#ifdef O_ASYNC
    if (hf & O_ASYNC) df |= kDarwinOAsync;
#endif
    if ((hf & O_SYNC) == O_SYNC) {
        df |= kDarwinOSync;
    }
#ifdef O_DSYNC
    else if (hf & O_DSYNC) {
        df |= kDarwinODsync;
    }
#endif
    if (hf & O_NOFOLLOW) df |= kDarwinONofollow;
    if (hf & O_DIRECTORY) df |= kDarwinODirectory;
    if (hf & O_CLOEXEC) df |= kDarwinOCloexec;
    return df;
}

short darwin_lock_type_to_host(int16_t dt) {
    switch (dt) {
        case kDarwinFRdlck: return F_RDLCK;
        case kDarwinFUnlck: return F_UNLCK;
        case kDarwinFWrlck: return F_WRLCK;
        default:            return static_cast<short>(dt);
    }
}

int16_t host_lock_type_to_darwin(short ht) {
    switch (ht) {
        case F_RDLCK: return kDarwinFRdlck;
        case F_UNLCK: return kDarwinFUnlck;
        case F_WRLCK: return kDarwinFWrlck;
        default:      return static_cast<int16_t>(ht);
    }
}

// ---------------------------------------------------------------------------
// 5. stat / lstat / fstat / fstatat wrappers
// ---------------------------------------------------------------------------
int darwin_stat(const char* path, DarwinStat64* out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    struct stat host_st{};
    if (::stat(host_path.c_str(), &host_st) != 0) return -1;
    translate_host_stat_to_darwin(host_st, out);
    return 0;
}

int darwin_lstat(const char* path, DarwinStat64* out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    struct stat host_st{};
    if (::lstat(host_path.c_str(), &host_st) != 0) return -1;
    translate_host_stat_to_darwin(host_st, out);
    return 0;
}

int darwin_fstat(int fd, DarwinStat64* out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    struct stat host_st{};
    if (::fstat(fd, &host_st) != 0) return -1;
    translate_host_stat_to_darwin(host_st, out);
    return 0;
}

int darwin_fstatat(int dirfd, const char* path, DarwinStat64* out, int darwin_flags) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    const int host_dirfd = (dirfd == kDarwinAtFdcwd) ? AT_FDCWD : dirfd;
    const int host_flags = (darwin_flags & kDarwinAtSymlinkNofollow) ? AT_SYMLINK_NOFOLLOW : 0;
    struct stat host_st{};
    if (::fstatat(host_dirfd, host_path.c_str(), &host_st, host_flags) != 0) return -1;
    translate_host_stat_to_darwin(host_st, out);
    return 0;
}

// ---------------------------------------------------------------------------
// 6. opendir / readdir / closedir / rewinddir (+ dirfd / fdopendir / telldir / seekdir)
// ---------------------------------------------------------------------------
constexpr uint64_t kDarwinDirMagic = 0x4249524449523634ULL; // "BIRDIR64"

struct DarwinDirHandle {
    uint64_t magic;
    DIR* host_dir;
    DarwinDirent64 entry;
};

DarwinDirHandle* validate_dir_handle(void* dirp) {
    if (!dirp) {
        errno = EBADF;
        return nullptr;
    }
    auto* handle = static_cast<DarwinDirHandle*>(dirp);
    if (handle->magic != kDarwinDirMagic || !handle->host_dir) {
        errno = EBADF;
        return nullptr;
    }
    return handle;
}

void* darwin_opendir(const char* path) {
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return nullptr;
    DIR* host_dir = ::opendir(host_path.c_str());
    if (!host_dir) return nullptr;
    auto* handle = static_cast<DarwinDirHandle*>(std::calloc(1, sizeof(DarwinDirHandle)));
    if (!handle) {
        const int saved_err = errno;
        ::closedir(host_dir);
        errno = saved_err ? saved_err : ENOMEM;
        return nullptr;
    }
    handle->magic = kDarwinDirMagic;
    handle->host_dir = host_dir;
    return handle;
}

void* darwin_fdopendir(int fd) {
    DIR* host_dir = ::fdopendir(fd);
    if (!host_dir) return nullptr;
    auto* handle = static_cast<DarwinDirHandle*>(std::calloc(1, sizeof(DarwinDirHandle)));
    if (!handle) {
        const int saved_err = errno;
        ::closedir(host_dir);
        errno = saved_err ? saved_err : ENOMEM;
        return nullptr;
    }
    handle->magic = kDarwinDirMagic;
    handle->host_dir = host_dir;
    return handle;
}

DarwinDirent64* darwin_readdir(void* dirp) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return nullptr;
    struct dirent* host_ent = ::readdir(handle->host_dir);
    if (!host_ent) return nullptr;
    translate_host_dirent_to_darwin(host_ent, &handle->entry);
    return &handle->entry;
}

int darwin_readdir_r(void* dirp, DarwinDirent64* entry, DarwinDirent64** result) {
    if (!entry || !result) return EINVAL;
    *result = nullptr;
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return EBADF;
    const int prev_errno = errno;
    errno = 0;
    struct dirent* host_ent = ::readdir(handle->host_dir);
    if (!host_ent) {
        const int err = errno;
        errno = prev_errno;
        return (err != 0) ? bir::linux_errno_to_darwin(err) : 0;
    }
    errno = prev_errno;
    translate_host_dirent_to_darwin(host_ent, entry);
    *result = entry;
    return 0;
}

int darwin_closedir(void* dirp) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return -1;
    DIR* host_dir = handle->host_dir;
    handle->magic = 0;
    handle->host_dir = nullptr;
    std::free(handle);
    return ::closedir(host_dir);
}

void darwin_rewinddir(void* dirp) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return;
    ::rewinddir(handle->host_dir);
}

int darwin_dirfd(void* dirp) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return -1;
    return ::dirfd(handle->host_dir);
}

long darwin_telldir(void* dirp) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return -1L;
    return ::telldir(handle->host_dir);
}

void darwin_seekdir(void* dirp, long loc) {
    DarwinDirHandle* handle = validate_dir_handle(dirp);
    if (!handle) return;
    ::seekdir(handle->host_dir, loc);
}

// ---------------------------------------------------------------------------
// 7. Additional Darwin POSIX I/O wrappers (path-sandboxed & flag-translated)
// ---------------------------------------------------------------------------
ssize_t darwin_readlink(const char* path, char* buf, size_t bufsiz) {
    if (!buf && bufsiz > 0) {
        errno = EFAULT;
        return -1;
    }
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    return ::readlink(host_path.c_str(), buf, bufsiz);
}

char* darwin_getcwd(char* buf, size_t size) {
    return ::getcwd(buf, size);
}

int darwin_chdir(const char* path) {
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    return ::chdir(host_path.c_str());
}

int darwin_chmod(const char* path, uint32_t mode) {
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    return ::chmod(host_path.c_str(), static_cast<mode_t>(mode & 0xFFFFu));
}

int darwin_ftruncate(int fd, int64_t length) {
    return ::ftruncate(fd, static_cast<off_t>(length));
}

int darwin_truncate(const char* path, int64_t length) {
    std::string host_path;
    if (!translate_path_or_errno(path, host_path)) return -1;
    return ::truncate(host_path.c_str(), static_cast<off_t>(length));
}

int64_t darwin_lseek(int fd, int64_t offset, int whence) {
    return static_cast<int64_t>(::lseek(fd, static_cast<off_t>(offset), whence));
}

ssize_t darwin_pread(int fd, void* buf, size_t nbyte, int64_t offset) {
    return ::pread(fd, buf, nbyte, static_cast<off_t>(offset));
}

ssize_t darwin_pwrite(int fd, const void* buf, size_t nbyte, int64_t offset) {
    return ::pwrite(fd, buf, nbyte, static_cast<off_t>(offset));
}

int darwin_dup(int fildes) {
    return ::dup(fildes);
}

int darwin_dup2(int fildes, int fildes2) {
    return ::dup2(fildes, fildes2);
}

int darwin_pipe(int fildes[2]) {
    if (!fildes) {
        errno = EFAULT;
        return -1;
    }
    return ::pipe(fildes);
}

int darwin_fcntl_lock(int fd, int host_cmd, DarwinFlock* dlock) {
    if (!dlock) {
        errno = EFAULT;
        return -1;
    }
    struct flock hlock{};
    hlock.l_type = darwin_lock_type_to_host(dlock->l_type);
    hlock.l_whence = static_cast<short>(dlock->l_whence);
    hlock.l_start = static_cast<off_t>(dlock->l_start);
    hlock.l_len = static_cast<off_t>(dlock->l_len);
    hlock.l_pid = static_cast<pid_t>(dlock->l_pid);

    const int rc = ::fcntl(fd, host_cmd, &hlock);
    if (rc == 0 && host_cmd == F_GETLK) {
        dlock->l_type = host_lock_type_to_darwin(hlock.l_type);
        dlock->l_whence = static_cast<int16_t>(hlock.l_whence);
        dlock->l_start = static_cast<int64_t>(hlock.l_start);
        dlock->l_len = static_cast<int64_t>(hlock.l_len);
        dlock->l_pid = static_cast<int32_t>(hlock.l_pid);
    }
    return rc;
}

extern "C" __attribute__((used)) int darwin_fcntl_fixed(int fd, int darwin_cmd, uintptr_t arg3) {
    int rc = -1;
    switch (darwin_cmd) {
        case kDarwinFDupfd: {
            const int min_fd = static_cast<int>(arg3);
            rc = ::fcntl(fd, F_DUPFD, min_fd);
            break;
        }
        case kDarwinFDupfdCloexec: {
            const int min_fd = static_cast<int>(arg3);
            rc = ::fcntl(fd, F_DUPFD_CLOEXEC, min_fd);
            break;
        }
        case kDarwinFGetfd: {
            rc = ::fcntl(fd, F_GETFD);
            break;
        }
        case kDarwinFSetfd: {
            const int flags = static_cast<int>(arg3);
            rc = ::fcntl(fd, F_SETFD, flags);
            break;
        }
        case kDarwinFGetfl: {
            const int host_flags = ::fcntl(fd, F_GETFL);
            rc = (host_flags < 0) ? -1 : host_status_flags_to_darwin(host_flags);
            break;
        }
        case kDarwinFSetfl: {
            const int darwin_flags = static_cast<int>(arg3);
            rc = ::fcntl(fd, F_SETFL, darwin_status_flags_to_host(darwin_flags));
            break;
        }
        case kDarwinFGetown: {
            rc = ::fcntl(fd, F_GETOWN);
            break;
        }
        case kDarwinFSetown: {
            const int owner = static_cast<int>(arg3);
            rc = ::fcntl(fd, F_SETOWN, owner);
            break;
        }
        case kDarwinFGetlk: {
            auto* dlock = reinterpret_cast<DarwinFlock*>(arg3);
            rc = darwin_fcntl_lock(fd, F_GETLK, dlock);
            break;
        }
        case kDarwinFSetlk: {
            auto* dlock = reinterpret_cast<DarwinFlock*>(arg3);
            rc = darwin_fcntl_lock(fd, F_SETLK, dlock);
            break;
        }
        case kDarwinFSetlkw: {
            auto* dlock = reinterpret_cast<DarwinFlock*>(arg3);
            rc = darwin_fcntl_lock(fd, F_SETLKW, dlock);
            break;
        }
        case kDarwinFNocache: {
            const int enable = static_cast<int>(arg3);
#if defined(__APPLE__) && defined(F_NOCACHE)
            rc = ::fcntl(fd, F_NOCACHE, enable);
#else
            (void)enable;
            rc = (::fcntl(fd, F_GETFD) < 0) ? -1 : 0;
#endif
            break;
        }
        case kDarwinFFullfsync: {
#if defined(__APPLE__) && defined(F_FULLFSYNC)
            rc = ::fcntl(fd, F_FULLFSYNC);
#else
            rc = ::fsync(fd);
#endif
            break;
        }
        case kDarwinFGetpath: {
            char* out_path = reinterpret_cast<char*>(arg3);
            if (!out_path) {
                errno = EFAULT;
                rc = -1;
            } else {
#if defined(__APPLE__) && defined(F_GETPATH)
                rc = ::fcntl(fd, F_GETPATH, out_path);
#elif defined(__linux__)
                char proc_fd[64];
                std::snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd/%d", fd);
                const ssize_t n = ::readlink(proc_fd, out_path, kDarwinMaxPathLen - 1u);
                if (n < 0) {
                    rc = -1;
                } else {
                    out_path[n] = '\0';
                    rc = 0;
                }
#else
                errno = ENOSYS;
                rc = -1;
#endif
            }
            break;
        }
        case kDarwinFPreallocate: {
            void* store = reinterpret_cast<void*>(arg3);
#if defined(__APPLE__) && defined(F_PREALLOCATE)
            rc = ::fcntl(fd, F_PREALLOCATE, store);
#else
            (void)store;
            rc = (::fcntl(fd, F_GETFD) < 0) ? -1 : 0;
#endif
            break;
        }
        default: {
            errno = EINVAL;
            rc = -1;
            break;
        }
    }

    return rc;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) int darwin_fcntl_apple() {
    __asm__ volatile(
        "ldr x2, [sp]\n\t"
        "b " BIR_ASM_SYM("darwin_fcntl_fixed") "\n\t");
}
#else
int darwin_fcntl_apple(int fd, int cmd, uintptr_t arg3) {
    return darwin_fcntl_fixed(fd, cmd, arg3);
}
#endif

// ---------------------------------------------------------------------------
// 8. Symbol resolver
// ---------------------------------------------------------------------------
void* resolve_exact(const char* s) {
    // stat / lstat / fstat (+ Darwin $INODE64 and 64 aliases)
    if (std::strcmp(s, "stat") == 0 ||
        std::strcmp(s, "stat$INODE64") == 0 ||
        std::strcmp(s, "stat64") == 0) {
        return reinterpret_cast<void*>(darwin_stat);
    }
    if (std::strcmp(s, "lstat") == 0 ||
        std::strcmp(s, "lstat$INODE64") == 0 ||
        std::strcmp(s, "lstat64") == 0) {
        return reinterpret_cast<void*>(darwin_lstat);
    }
    if (std::strcmp(s, "fstat") == 0 ||
        std::strcmp(s, "fstat$INODE64") == 0 ||
        std::strcmp(s, "fstat64") == 0) {
        return reinterpret_cast<void*>(darwin_fstat);
    }
    if (std::strcmp(s, "fstatat") == 0 ||
        std::strcmp(s, "fstatat$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_fstatat);
    }

    // dirent family (+ Darwin $INODE64 aliases)
    if (std::strcmp(s, "opendir") == 0 ||
        std::strcmp(s, "opendir$INODE64") == 0 ||
        std::strcmp(s, "opendir$INODE64$UNIX2003") == 0) {
        return reinterpret_cast<void*>(darwin_opendir);
    }
    if (std::strcmp(s, "fdopendir") == 0 ||
        std::strcmp(s, "fdopendir$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_fdopendir);
    }
    if (std::strcmp(s, "readdir") == 0 ||
        std::strcmp(s, "readdir$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_readdir);
    }
    if (std::strcmp(s, "readdir_r") == 0 ||
        std::strcmp(s, "readdir_r$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_readdir_r);
    }
    if (std::strcmp(s, "closedir") == 0) {
        return reinterpret_cast<void*>(darwin_closedir);
    }
    if (std::strcmp(s, "rewinddir") == 0 ||
        std::strcmp(s, "rewinddir$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_rewinddir);
    }
    if (std::strcmp(s, "dirfd") == 0) {
        return reinterpret_cast<void*>(darwin_dirfd);
    }
    if (std::strcmp(s, "telldir") == 0 ||
        std::strcmp(s, "telldir$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_telldir);
    }
    if (std::strcmp(s, "seekdir") == 0 ||
        std::strcmp(s, "seekdir$INODE64") == 0) {
        return reinterpret_cast<void*>(darwin_seekdir);
    }

    // POSIX filesystem & descriptor I/O wrappers
    if (std::strcmp(s, "readlink") == 0) return reinterpret_cast<void*>(darwin_readlink);
    if (std::strcmp(s, "getcwd") == 0) return reinterpret_cast<void*>(darwin_getcwd);
    if (std::strcmp(s, "chdir") == 0) return reinterpret_cast<void*>(darwin_chdir);
    if (std::strcmp(s, "chmod") == 0) return reinterpret_cast<void*>(darwin_chmod);
    if (std::strcmp(s, "ftruncate") == 0) return reinterpret_cast<void*>(darwin_ftruncate);
    if (std::strcmp(s, "truncate") == 0) return reinterpret_cast<void*>(darwin_truncate);
    if (std::strcmp(s, "lseek") == 0) return reinterpret_cast<void*>(darwin_lseek);
    if (std::strcmp(s, "pread") == 0 ||
        std::strcmp(s, "pread$NOCANCEL") == 0) {
        return reinterpret_cast<void*>(darwin_pread);
    }
    if (std::strcmp(s, "pwrite") == 0 ||
        std::strcmp(s, "pwrite$NOCANCEL") == 0) {
        return reinterpret_cast<void*>(darwin_pwrite);
    }
    if (std::strcmp(s, "dup") == 0) return reinterpret_cast<void*>(darwin_dup);
    if (std::strcmp(s, "dup2") == 0) return reinterpret_cast<void*>(darwin_dup2);
    if (std::strcmp(s, "pipe") == 0) return reinterpret_cast<void*>(darwin_pipe);
    if (std::strcmp(s, "fcntl") == 0 ||
        std::strcmp(s, "fcntl$NOCANCEL") == 0) {
        return reinterpret_cast<void*>(darwin_fcntl_apple);
    }

    return nullptr;
}

} // namespace

extern "C" void* bir_resolve_darwin_fs_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;
    if (void* p = resolve_exact(sym)) return p;
    if (sym[0] == '_') return resolve_exact(sym + 1);
    return nullptr;
}
