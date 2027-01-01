// Berry IPA Runtime 原生诊断日志与崩溃捕获子系统（纯 C++20，无异常/无 RTTI，macOS / Linux / Android 均可编译）
#if (defined(__linux__) || defined(__ANDROID__)) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 600
#endif

#include "bir/diag.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ucontext.h>

#include <atomic>
#include <mutex>
#include <string>

namespace {

constexpr size_t kMaxLogPath = 1024;
constexpr size_t kMaxMemTail = 128 * 1024;   // 内存环形尾部上限
constexpr size_t kKeepMemTail = 64 * 1024;   // 超限后保留的最后字节数
constexpr size_t kCrashLogTailBytes = 8192;  // 崩溃报告附带日志尾部字节数
constexpr size_t kCrashAltStackBytes = 64 * 1024;
constexpr size_t kCrashReportCap = 16384;
constexpr size_t kMaxModules = 64;
constexpr size_t kMaxModuleName = 192;

std::mutex g_diag_mu;
FILE* g_diag_file = nullptr;
std::string g_diag_mem_tail;
char g_diag_log_path[kMaxLogPath] = {0};
char g_crash_alt_stack[kCrashAltStackBytes];

struct DiagModuleEntry {
    uintptr_t start;
    uintptr_t end;
    char name[kMaxModuleName];
};
DiagModuleEntry g_modules[kMaxModules];
std::atomic<int> g_module_count{0};

const char* level_name(int level) {
    switch (level) {
        case BIR_DIAG_DEBUG: return "DEBUG";
        case BIR_DIAG_INFO:  return "INFO";
        case BIR_DIAG_WARN:  return "WARN";
        case BIR_DIAG_ERROR: return "ERROR";
        case BIR_DIAG_CRASH: return "CRASH";
        default:             return "INFO";
    }
}

// "[YYYY-MM-DD HH:MM:SS.mmm]" 不带方括号的本地时间戳（localtime_r 失败时回落 gmtime_r）
void format_timestamp(char* out, size_t cap) {
    struct timespec ts{};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        ts.tv_sec = time(nullptr);
        ts.tv_nsec = 0;
    }
    struct tm tmv{};
    struct tm* tmp = localtime_r(&ts.tv_sec, &tmv);
    if (!tmp) tmp = gmtime_r(&ts.tv_sec, &tmv);
    if (!tmp) {
        snprintf(out, cap, "1970-01-01 00:00:00.000");
        return;
    }
    int ms = (int)(ts.tv_nsec / 1000000L);
    if (ms < 0) ms = 0;
    if (ms > 999) ms = 999;
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tmp->tm_year + 1900, tmp->tm_mon + 1, tmp->tm_mday,
             tmp->tm_hour, tmp->tm_min, tmp->tm_sec, ms);
}

// ============================================================================
// 异步信号安全的手工拼接写入器（崩溃处理器专用：无 std::string、无 printf/stdio）
// ============================================================================

struct CrashBuf {
    char* data;
    size_t cap;  // 含结尾 NUL 的容量
    size_t len;
};

void cb_append_ch(CrashBuf* b, char c) {
    if (b->len + 1 < b->cap) {
        b->data[b->len++] = c;
        b->data[b->len] = '\0';
    }
}

void cb_append_str(CrashBuf* b, const char* s) {
    if (!s) s = "(null)";
    while (*s) {
        cb_append_ch(b, *s);
        ++s;
    }
}

void cb_append_u64(CrashBuf* b, unsigned long long v) {
    if (v == 0) {
        cb_append_ch(b, '0');
        return;
    }
    char tmp[24];
    size_t n = 0;
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (int)(v % 10ULL));
        v /= 10ULL;
    }
    while (n > 0) cb_append_ch(b, tmp[--n]);
}

void cb_append_hex(CrashBuf* b, unsigned long long v) {
    cb_append_str(b, "0x");
    if (v == 0) {
        cb_append_ch(b, '0');
        return;
    }
    char tmp[16];
    size_t n = 0;
    while (v > 0 && n < sizeof(tmp)) {
        unsigned d = (unsigned)(v & 0xFULL);
        tmp[n++] = (char)(d < 10u ? ('0' + d) : ('a' + (d - 10u)));
        v >>= 4;
    }
    while (n > 0) cb_append_ch(b, tmp[--n]);
}

void cb_append_hex_plain(CrashBuf* b, unsigned long long v) {
    if (v == 0) {
        cb_append_ch(b, '0');
        return;
    }
    char tmp[16];
    size_t n = 0;
    while (v > 0 && n < sizeof(tmp)) {
        unsigned d = (unsigned)(v & 0xFULL);
        tmp[n++] = (char)(d < 10u ? ('0' + d) : ('a' + (d - 10u)));
        v >>= 4;
    }
    while (n > 0) cb_append_ch(b, tmp[--n]);
}

void cb_append_kv_hex(CrashBuf* b, const char* key, unsigned long long v) {
    cb_append_str(b, key);
    cb_append_str(b, ": ");
    cb_append_hex(b, v);
    cb_append_ch(b, '\n');
}

const DiagModuleEntry* find_best_module(unsigned long long addr) {
    const DiagModuleEntry* best = nullptr;
    uintptr_t best_len = UINTPTR_MAX;
    const int cnt = g_module_count.load(std::memory_order_acquire);
    for (int i = 0; i < cnt && i < (int)kMaxModules; ++i) {
        const DiagModuleEntry& m = g_modules[i];
        if (m.end > m.start && addr >= (unsigned long long)m.start &&
            addr < (unsigned long long)m.end) {
            const uintptr_t len = m.end - m.start;
            if (!best || len < best_len) {
                best = &m;
                best_len = len;
            }
        }
    }
    return best;
}

void cb_append_module(CrashBuf* b, const char* key, unsigned long long addr) {
    cb_append_str(b, key);
    cb_append_str(b, ": ");
    if (const DiagModuleEntry* m = find_best_module(addr)) {
        cb_append_str(b, m->name);
        cb_append_str(b, "+0x");
        cb_append_hex_plain(b, addr - (unsigned long long)m->start);
        cb_append_ch(b, '\n');
        return;
    }
    cb_append_str(b, "<unmapped>\n");
}

void cb_append_symbolic(CrashBuf* b, unsigned long long addr, const char* lead) {
    cb_append_str(b, lead);
    cb_append_str(b, "0x");
    cb_append_hex_plain(b, addr);
    if (const DiagModuleEntry* m = find_best_module(addr)) {
        cb_append_str(b, " ");
        cb_append_str(b, m->name);
        cb_append_str(b, "+0x");
        cb_append_hex_plain(b, addr - (unsigned long long)m->start);
    }
    cb_append_ch(b, '\n');
}

void cb_append_stack(CrashBuf* b, unsigned long long sp, unsigned long long fp) {
    if (!sp) return;
    cb_append_str(b, "=== stack backtrace (conservative) ===\n");
    // 1. 帧指针链：fp -> [saved fp, lr]
    unsigned long long cur_fp = fp;
    for (int depth = 0; depth < 24; ++depth) {
        if (!cur_fp || (cur_fp & 7ULL) != 0) break;
        if (cur_fp < sp || cur_fp > sp + (1ULL << 20)) break;
        const unsigned long long* frame = reinterpret_cast<const unsigned long long*>(cur_fp);
        unsigned long long saved_fp = frame[0];
        unsigned long long lr = frame[1];
        if (!lr) break;
        cb_append_str(b, "  fp#");
        cb_append_u64(b, (unsigned long long)depth);
        cb_append_str(b, " lr=");
        cb_append_symbolic(b, lr, "");
        if (saved_fp <= cur_fp) break;
        cur_fp = saved_fp;
    }
    // 2. 原始栈扫描：列出落在已登记模块内的返回地址
    const unsigned long long* scan = reinterpret_cast<const unsigned long long*>(sp);
    int shown = 0;
    for (int i = 0; i < 192 && shown < 40; ++i) {
        unsigned long long v = scan[i];
        const int cnt = g_module_count.load(std::memory_order_acquire);
        for (int mi = 0; mi < cnt && mi < (int)kMaxModules; ++mi) {
            const DiagModuleEntry& m = g_modules[mi];
            if (m.end > m.start && v >= (unsigned long long)m.start && v < (unsigned long long)m.end) {
                cb_append_str(b, "  sp+0x");
                cb_append_hex_plain(b, (unsigned long long)i * 8ULL);
                cb_append_str(b, " -> ");
                cb_append_symbolic(b, v, "");
                shown++;
                break;
            }
        }
    }
}

const char* signal_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS:  return "SIGBUS";
        case SIGILL:  return "SIGILL";
        case SIGFPE:  return "SIGFPE";
        case SIGABRT: return "SIGABRT";
        case SIGTRAP: return "SIGTRAP";
        default:      return "SIGUNKNOWN";
    }
}

void raw_write_all(int fd, const char* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t wn = write(fd, p + off, n - off);
        if (wn < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (wn == 0) break;
        off += (size_t)wn;
    }
}

void crash_handler(int sig, siginfo_t* info, void* uctx) {
    char report[kCrashReportCap];
    CrashBuf w{report, sizeof(report), 0};
    report[0] = '\0';

    cb_append_str(&w, "=== Berry IPA Runtime Native Crash ===\n");
    cb_append_str(&w, "timestamp: ");
    cb_append_u64(&w, (unsigned long long)time(nullptr));
    cb_append_ch(&w, '\n');
    cb_append_str(&w, "signal: ");
    cb_append_u64(&w, (unsigned long long)(unsigned)sig);
    cb_append_str(&w, " (");
    cb_append_str(&w, signal_name(sig));
    cb_append_str(&w, ")\n");
    cb_append_str(&w, "si_code: ");
    cb_append_u64(&w, info ? (unsigned long long)(long long)info->si_code : 0ULL);
    cb_append_ch(&w, '\n');
    cb_append_kv_hex(&w, "si_addr", info ? (unsigned long long)(uintptr_t)info->si_addr : 0ULL);

    unsigned long long crash_sp = 0, crash_fp = 0;
#if defined(__aarch64__) && !defined(__APPLE__)
    if (uctx) {
        const ucontext_t* uc = (const ucontext_t*)uctx;
        crash_sp = (unsigned long long)uc->uc_mcontext.sp;
        crash_fp = (unsigned long long)uc->uc_mcontext.regs[29];
        const unsigned long long crash_pc = (unsigned long long)uc->uc_mcontext.pc;
        const unsigned long long crash_lr = (unsigned long long)uc->uc_mcontext.regs[30];
        cb_append_kv_hex(&w, "fault_address", (unsigned long long)(uintptr_t)uc->uc_mcontext.fault_address);
        cb_append_kv_hex(&w, "pc", crash_pc);
        cb_append_kv_hex(&w, "sp", (unsigned long long)uc->uc_mcontext.sp);
        cb_append_kv_hex(&w, "fp(x29)", (unsigned long long)uc->uc_mcontext.regs[29]);
        cb_append_kv_hex(&w, "lr(x30)", crash_lr);
        cb_append_str(&w, "x0: ");  cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[0]);
        cb_append_str(&w, " x1: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[1]);
        cb_append_str(&w, " x2: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[2]);
        cb_append_str(&w, " x3: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[3]);
        cb_append_str(&w, " x4: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[4]);
        cb_append_str(&w, " x5: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[5]);
        cb_append_str(&w, " x6: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[6]);
        cb_append_str(&w, " x7: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[7]);
        cb_append_ch(&w, '\n');
        cb_append_str(&w, "callee-saved:");
        for (int ri = 19; ri <= 28; ++ri) {
            cb_append_str(&w, " x");
            cb_append_u64(&w, (unsigned long long)ri);
            cb_append_str(&w, ": ");
            cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[ri]);
        }
        cb_append_ch(&w, '\n');
        cb_append_module(&w, "pc_module", crash_pc);
        cb_append_module(&w, "lr_module", crash_lr);
    } else {
        cb_append_str(&w, "registers unavailable (no ucontext)\n");
    }
#elif defined(__aarch64__) && defined(__APPLE__)
    if (uctx) {
        const ucontext_t* uc = (const ucontext_t*)uctx;
        crash_sp = (unsigned long long)uc->uc_mcontext->__ss.__sp;
        crash_fp = (unsigned long long)uc->uc_mcontext->__ss.__fp;
        const unsigned long long crash_pc = (unsigned long long)uc->uc_mcontext->__ss.__pc;
        const unsigned long long crash_lr = (unsigned long long)uc->uc_mcontext->__ss.__lr;
        cb_append_kv_hex(&w, "fault_address", info ? (unsigned long long)(uintptr_t)info->si_addr : 0ULL);
        cb_append_kv_hex(&w, "pc", crash_pc);
        cb_append_kv_hex(&w, "sp", (unsigned long long)uc->uc_mcontext->__ss.__sp);
        cb_append_kv_hex(&w, "fp(x29)", (unsigned long long)uc->uc_mcontext->__ss.__fp);
        cb_append_kv_hex(&w, "lr(x30)", crash_lr);
        cb_append_str(&w, "x0: ");  cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[0]);
        cb_append_str(&w, " x1: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[1]);
        cb_append_str(&w, " x2: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[2]);
        cb_append_str(&w, " x3: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[3]);
        cb_append_str(&w, " x4: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[4]);
        cb_append_str(&w, " x5: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[5]);
        cb_append_str(&w, " x6: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[6]);
        cb_append_str(&w, " x7: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[7]);
        cb_append_ch(&w, '\n');
        cb_append_str(&w, "callee-saved:");
        for (int ri = 19; ri <= 28; ++ri) {
            cb_append_str(&w, " x");
            cb_append_u64(&w, (unsigned long long)ri);
            cb_append_str(&w, ": ");
            cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__x[ri]);
        }
        cb_append_ch(&w, '\n');
        cb_append_module(&w, "pc_module", crash_pc);
        cb_append_module(&w, "lr_module", crash_lr);
    } else {
        cb_append_str(&w, "registers unavailable (no ucontext)\n");
    }
#elif defined(__x86_64__) && defined(__linux__)
    if (uctx) {
        const ucontext_t* uc = (const ucontext_t*)uctx;
        crash_sp = (unsigned long long)uc->uc_mcontext.gregs[REG_RSP];
        crash_fp = (unsigned long long)uc->uc_mcontext.gregs[REG_RBP];
        const unsigned long long crash_pc = (unsigned long long)uc->uc_mcontext.gregs[REG_RIP];
        cb_append_kv_hex(&w, "pc", crash_pc);
        cb_append_kv_hex(&w, "sp", (unsigned long long)uc->uc_mcontext.gregs[REG_RSP]);
        cb_append_kv_hex(&w, "fp(rbp)", (unsigned long long)uc->uc_mcontext.gregs[REG_RBP]);
        cb_append_module(&w, "pc_module", crash_pc);
    } else {
        cb_append_str(&w, "registers unavailable (no ucontext)\n");
    }
#else
    (void)uctx;
    cb_append_str(&w, "registers unavailable on this platform\n");
#endif
    if (crash_sp) cb_append_stack(&w, crash_sp, crash_fp);

    const char* lp = g_diag_log_path;
    if (lp && lp[0] != '\0') {
        char crash_path[kMaxLogPath + 16];
        CrashBuf pb{crash_path, sizeof(crash_path), 0};
        crash_path[0] = '\0';
        cb_append_str(&pb, lp);
        cb_append_str(&pb, ".crash");
        int fd = open(crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            raw_write_all(fd, report, w.len);
            static const char kTailHeader[] = "\n=== last session log tail ===\n";
            raw_write_all(fd, kTailHeader, sizeof(kTailHeader) - 1);
            int lfd = open(lp, O_RDONLY);
            if (lfd >= 0) {
                off_t end = lseek(lfd, 0, SEEK_END);
                if (end > 0) {
                    off_t start = (end > (off_t)kCrashLogTailBytes) ? (end - (off_t)kCrashLogTailBytes) : 0;
                    if (lseek(lfd, start, SEEK_SET) != (off_t)-1) {
                        char rbuf[kCrashLogTailBytes];
                        for (;;) {
                            ssize_t got = read(lfd, rbuf, sizeof(rbuf));
                            if (got < 0) {
                                if (errno == EINTR) continue;
                                break;
                            }
                            if (got == 0) break;
                            raw_write_all(fd, rbuf, (size_t)got);
                        }
                    }
                }
                close(lfd);
            }
            close(fd);
        } else {
            raw_write_all(2, report, w.len);
        }
    } else {
        // 无日志路径：仅向 stderr(fd 2) 写最小崩溃报告
        raw_write_all(2, report, w.len);
    }
    _exit(128 + sig);
}

} // namespace

extern "C" {

void bir_diag_init(const char* log_path) {
    std::lock_guard<std::mutex> lk(g_diag_mu);
    if (g_diag_file) {
        fflush(g_diag_file);
        fclose(g_diag_file);
        g_diag_file = nullptr;
    }
    g_diag_mem_tail.clear();
    g_module_count.store(0, std::memory_order_release);

    const char* p = log_path ? log_path : "";
    size_t n = strlen(p);
    if (n >= sizeof(g_diag_log_path)) n = sizeof(g_diag_log_path) - 1;
    if (n > 0) memcpy(g_diag_log_path, p, n);
    g_diag_log_path[n] = '\0';

    if (n > 0) {
        g_diag_file = fopen(g_diag_log_path, "w");
        if (g_diag_file) {
            char ts[40];
            format_timestamp(ts, sizeof(ts));
            fprintf(g_diag_file, "[diag] log started %s\n", ts);
            fflush(g_diag_file);
        }
    }
}

void bir_diag_log(int level, const char* tag, const char* fmt, ...) {
    if (level < BIR_DIAG_DEBUG) level = BIR_DIAG_DEBUG;
    if (level > BIR_DIAG_CRASH) level = BIR_DIAG_CRASH;

    char msg[2048];
    msg[0] = '\0';
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        if (n < 0) msg[0] = '\0';
    }
    size_t mlen = strlen(msg);
    while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r')) {
        msg[--mlen] = '\0';
    }

    char clean_tag[96];
    size_t tlen = 0;
    if (tag) {
        for (const char* t = tag; *t && tlen + 1 < sizeof(clean_tag); ++t) {
            char c = *t;
            if (c == '\n' || c == '\r' || c == '[' || c == ']') c = ' ';
            clean_tag[tlen++] = c;
        }
    }
    if (tlen == 0) {
        memcpy(clean_tag, "diag", 5);
        tlen = 4;
    }
    clean_tag[tlen] = '\0';

    char ts[40];
    format_timestamp(ts, sizeof(ts));

    char line[2304];
    int ln = snprintf(line, sizeof(line), "[%s][%s][%s] %s\n", ts, level_name(level), clean_tag, msg);
    if (ln < 0) return;
    if ((size_t)ln >= sizeof(line)) ln = (int)(sizeof(line) - 1);

    std::lock_guard<std::mutex> lk(g_diag_mu);
    g_diag_mem_tail.append(line, (size_t)ln);
    if (g_diag_mem_tail.size() > kMaxMemTail) {
        size_t cut = g_diag_mem_tail.size() - kKeepMemTail;
        g_diag_mem_tail.erase(0, cut);
        // 裁剪后确保起点落在 UTF-8 字符边界
        while (!g_diag_mem_tail.empty() &&
               ((unsigned char)g_diag_mem_tail[0] & 0xC0u) == 0x80u) {
            g_diag_mem_tail.erase(0, 1);
        }
    }
    if (g_diag_file) {
        fwrite(line, 1, (size_t)ln, g_diag_file);
        fflush(g_diag_file);
    }
}

void bir_diag_set_context(const char* key, const char* value) {
    bir_diag_log(BIR_DIAG_INFO, "context", "%s=%s",
                 key ? key : "(null)", value ? value : "(null)");
}

size_t bir_diag_tail(char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    std::lock_guard<std::mutex> lk(g_diag_mu);
    size_t n = g_diag_mem_tail.size();
    if (n > cap - 1) n = cap - 1;
    const char* src = g_diag_mem_tail.data() + (g_diag_mem_tail.size() - n);
    size_t skip = 0;
    while (skip < n && ((unsigned char)src[skip] & 0xC0u) == 0x80u) ++skip;
    src += skip;
    n -= skip;
    if (n > 0) memcpy(out, src, n);
    out[n] = '\0';
    return n;
}

const char* bir_diag_log_path(void) {
    return g_diag_log_path;
}

void bir_diag_session_end(int exit_code) {
    bir_diag_log(BIR_DIAG_INFO, "session", "end exit_code=%d", exit_code);
    std::lock_guard<std::mutex> lk(g_diag_mu);
    if (g_diag_file) fflush(g_diag_file);
}

void bir_diag_register_module(const void* start, size_t size, const char* name) {
    if (!start || size == 0) return;
    const uintptr_t st = (uintptr_t)start;
    uintptr_t en = st + size;
    if (en < st) en = UINTPTR_MAX;
    std::lock_guard<std::mutex> lk(g_diag_mu);
    int cnt = g_module_count.load(std::memory_order_relaxed);
    int slot = -1;
    for (int i = 0; i < cnt && i < (int)kMaxModules; ++i) {
        if (g_modules[i].start == st) { slot = i; break; }
    }
    bool is_new = false;
    if (slot < 0) {
        if (cnt < (int)kMaxModules) {
            slot = cnt;
            is_new = true;
        } else {
            slot = (int)kMaxModules - 1;
        }
    }
    DiagModuleEntry& m = g_modules[slot];
    // 先写名称与结束地址，最后写 start 并发布 count，避免崩溃处理器读到半成品条目
    m.end = 0;
    size_t n = 0;
    if (name) {
        while (name[n] && n + 1 < kMaxModuleName) {
            char c = name[n];
            if (c == '\n' || c == '\r') c = ' ';
            m.name[n] = c;
            ++n;
        }
    }
    if (n == 0) {
        const char* def = "(module)";
        size_t dn = strlen(def);
        memcpy(m.name, def, dn);
        n = dn;
    }
    m.name[n] = '\0';
    m.start = st;
    m.end = en;
    if (is_new) g_module_count.store(cnt + 1, std::memory_order_release);
}

int bir_diag_is_module_address(const void* addr) {
    if (!addr) return 0;
    const uintptr_t a = (uintptr_t)addr;
    const int cnt = g_module_count.load(std::memory_order_acquire);
    for (int i = 0; i < cnt && i < (int)kMaxModules; ++i) {
        const DiagModuleEntry& m = g_modules[i];
        if (m.end > m.start && a >= m.start && a < m.end) return 1;
    }
    return 0;
}

void bir_diag_install_crash_handlers(void) {
    stack_t ss{};
    ss.ss_sp = g_crash_alt_stack;
    ss.ss_size = sizeof(g_crash_alt_stack);
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;

    const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); ++i) {
        sigaction(sigs[i], &sa, nullptr);
    }
}

} // extern "C"
