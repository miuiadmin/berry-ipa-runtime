// Authentic Darwin libSystem.B.dylib ABI extension symbols for real Xcode ARM64 binaries:
//   - Thread-local Darwin-translated __error + __stdinp/__stdoutp/__stderrp
//   - Apple _FORTIFY_SOURCE checked string/memory/stdio primitives
//   - Apple os_unfair_lock 32-bit atomic mutex (C++20 atomic CAS + wait/notify)
//   - Apple arc4random* & getentropy (/dev/urandom + xorshift64* fallback)
//   - Darwin pthread ABI shims (1-arg pthread_setname_np, 64B mutex, 16B once, 8B key)
//   - Apple os_log stubs & sandboxed BSD string/env/time/filesystem helpers
#include "bir/darwin.h"
#include "bir/diag.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <string>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace {

static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) &&
                  alignof(std::atomic<uint32_t>) == alignof(uint32_t),
              "std::atomic<uint32_t> must match uint32_t layout");
static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t) &&
                  alignof(std::atomic<uint64_t>) == alignof(uint64_t),
              "std::atomic<uint64_t> must match uint64_t layout");

constexpr size_t kUnknownObjectSize = static_cast<size_t>(-1);
constexpr size_t kDarwinPathMax = 1024;
constexpr int kDarwinEperm = 1;
constexpr int kDarwinEio = 5;
constexpr int kDarwinEdeadlk = 11;
constexpr int kDarwinEfault = 14;
constexpr int kDarwinEbusy = 16;
constexpr int kDarwinEinval = 22;

// ---------------------------------------------------------------------------
// 1. Thread-local Darwin-translated errno (__error)
// ---------------------------------------------------------------------------
thread_local int tl_darwin_errno = 0;
thread_local int tl_last_host_errno = 0;
thread_local int tl_last_returned_darwin = 0;

void sync_host_errno() {
    const int host_e = errno;
    tl_last_host_errno = host_e;
    tl_darwin_errno = bir::linux_errno_to_darwin(host_e);
    tl_last_returned_darwin = tl_darwin_errno;
}

void set_host_and_darwin_errno(int host_e) {
    errno = host_e;
    sync_host_errno();
}

int* darwin_error() {
    const int host_e = errno;
    if (host_e != tl_last_host_errno) {
        tl_darwin_errno = bir::linux_errno_to_darwin(host_e);
        tl_last_host_errno = host_e;
        tl_last_returned_darwin = tl_darwin_errno;
    } else if (tl_darwin_errno != tl_last_returned_darwin) {
        // Preserve explicit guest writes to *__error().
        tl_last_returned_darwin = tl_darwin_errno;
        if (tl_darwin_errno == 0) {
            errno = 0;
            tl_last_host_errno = 0;
        }
    }
    return &tl_darwin_errno;
}

// ---------------------------------------------------------------------------
// 2. Darwin standard I/O stream pointers (__stdinp / __stdoutp / __stderrp)
// ---------------------------------------------------------------------------
FILE* g_darwin_stdinp = stdin;
FILE* g_darwin_stdoutp = stdout;
FILE* g_darwin_stderrp = stderr;

// ---------------------------------------------------------------------------
// 3. BSD string helpers + Apple _FORTIFY_SOURCE checked functions
// ---------------------------------------------------------------------------
size_t darwin_strlcpy(char* dst, const char* src, size_t dstsize) {
    if (!src) return 0;
    const size_t srclen = (strlen)(src);
    if (dst && dstsize > 0) {
        const size_t copy_len = (srclen >= dstsize) ? (dstsize - 1) : srclen;
        if (copy_len > 0) (memcpy)(dst, src, copy_len);
        dst[copy_len] = '\0';
    }
    return srclen;
}

size_t darwin_strlcat(char* dst, const char* src, size_t dstsize) {
    if (!src) return dst ? strnlen(dst, dstsize) : 0;
    const size_t srclen = (strlen)(src);
    if (!dst || dstsize == 0) return srclen;
    const size_t dstlen = strnlen(dst, dstsize);
    if (dstlen == dstsize) return dstsize + srclen;
    const size_t avail = dstsize - dstlen - 1;
    const size_t copy_len = (srclen > avail) ? avail : srclen;
    if (copy_len > 0) (memcpy)(dst + dstlen, src, copy_len);
    dst[dstlen + copy_len] = '\0';
    return dstlen + srclen;
}

void darwin_bzero(void* dst, size_t len) {
    if (dst && len > 0) (memset)(dst, 0, len);
}

[[noreturn]] void chk_fail_overflow() {
    abort();
}

void* darwin_memset_chk(void* dst, int value, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    if (len == 0) return dst;
    return (memset)(dst, value, len);
}

void* darwin_memcpy_chk(void* dst, const void* src, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    if (len == 0) return dst;
    return (memcpy)(dst, src, len);
}

void* darwin_memmove_chk(void* dst, const void* src, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    if (len == 0) return dst;
    return (memmove)(dst, src, len);
}

char* darwin_strcpy_chk(char* dst, const char* src, size_t dstlen) {
    const size_t needed = (strlen)(src) + 1;
    if (dstlen != kUnknownObjectSize && needed > dstlen) chk_fail_overflow();
    (memcpy)(dst, src, needed);
    return dst;
}

char* darwin_strncpy_chk(char* dst, const char* src, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    if (len == 0) return dst;
    const size_t srclen = strnlen(src, len);
    if (srclen > 0) (memcpy)(dst, src, srclen);
    if (srclen < len) (memset)(dst + srclen, 0, len - srclen);
    return dst;
}

size_t darwin_strlcpy_chk(char* dst, const char* src, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    return darwin_strlcpy(dst, src, len);
}

size_t darwin_strlcat_chk(char* dst, const char* src, size_t len, size_t dstlen) {
    if (dstlen != kUnknownObjectSize && len > dstlen) chk_fail_overflow();
    return darwin_strlcat(dst, src, len);
}

int darwin_vsnprintf_chk(char* str, size_t maxlen, int flag, size_t slen,
                         const char* fmt, va_list ap) {
    (void)flag;
    if (slen != kUnknownObjectSize && maxlen > slen) chk_fail_overflow();
    return (vsnprintf)(str, maxlen, fmt, ap);
}

int darwin_snprintf_chk(char* str, size_t maxlen, int flag, size_t slen,
                        const char* fmt, ...) {
    (void)flag;
    if (slen != kUnknownObjectSize && maxlen > slen) chk_fail_overflow();
    va_list ap;
    va_start(ap, fmt);
    const int rc = (vsnprintf)(str, maxlen, fmt, ap);
    va_end(ap);
    return rc;
}

// ---------------------------------------------------------------------------
// 4. Apple os_unfair_lock fast 32-bit atomic mutex (0=free, 1=locked, 2=contended)
// ---------------------------------------------------------------------------
bool unfair_word_trylock(uint32_t* lock_word) {
    auto* atom = reinterpret_cast<std::atomic<uint32_t>*>(lock_word);
    uint32_t expected = 0u;
    return atom->compare_exchange_strong(
        expected, 1u, std::memory_order_acquire, std::memory_order_relaxed);
}

void unfair_word_lock(uint32_t* lock_word) {
    auto* atom = reinterpret_cast<std::atomic<uint32_t>*>(lock_word);
    uint32_t expected = 0u;
    if (atom->compare_exchange_strong(
            expected, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
        return;
    }

    for (int spin = 0; spin < 64; ++spin) {
        if (atom->load(std::memory_order_relaxed) == 0u) {
            expected = 0u;
            if (atom->compare_exchange_weak(
                    expected, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
                return;
            }
        }
        sched_yield();
    }

    for (;;) {
        const uint32_t cur = atom->load(std::memory_order_relaxed);
        if (cur == 0u) {
            expected = 0u;
            if (atom->compare_exchange_weak(
                    expected, 2u, std::memory_order_acquire, std::memory_order_relaxed)) {
                return;
            }
            continue;
        }
        if (cur == 1u) {
            expected = 1u;
            atom->compare_exchange_weak(
                expected, 2u, std::memory_order_relaxed, std::memory_order_relaxed);
        }
        atom->wait(2u, std::memory_order_relaxed);
    }
}

void unfair_word_unlock(uint32_t* lock_word) {
    auto* atom = reinterpret_cast<std::atomic<uint32_t>*>(lock_word);
    const uint32_t prev = atom->exchange(0u, std::memory_order_release);
    if (prev == 2u) {
        atom->notify_one();
    }
}

void darwin_os_unfair_lock_lock(uint32_t* lock) {
    if (!lock) return;
    unfair_word_lock(lock);
}

bool darwin_os_unfair_lock_trylock(uint32_t* lock) {
    if (!lock) return false;
    return unfair_word_trylock(lock);
}

void darwin_os_unfair_lock_unlock(uint32_t* lock) {
    if (!lock) return;
    unfair_word_unlock(lock);
}

void darwin_os_unfair_lock_assert_owner(const uint32_t* lock) {
    (void)lock;
}

void darwin_os_unfair_lock_assert_not_owner(const uint32_t* lock) {
    (void)lock;
}

// ---------------------------------------------------------------------------
// 5. Apple randomness & entropy (arc4random* / getentropy)
//    Backed by /dev/urandom with atomic xorshift64* fallback
// ---------------------------------------------------------------------------
std::atomic<uint64_t> g_fallback_rng_state{0};

uint64_t next_xorshift64star() {
    uint64_t s = g_fallback_rng_state.load(std::memory_order_relaxed);
    if (s == 0) {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t seed = static_cast<uint64_t>(ts.tv_sec) * 0x9E3779B97F4A7C15ULL ^
                        static_cast<uint64_t>(ts.tv_nsec) * 0xBF58476D1CE4E5B9ULL ^
                        (static_cast<uint64_t>(getpid()) << 32) ^
                        reinterpret_cast<uintptr_t>(&ts);
        if (seed == 0) seed = 0x2545F4914F6CDD1DULL;
        uint64_t zero = 0;
        if (g_fallback_rng_state.compare_exchange_strong(
                zero, seed, std::memory_order_relaxed, std::memory_order_relaxed)) {
            s = seed;
        } else {
            s = zero;
        }
    }

    for (;;) {
        uint64_t next = s;
        next ^= next >> 12;
        next ^= next << 25;
        next ^= next >> 27;
        if (next == 0) next = 0x9E3779B97F4A7C15ULL;
        if (g_fallback_rng_state.compare_exchange_weak(
                s, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next * 0x2545F4914F6CDD1DULL;
        }
    }
}

void fill_xorshift64star(uint8_t* out, size_t nbytes) {
    size_t off = 0;
    while (off < nbytes) {
        const uint64_t word = next_xorshift64star();
        const size_t chunk = (nbytes - off < sizeof(word)) ? (nbytes - off) : sizeof(word);
        (memcpy)(out + off, &word, chunk);
        off += chunk;
    }
}

bool fill_from_urandom(uint8_t* out, size_t nbytes) {
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < nbytes) {
        const ssize_t r = ::read(fd, out + off, nbytes - off);
        if (r > 0) {
            off += static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        ::close(fd);
        return false;
    }
    ::close(fd);
    return true;
}

void fill_entropy_bytes(uint8_t* out, size_t nbytes) {
    if (!out || nbytes == 0) return;
    if (!fill_from_urandom(out, nbytes)) {
        fill_xorshift64star(out, nbytes);
    }
}

thread_local uint8_t tl_rng_pool[256];
thread_local size_t tl_rng_pos = sizeof(tl_rng_pool);

void darwin_arc4random_buf(void* buf, size_t nbytes) {
    if (!buf || nbytes == 0) return;
    auto* out = static_cast<uint8_t*>(buf);
    if (nbytes >= 64) {
        fill_entropy_bytes(out, nbytes);
        return;
    }
    size_t off = 0;
    while (off < nbytes) {
        if (tl_rng_pos >= sizeof(tl_rng_pool)) {
            fill_entropy_bytes(tl_rng_pool, sizeof(tl_rng_pool));
            tl_rng_pos = 0;
        }
        const size_t avail = sizeof(tl_rng_pool) - tl_rng_pos;
        const size_t take = (nbytes - off < avail) ? (nbytes - off) : avail;
        (memcpy)(out + off, tl_rng_pool + tl_rng_pos, take);
        tl_rng_pos += take;
        off += take;
    }
}

uint32_t darwin_arc4random() {
    uint32_t value = 0;
    darwin_arc4random_buf(&value, sizeof(value));
    return value;
}

uint32_t darwin_arc4random_uniform(uint32_t upper_bound) {
    if (upper_bound < 2u) return 0u;
    const uint32_t min_val = (0u - upper_bound) % upper_bound;
    for (;;) {
        const uint32_t r = darwin_arc4random();
        if (r >= min_val) return r % upper_bound;
    }
}

int darwin_getentropy(void* buf, size_t buflen) {
    if (buflen > 256u) {
        set_host_and_darwin_errno(kDarwinEio);
        return -1;
    }
    if (buflen == 0u) return 0;
    if (!buf) {
        set_host_and_darwin_errno(kDarwinEfault);
        return -1;
    }
    fill_entropy_bytes(static_cast<uint8_t*>(buf), buflen);
    return 0;
}

// ---------------------------------------------------------------------------
// 6. Darwin pthread ABI shims
// ---------------------------------------------------------------------------
uint64_t current_thread_id() {
#if defined(__APPLE__)
    uint64_t tid = 0;
    ::pthread_threadid_np(nullptr, &tid);
    return tid ? tid : 1ull;
#elif defined(__linux__)
    const long tid = syscall(SYS_gettid);
    return (tid > 0) ? static_cast<uint64_t>(tid) : 1ull;
#else
    return 1ull;
#endif
}

// Darwin 1-argument pthread_setname_np(const char*)
int darwin_pthread_setname_np(const char* name) {
    if (!name) return kDarwinEinval;
#if defined(__APPLE__)
    return ::pthread_setname_np(name);
#elif defined(__linux__)
    // Linux/Android limits thread names to 15 chars + NUL (Darwin allows 63).
    char short_name[16];
    darwin_strlcpy(short_name, name, sizeof(short_name));
    const int rc = ::pthread_setname_np(::pthread_self(), short_name);
    return (rc == 0) ? 0 : bir::linux_errno_to_darwin(rc);
#else
    (void)name;
    return 0;
#endif
}

int darwin_pthread_main_np() {
#if defined(__APPLE__)
    return ::pthread_main_np();
#elif defined(__linux__)
    return (static_cast<pid_t>(syscall(SYS_gettid)) == ::getpid()) ? 1 : 0;
#else
    return 1;
#endif
}

uint32_t darwin_pthread_mach_thread_np(uintptr_t thread_handle) {
    if (thread_handle == 0) return 0x104u;
#if defined(__APPLE__)
    const uint32_t port = static_cast<uint32_t>(
        ::pthread_mach_thread_np(reinterpret_cast<pthread_t>(thread_handle)));
    return port ? port : 0x104u;
#elif defined(__linux__)
    if (thread_handle == static_cast<uintptr_t>(::pthread_self())) {
        const long tid = syscall(SYS_gettid);
        if (tid > 0) return static_cast<uint32_t>(tid) | 0x100u;
        return 0x104u;
    }
    const uint32_t folded =
        static_cast<uint32_t>((thread_handle ^ (thread_handle >> 32)) & 0x7FFFFFFFu);
    return folded ? folded : 0x104u;
#else
    const uint32_t folded =
        static_cast<uint32_t>((thread_handle ^ (thread_handle >> 32)) & 0x7FFFFFFFu);
    return folded ? folded : 0x104u;
#endif
}

// Darwin pthread_mutex_t is 64B (sig=0x32AAABA7 at offset 0); Android Bionic is 40B.
// Our 32B in-place state fits both layouts and natively honors Darwin PTHREAD_MUTEX_INITIALIZER
// ({0x32AAABA7, {0}}) as well as zero-initialized mutexes with zero heap allocation.
constexpr int64_t kDarwinMutexSigInit = 0x32AAABA7LL;
constexpr int32_t kDarwinMutexNormal = 0;
constexpr int32_t kDarwinMutexErrorCheck = 1;
constexpr int32_t kDarwinMutexRecursive = 2;

struct DarwinMutexState {
    int64_t sig;
    uint32_t lock_word;
    int32_t type;
    uint32_t recursion;
    uint32_t reserved;
    uint64_t owner;
};
static_assert(sizeof(DarwinMutexState) == 32);

int darwin_pthread_mutexattr_init(void* attr_ptr) {
    if (!attr_ptr) return kDarwinEinval;
    *reinterpret_cast<int64_t*>(attr_ptr) = 0;
    return 0;
}
int darwin_pthread_mutexattr_destroy(void*) { return 0; }
int darwin_pthread_mutexattr_settype(void* attr_ptr, int type) {
    if (!attr_ptr) return kDarwinEinval;
    *reinterpret_cast<int64_t*>(attr_ptr) = static_cast<int64_t>(type);
    return 0;
}
int darwin_pthread_mutexattr_setpolicy_np(void*, int) { return 0; }

int darwin_pthread_mutex_init(void* mutex_ptr, const void* attr_ptr) {
    if (!mutex_ptr) return kDarwinEinval;
    int32_t mt = kDarwinMutexNormal;
    if (attr_ptr) {
        const int64_t t = *reinterpret_cast<const int64_t*>(attr_ptr);
        if (t >= 0 && t <= 3) mt = static_cast<int32_t>(t);
    }
    auto* m = reinterpret_cast<DarwinMutexState*>(mutex_ptr);
    bir_diag_log(BIR_DIAG_INFO, "mutex", "init ptr=%p before=%llx",
                 mutex_ptr, (unsigned long long)m->sig);
    m->sig = kDarwinMutexSigInit;
    m->lock_word = 0u;
    m->type = mt;
    m->recursion = 0u;
    m->reserved = 0u;
    m->owner = 0ull;
    return 0;
}

int darwin_pthread_mutex_lock(void* mutex_ptr) {
    if (!mutex_ptr) return kDarwinEinval;
    auto* m = reinterpret_cast<DarwinMutexState*>(mutex_ptr);
    if (m->sig != kDarwinMutexSigInit && m->sig > 0 && m->sig < 0x100000000LL) {
        bir_diag_log(BIR_DIAG_WARN, "mutex", "bad ptr=%p sig=%llx lockword=%x ra=%p",
                     mutex_ptr, (unsigned long long)m->sig, m->lock_word,
                     __builtin_return_address(0));
        fprintf(stderr, "[bir/mutex] bad ptr=%p sig=%llx lockword=%x ra=%p\n",
                mutex_ptr, (unsigned long long)m->sig, m->lock_word,
                __builtin_return_address(0));
        sleep(60);
    }
    const uint64_t self = current_thread_id();
    auto* owner_atom = reinterpret_cast<std::atomic<uint64_t>*>(&m->owner);

    if (m->type == kDarwinMutexRecursive || m->type == kDarwinMutexErrorCheck) {
        if (owner_atom->load(std::memory_order_relaxed) == self) {
            if (m->type == kDarwinMutexRecursive) {
                ++m->recursion;
                return 0;
            }
            return kDarwinEdeadlk;
        }
    }

    unfair_word_lock(&m->lock_word);
    owner_atom->store(self, std::memory_order_relaxed);
    m->recursion = 1u;
    return 0;
}

int darwin_pthread_mutex_trylock(void* mutex_ptr) {
    if (!mutex_ptr) return kDarwinEinval;
    auto* m = reinterpret_cast<DarwinMutexState*>(mutex_ptr);
    const uint64_t self = current_thread_id();
    auto* owner_atom = reinterpret_cast<std::atomic<uint64_t>*>(&m->owner);

    if (m->type == kDarwinMutexRecursive &&
        owner_atom->load(std::memory_order_relaxed) == self) {
        ++m->recursion;
        return 0;
    }

    if (!unfair_word_trylock(&m->lock_word)) {
        return kDarwinEbusy;
    }
    owner_atom->store(self, std::memory_order_relaxed);
    m->recursion = 1u;
    return 0;
}

int darwin_pthread_mutex_unlock(void* mutex_ptr) {
    if (!mutex_ptr) return kDarwinEinval;
    auto* m = reinterpret_cast<DarwinMutexState*>(mutex_ptr);
    auto* owner_atom = reinterpret_cast<std::atomic<uint64_t>*>(&m->owner);

    if (m->type == kDarwinMutexErrorCheck &&
        owner_atom->load(std::memory_order_relaxed) != current_thread_id()) {
        return kDarwinEperm;
    }
    if (m->type == kDarwinMutexRecursive && m->recursion > 1u) {
        --m->recursion;
        return 0;
    }

    m->recursion = 0u;
    owner_atom->store(0ull, std::memory_order_relaxed);
    unfair_word_unlock(&m->lock_word);
    return 0;
}

int darwin_pthread_mutex_destroy(void* mutex_ptr) {
    if (!mutex_ptr) return kDarwinEinval;
    auto* m = reinterpret_cast<DarwinMutexState*>(mutex_ptr);
    auto* lock_atom = reinterpret_cast<std::atomic<uint32_t>*>(&m->lock_word);
    if (lock_atom->load(std::memory_order_acquire) != 0u) {
        return kDarwinEbusy;
    }
    m->sig = 0;
    m->recursion = 0u;
    m->owner = 0ull;
    return 0;
}

// Darwin pthread_once_t is 16B ({0x30B1BCBA, {0}}); Android Bionic is 4B (0).
// Operating solely on the leading 32-bit atomic word supports both seamlessly.
constexpr uint32_t kDarwinOnceInit = 0x30B1BCBAu;
constexpr uint32_t kDarwinOnceInProgress = 0x30B1BCBBu;
constexpr uint32_t kDarwinOnceDone = 0x30B1BCBCu;

int darwin_pthread_once(void* once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return kDarwinEinval;
    auto* state = reinterpret_cast<std::atomic<uint32_t>*>(once_control);
    uint32_t cur = state->load(std::memory_order_acquire);
    if (cur == kDarwinOnceDone) return 0;

    for (;;) {
        if (cur == kDarwinOnceDone) return 0;
        if (cur == kDarwinOnceInit || cur == 0u) {
            if (state->compare_exchange_strong(
                    cur, kDarwinOnceInProgress,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                init_routine();
                state->store(kDarwinOnceDone, std::memory_order_release);
                state->notify_all();
                return 0;
            }
            continue;
        }
        if (cur == kDarwinOnceInProgress) {
            state->wait(kDarwinOnceInProgress, std::memory_order_acquire);
            cur = state->load(std::memory_order_acquire);
            continue;
        }
        return kDarwinEinval;
    }
}

// Darwin ARM64 pthread_key_t is 8B unsigned long (Android Bionic is 4B int).
int darwin_pthread_key_create(uint64_t* key, void (*destructor)(void*)) {
    if (!key) return kDarwinEinval;
    pthread_key_t host_key{};
    const int rc = ::pthread_key_create(&host_key, destructor);
    if (rc != 0) return bir::linux_errno_to_darwin(rc);
    *key = static_cast<uint64_t>(host_key);
    return 0;
}

void* darwin_pthread_getspecific(uint64_t key) {
    return ::pthread_getspecific(static_cast<pthread_key_t>(key));
}

int darwin_pthread_setspecific(uint64_t key, const void* value) {
    const int rc = ::pthread_setspecific(static_cast<pthread_key_t>(key), value);
    return (rc == 0) ? 0 : bir::linux_errno_to_darwin(rc);
}

int darwin_pthread_key_delete(uint64_t key) {
    const int rc = ::pthread_key_delete(static_cast<pthread_key_t>(key));
    return (rc == 0) ? 0 : bir::linux_errno_to_darwin(rc);
}

// ---------------------------------------------------------------------------
// 7. Apple os_log stubs
// ---------------------------------------------------------------------------
struct DarwinOsLogDummy {
    uint64_t magic;
    uint32_t enabled;
    uint32_t reserved;
};

DarwinOsLogDummy g_darwin_os_log_default{0x4F534C4F47444546ULL, 0u, 0u};
DarwinOsLogDummy g_darwin_os_log_disabled{0x4F534C4F47444953ULL, 0u, 0u};

void* darwin_os_log_create(const char* subsystem, const char* category) {
    (void)subsystem;
    (void)category;
    return &g_darwin_os_log_default;
}

bool darwin_os_log_type_enabled(void* oslog, uint8_t type) {
    (void)oslog;
    (void)type;
    return false;
}

void darwin_os_log_impl(void* dso, void* log, uint8_t type,
                        const char* format, uint8_t* buf, uint32_t size) {
    (void)dso;
    (void)log;
    (void)type;
    (void)format;
    (void)buf;
    (void)size;
}

// ---------------------------------------------------------------------------
// 8. Environment, Time & Path-Sandboxed BSD File Helpers
// ---------------------------------------------------------------------------
char* darwin_getenv(const char* name) {
    if (!name) return nullptr;
    return ::getenv(name);
}

int darwin_setenv(const char* name, const char* value, int overwrite) {
    if (!name || !name[0] || strchr(name, '=') != nullptr) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::setenv(name, value ? value : "", overwrite);
    if (rc != 0) sync_host_errno();
    return rc;
}

int darwin_unsetenv(const char* name) {
    if (!name || !name[0] || strchr(name, '=') != nullptr) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::unsetenv(name);
    if (rc != 0) sync_host_errno();
    return rc;
}

// Darwin ARM64 struct timeval: int64_t tv_sec + int32_t tv_usec + int32_t pad (16B).
// Zeroing pad keeps the layout identical to Linux/Android 16B timeval on little-endian ARM64.
struct DarwinTimeval {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t pad;
};
static_assert(sizeof(DarwinTimeval) == 16);

struct DarwinTimezone {
    int32_t tz_minuteswest;
    int32_t tz_dsttime;
};

int darwin_gettimeofday(DarwinTimeval* tv, DarwinTimezone* tz) {
    timeval host_tv{};
    struct timezone host_tz{};
    const int rc = ::gettimeofday(tv ? &host_tv : nullptr, tz ? &host_tz : nullptr);
    if (rc != 0) {
        sync_host_errno();
        return rc;
    }
    if (tv) {
        tv->tv_sec = static_cast<int64_t>(host_tv.tv_sec);
        tv->tv_usec = static_cast<int32_t>(host_tv.tv_usec);
        tv->pad = 0;
    }
    if (tz) {
        tz->tz_minuteswest = static_cast<int32_t>(host_tz.tz_minuteswest);
        tz->tz_dsttime = static_cast<int32_t>(host_tz.tz_dsttime);
    }
    return 0;
}

clockid_t translate_darwin_clockid(int darwin_clk) {
    switch (darwin_clk) {
        case 0:  return CLOCK_REALTIME;            // Darwin CLOCK_REALTIME
        case 1:  return CLOCK_MONOTONIC;           // Host CLOCK_MONOTONIC fallback
        case 4:                                    // Darwin CLOCK_MONOTONIC_RAW
        case 5:                                    // Darwin CLOCK_MONOTONIC_RAW_APPROX
#ifdef CLOCK_MONOTONIC_RAW
            return CLOCK_MONOTONIC_RAW;
#else
            return CLOCK_MONOTONIC;
#endif
        case 6:                                    // Darwin CLOCK_MONOTONIC
        case 8:                                    // Darwin CLOCK_UPTIME_RAW
        case 9:                                    // Darwin CLOCK_UPTIME_RAW_APPROX
            return CLOCK_MONOTONIC;
        case 12: return CLOCK_PROCESS_CPUTIME_ID;  // Darwin CLOCK_PROCESS_CPUTIME_ID
        case 16: return CLOCK_THREAD_CPUTIME_ID;   // Darwin CLOCK_THREAD_CPUTIME_ID
        default: return static_cast<clockid_t>(darwin_clk);
    }
}

int darwin_clock_gettime(int darwin_clk_id, timespec* tp) {
    if (!tp) {
        set_host_and_darwin_errno(EFAULT);
        return -1;
    }
    const int rc = ::clock_gettime(translate_darwin_clockid(darwin_clk_id), tp);
    if (rc != 0) sync_host_errno();
    return rc;
}

int darwin_unlink(const char* path) {
    std::string host_path;
    if (!bir::translate_darwin_path(path, host_path)) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::unlink(host_path.c_str());
    if (rc != 0) sync_host_errno();
    return rc;
}

int darwin_mkdir(const char* path, mode_t mode) {
    std::string host_path;
    if (!bir::translate_darwin_path(path, host_path)) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::mkdir(host_path.c_str(), mode);
    if (rc != 0) sync_host_errno();
    return rc;
}

int darwin_rename(const char* oldpath, const char* newpath) {
    std::string old_host;
    std::string new_host;
    if (!bir::translate_darwin_path(oldpath, old_host) ||
        !bir::translate_darwin_path(newpath, new_host)) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::rename(old_host.c_str(), new_host.c_str());
    if (rc != 0) sync_host_errno();
    return rc;
}

int darwin_access(const char* path, int mode) {
    std::string host_path;
    if (!bir::translate_darwin_path(path, host_path)) {
        set_host_and_darwin_errno(EINVAL);
        return -1;
    }
    const int rc = ::access(host_path.c_str(), mode);
    if (rc != 0) sync_host_errno();
    return rc;
}

char* darwin_realpath(const char* path, char* resolved_path) {
    std::string host_path;
    if (!bir::translate_darwin_path(path, host_path)) {
        set_host_and_darwin_errno(EINVAL);
        return nullptr;
    }
    char host_buf[PATH_MAX];
    if (!::realpath(host_path.c_str(), host_buf)) {
        sync_host_errno();
        return nullptr;
    }
    if (!resolved_path) {
        char* dup = ::strdup(host_buf);
        if (!dup) sync_host_errno();
        return dup;
    }
    const size_t out_len = (strlen)(host_buf);
    if (out_len >= kDarwinPathMax) {
        set_host_and_darwin_errno(ENAMETOOLONG);
        return nullptr;
    }
    (memcpy)(resolved_path, host_buf, out_len + 1);
    return resolved_path;
}

void darwin_atomic_store_generic(size_t size, void* ptr, const void* val, int) {
    if (!ptr || !val || size == 0u) return;
    memcpy(ptr, val, size);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void darwin_atomic_load_generic(size_t size, const void* ptr, void* ret, int) {
    if (!ptr || !ret || size == 0u) return;
    memcpy(ret, ptr, size);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
void darwin_atomic_exchange_generic(size_t size, void* ptr, const void* val, void* ret, int) {
    if (!ptr || !val || size == 0u) return;
    if (ret) memcpy(ret, ptr, size);
    memcpy(ptr, val, size);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
bool darwin_atomic_compare_exchange_generic(size_t size, void* ptr, void* expected,
                                            const void* desired, int, int) {
    if (!ptr || !expected || !desired || size == 0u) return false;
    if (memcmp(ptr, expected, size) == 0) {
        memcpy(ptr, desired, size);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;
    }
    memcpy(expected, ptr, size);
    return false;
}

// ---- libc++ C++ ABI mutex / condition_variable / thread minimal shims ----
static std::atomic<int> g_cxx_mutex_logs{0};
static void cxx_mutex_dbg(const char* op, void* p) {
    if (g_cxx_mutex_logs.fetch_add(1) > 120) return;
    unsigned long long sig = 0, owner = 0; uint32_t lw = 0, typ = 0;
    if (p) {
        auto* m = reinterpret_cast<const DarwinMutexState*>(p);
        sig = (unsigned long long)m->sig; lw = m->lock_word; typ = m->type;
        owner = (unsigned long long)m->owner;
    }
    bir_diag_log(BIR_DIAG_INFO, "cxx", "mutex %s p=%p sig=%llx lw=%x type=%u owner=%llx",
                 op, p, sig, lw, typ, owner);
}
void libcxx_mutex_lock_shim(void* p) {
    if (p) {
        auto* m = reinterpret_cast<DarwinMutexState*>(p);
        if (m->type == kDarwinMutexNormal) m->type = kDarwinMutexRecursive;
    }
    cxx_mutex_dbg("lock>", p);
    darwin_pthread_mutex_lock(p);
    cxx_mutex_dbg("lock<", p);
}
void libcxx_mutex_unlock_shim(void* p) {
    cxx_mutex_dbg("unlock>", p);
    darwin_pthread_mutex_unlock(p);
    cxx_mutex_dbg("unlock<", p);
}
int libcxx_mutex_trylock_shim(void* p) {
    if (p) {
        auto* m = reinterpret_cast<DarwinMutexState*>(p);
        if (m->type == kDarwinMutexNormal) m->type = kDarwinMutexRecursive;
    }
    return darwin_pthread_mutex_trylock(p) == 0 ? 1 : 0;
}
void libcxx_mutex_destroy_shim(void*) {}
void libcxx_recursive_mutex_ctor(void* p) {
    if (!p) return;
    darwin_pthread_mutex_init(p, nullptr);
    reinterpret_cast<DarwinMutexState*>(p)->type = kDarwinMutexRecursive;
}
static void ensure_recursive_mutex_state(void* p) {
    if (!p) return;
    auto* m = reinterpret_cast<DarwinMutexState*>(p);
    if (m->sig == 0) {
        darwin_pthread_mutex_init(p, nullptr);
    }
    if (m->type == kDarwinMutexNormal) m->type = kDarwinMutexRecursive;
}
void libcxx_recursive_mutex_lock_shim(void* p) {
    ensure_recursive_mutex_state(p);
    cxx_mutex_dbg("rlock>", p);
    darwin_pthread_mutex_lock(p);
    cxx_mutex_dbg("rlock<", p);
}
void libcxx_recursive_mutex_unlock_shim(void* p) {
    cxx_mutex_dbg("runlock>", p);
    darwin_pthread_mutex_unlock(p);
    cxx_mutex_dbg("runlock<", p);
}
int libcxx_recursive_mutex_trylock_shim(void* p) {
    ensure_recursive_mutex_state(p);
    return darwin_pthread_mutex_trylock(p) == 0 ? 1 : 0;
}
void libcxx_condvar_notify_shim(void*) {}
void libcxx_condvar_wait_shim(void*, void*) {}
void libcxx_condvar_destroy_shim(void*) {}
void libcxx_thread_struct_ctor(void*) {}
void libcxx_thread_struct_dtor(void*) {}
void* libcxx_thread_local_data() {
    static int dummy = 0;
    return &dummy;
}
void libcxx_thread_detach(void*) {}
void libcxx_thread_dtor(void*) {}
void libcxx_this_thread_sleep_for(const void* dur_ptr) {
    if (!dur_ptr) return;
    int64_t ns = *reinterpret_cast<const int64_t*>(dur_ptr);
    if (ns <= 0) return;
    long long us = static_cast<long long>(ns / 1000);
    if (us <= 0) us = 1;
    if (us > 2000000) us = 2000000;
    usleep(static_cast<useconds_t>(us));
}

void* resolve_exact(const char* s) {
    // errno & stdio globals
    if (strcmp(s, "__error") == 0) return reinterpret_cast<void*>(darwin_error);
    if (strcmp(s, "__stdinp") == 0) {
        if (!g_darwin_stdinp) g_darwin_stdinp = stdin;
        return &g_darwin_stdinp;
    }
    if (strcmp(s, "__stdoutp") == 0) {
        if (!g_darwin_stdoutp) g_darwin_stdoutp = stdout;
        return &g_darwin_stdoutp;
    }
    if (strcmp(s, "__stderrp") == 0) {
        if (!g_darwin_stderrp) g_darwin_stderrp = stderr;
        return &g_darwin_stderrp;
    }

    // compiler-rt outlined atomics (Apple libSystem ___atomic_*)
    if (strcmp(s, "__atomic_store") == 0)
        return reinterpret_cast<void*>(darwin_atomic_store_generic);
    if (strcmp(s, "__atomic_load") == 0)
        return reinterpret_cast<void*>(darwin_atomic_load_generic);
    if (strcmp(s, "__atomic_exchange") == 0)
        return reinterpret_cast<void*>(darwin_atomic_exchange_generic);
    if (strcmp(s, "__atomic_compare_exchange") == 0)
        return reinterpret_cast<void*>(darwin_atomic_compare_exchange_generic);

    // libc++ C++ ABI（mutex / recursive_mutex / condition_variable / thread 基础件）
    if (strcmp(s, "_ZNSt3__15mutex4lockEv") == 0) return reinterpret_cast<void*>(libcxx_mutex_lock_shim);
    if (strcmp(s, "_ZNSt3__15mutex6unlockEv") == 0) return reinterpret_cast<void*>(libcxx_mutex_unlock_shim);
    if (strcmp(s, "_ZNSt3__15mutex8try_lockEv") == 0) return reinterpret_cast<void*>(libcxx_mutex_trylock_shim);
    if (strcmp(s, "_ZNSt3__15mutexD1Ev") == 0 || strcmp(s, "_ZNSt3__15mutexC1Ev") == 0) return reinterpret_cast<void*>(libcxx_mutex_destroy_shim);
    if (strcmp(s, "_ZNSt3__115recursive_mutexC1Ev") == 0 || strcmp(s, "_ZNSt3__115recursive_mutexC2Ev") == 0) return reinterpret_cast<void*>(libcxx_recursive_mutex_ctor);
    if (strcmp(s, "_ZNSt3__115recursive_mutexD1Ev") == 0) return reinterpret_cast<void*>(libcxx_mutex_destroy_shim);
    if (strcmp(s, "_ZNSt3__115recursive_mutex4lockEv") == 0) return reinterpret_cast<void*>(libcxx_recursive_mutex_lock_shim);
    if (strcmp(s, "_ZNSt3__115recursive_mutex6unlockEv") == 0) return reinterpret_cast<void*>(libcxx_recursive_mutex_unlock_shim);
    if (strcmp(s, "_ZNSt3__115recursive_mutex8try_lockEv") == 0) return reinterpret_cast<void*>(libcxx_recursive_mutex_trylock_shim);
    if (strcmp(s, "_ZNSt3__118condition_variable10notify_allEv") == 0 ||
        strcmp(s, "_ZNSt3__118condition_variable10notify_oneEv") == 0 ||
        strcmp(s, "_ZNSt3__118condition_variableD1Ev") == 0)
        return reinterpret_cast<void*>(libcxx_condvar_notify_shim);
    if (strcmp(s, "_ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE") == 0)
        return reinterpret_cast<void*>(libcxx_condvar_wait_shim);
    if (strcmp(s, "_ZNSt3__115__thread_structC1Ev") == 0) return reinterpret_cast<void*>(libcxx_thread_struct_ctor);
    if (strcmp(s, "_ZNSt3__115__thread_structD1Ev") == 0) return reinterpret_cast<void*>(libcxx_thread_struct_dtor);
    if (strcmp(s, "_ZNSt3__119__thread_local_dataEv") == 0) return reinterpret_cast<void*>(libcxx_thread_local_data);
    if (strcmp(s, "_ZNSt3__16thread6detachEv") == 0) return reinterpret_cast<void*>(libcxx_thread_detach);
    if (strcmp(s, "_ZNSt3__16threadD1Ev") == 0) return reinterpret_cast<void*>(libcxx_thread_dtor);
    if (strcmp(s, "_ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE") == 0)
        return reinterpret_cast<void*>(libcxx_this_thread_sleep_for);

    // Apple _FORTIFY_SOURCE checked functions
    if (strcmp(s, "__memset_chk") == 0) return reinterpret_cast<void*>(darwin_memset_chk);
    if (strcmp(s, "__memcpy_chk") == 0) return reinterpret_cast<void*>(darwin_memcpy_chk);
    if (strcmp(s, "__memmove_chk") == 0) return reinterpret_cast<void*>(darwin_memmove_chk);
    if (strcmp(s, "__strcpy_chk") == 0) return reinterpret_cast<void*>(darwin_strcpy_chk);
    if (strcmp(s, "__strncpy_chk") == 0) return reinterpret_cast<void*>(darwin_strncpy_chk);
    if (strcmp(s, "__strlcpy_chk") == 0) return reinterpret_cast<void*>(darwin_strlcpy_chk);
    if (strcmp(s, "__strlcat_chk") == 0) return reinterpret_cast<void*>(darwin_strlcat_chk);
    if (strcmp(s, "__snprintf_chk") == 0) return reinterpret_cast<void*>(darwin_snprintf_chk);
    if (strcmp(s, "__vsnprintf_chk") == 0) return reinterpret_cast<void*>(darwin_vsnprintf_chk);

    // Apple os_unfair_lock
    if (strcmp(s, "os_unfair_lock_lock") == 0) return reinterpret_cast<void*>(darwin_os_unfair_lock_lock);
    if (strcmp(s, "os_unfair_lock_trylock") == 0) return reinterpret_cast<void*>(darwin_os_unfair_lock_trylock);
    if (strcmp(s, "os_unfair_lock_unlock") == 0) return reinterpret_cast<void*>(darwin_os_unfair_lock_unlock);
    if (strcmp(s, "os_unfair_lock_assert_owner") == 0) return reinterpret_cast<void*>(darwin_os_unfair_lock_assert_owner);
    if (strcmp(s, "os_unfair_lock_assert_not_owner") == 0) return reinterpret_cast<void*>(darwin_os_unfair_lock_assert_not_owner);

    // Apple randomness & entropy
    if (strcmp(s, "arc4random") == 0) return reinterpret_cast<void*>(darwin_arc4random);
    if (strcmp(s, "arc4random_buf") == 0) return reinterpret_cast<void*>(darwin_arc4random_buf);
    if (strcmp(s, "arc4random_uniform") == 0) return reinterpret_cast<void*>(darwin_arc4random_uniform);
    if (strcmp(s, "getentropy") == 0) return reinterpret_cast<void*>(darwin_getentropy);

    // Darwin pthread ABI
    if (strcmp(s, "pthread_setname_np") == 0) return reinterpret_cast<void*>(darwin_pthread_setname_np);
    if (strcmp(s, "pthread_main_np") == 0) return reinterpret_cast<void*>(darwin_pthread_main_np);
    if (strcmp(s, "pthread_mach_thread_np") == 0) return reinterpret_cast<void*>(darwin_pthread_mach_thread_np);
    if (strcmp(s, "pthread_mutexattr_init") == 0) return reinterpret_cast<void*>(darwin_pthread_mutexattr_init);
    if (strcmp(s, "pthread_mutexattr_destroy") == 0) return reinterpret_cast<void*>(darwin_pthread_mutexattr_destroy);
    if (strcmp(s, "pthread_mutexattr_settype") == 0) return reinterpret_cast<void*>(darwin_pthread_mutexattr_settype);
    if (strcmp(s, "pthread_mutexattr_setpolicy_np") == 0) return reinterpret_cast<void*>(darwin_pthread_mutexattr_setpolicy_np);
    if (strcmp(s, "pthread_self") == 0) return reinterpret_cast<void*>(+[]() -> uint64_t { return (uint64_t)(uintptr_t)::pthread_self(); });
    if (strcmp(s, "pthread_equal") == 0) return reinterpret_cast<void*>(+[](uint64_t a, uint64_t b) -> int { return a == b ? 1 : 0; });
    if (strcmp(s, "pthread_mutex_init") == 0) return reinterpret_cast<void*>(darwin_pthread_mutex_init);
    if (strcmp(s, "pthread_mutex_lock") == 0) return reinterpret_cast<void*>(darwin_pthread_mutex_lock);
    if (strcmp(s, "pthread_mutex_trylock") == 0) return reinterpret_cast<void*>(darwin_pthread_mutex_trylock);
    if (strcmp(s, "pthread_mutex_unlock") == 0) return reinterpret_cast<void*>(darwin_pthread_mutex_unlock);
    if (strcmp(s, "pthread_mutex_destroy") == 0) return reinterpret_cast<void*>(darwin_pthread_mutex_destroy);
    if (strcmp(s, "pthread_once") == 0) return reinterpret_cast<void*>(darwin_pthread_once);
    if (strcmp(s, "pthread_key_create") == 0) return reinterpret_cast<void*>(darwin_pthread_key_create);
    if (strcmp(s, "pthread_getspecific") == 0) return reinterpret_cast<void*>(darwin_pthread_getspecific);
    if (strcmp(s, "pthread_setspecific") == 0) return reinterpret_cast<void*>(darwin_pthread_setspecific);
    if (strcmp(s, "pthread_key_delete") == 0) return reinterpret_cast<void*>(darwin_pthread_key_delete);

    // Apple os_log stubs
    if (strcmp(s, "os_log_create") == 0) return reinterpret_cast<void*>(darwin_os_log_create);
    if (strcmp(s, "os_log_type_enabled") == 0) return reinterpret_cast<void*>(darwin_os_log_type_enabled);
    if (strcmp(s, "_os_log_default") == 0) return &g_darwin_os_log_default;
    if (strcmp(s, "_os_log_disabled") == 0) return &g_darwin_os_log_disabled;
    if (strcmp(s, "_os_log_impl") == 0) return reinterpret_cast<void*>(darwin_os_log_impl);

    // BSD string / env / time / path-sandboxed file helpers
    if (strcmp(s, "strlcpy") == 0) return reinterpret_cast<void*>(darwin_strlcpy);
    if (strcmp(s, "strlcat") == 0) return reinterpret_cast<void*>(darwin_strlcat);
    if (strcmp(s, "bzero") == 0) return reinterpret_cast<void*>(darwin_bzero);
    if (strcmp(s, "getenv") == 0) return reinterpret_cast<void*>(darwin_getenv);
    if (strcmp(s, "setenv") == 0) return reinterpret_cast<void*>(darwin_setenv);
    if (strcmp(s, "unsetenv") == 0) return reinterpret_cast<void*>(darwin_unsetenv);
    if (strcmp(s, "gettimeofday") == 0) return reinterpret_cast<void*>(darwin_gettimeofday);
    if (strcmp(s, "clock_gettime") == 0) return reinterpret_cast<void*>(darwin_clock_gettime);
    if (strcmp(s, "unlink") == 0) return reinterpret_cast<void*>(darwin_unlink);
    if (strcmp(s, "mkdir") == 0) return reinterpret_cast<void*>(darwin_mkdir);
    if (strcmp(s, "rename") == 0) return reinterpret_cast<void*>(darwin_rename);
    if (strcmp(s, "access") == 0) return reinterpret_cast<void*>(darwin_access);
    if (strcmp(s, "realpath") == 0) return reinterpret_cast<void*>(darwin_realpath);
    if (strcmp(s, "realpath$DARWIN_EXTSN") == 0) return reinterpret_cast<void*>(darwin_realpath);

    return nullptr;
}

} // namespace

extern "C" void* bir_resolve_libc_ext_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;
    if (void* p = resolve_exact(sym)) return p;
    if (sym[0] == '_') return resolve_exact(sym + 1);
    return nullptr;
}
