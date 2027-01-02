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
#include <sys/mman.h>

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

std::recursive_mutex g_diag_mu;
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

static bool cb_addr_readable(uintptr_t addr, size_t len) {
    if (!addr || addr < 0x10000ull) return false;
    uintptr_t end = addr + len;
    if (end < addr) return false;
    uintptr_t p = addr & ~(uintptr_t)4095u;
    while (p < end) {
#if defined(__APPLE__)
        char vec = 0;
#else
        unsigned char vec = 0;
#endif
        if (mincore(reinterpret_cast<void*>(p), 4096u, &vec) != 0) return false;
        p += 4096u;
    }
    return true;
}

static bool cb_read_u64(uintptr_t addr, uint64_t& val) {
    if (!cb_addr_readable(addr, 8u)) return false;
    memcpy(&val, reinterpret_cast<const void*>(addr), 8u);
    return true;
}

void cb_append_stack(CrashBuf* b, unsigned long long sp, unsigned long long fp) {
    if (!sp) return;
    cb_append_str(b, "=== stack backtrace (conservative) ===\n");
    // 1. 帧指针链：fp -> [saved fp, lr]
    unsigned long long cur_fp = fp;
    for (int depth = 0; depth < 96; ++depth) {
        if (!cur_fp || (cur_fp & 7ULL) != 0) break;
        if (cur_fp < sp || cur_fp > sp + (1ULL << 20)) break;
        if (!cb_addr_readable((uintptr_t)cur_fp, 16u)) break;
        const unsigned long long* frame = reinterpret_cast<const unsigned long long*>(cur_fp);
        unsigned long long saved_fp = frame[0];
        unsigned long long lr = frame[1];
        if (!lr) break;
        cb_append_str(b, "  fp#");
        cb_append_u64(b, (unsigned long long)depth);
        cb_append_str(b, " lr=");
        cb_append_symbolic(b, lr, "");
        {
            uint64_t maybe_x20 = 0;
            if (cb_read_u64((uintptr_t)(cur_fp - 0x10u), maybe_x20) &&
                maybe_x20 >= 0x10000ull && maybe_x20 < 0x7f0000000000ull) {
                cb_append_str(b, "    f");
                cb_append_u64(b, (unsigned long long)depth);
                cb_append_str(b, "-x20=");
                cb_append_hex(b, maybe_x20);
                for (int mi = 0; mi < 10; ++mi) {
                    uint64_t mv = 0;
                    if (!cb_read_u64((uintptr_t)maybe_x20 + (uintptr_t)mi * 8u, mv)) break;
                    cb_append_str(b, " ");
                    cb_append_hex(b, mv);
                }
                cb_append_ch(b, '\n');
            }
        }
        if (saved_fp <= cur_fp) break;
        cur_fp = saved_fp;
    }
    // 2. 原始栈扫描：列出落在已登记模块内的返回地址
    const unsigned long long* scan = reinterpret_cast<const unsigned long long*>(sp);
    int shown = 0;
    for (int i = 0; i < 192 && shown < 40; ++i) {
        if (!cb_addr_readable((uintptr_t)(sp + (unsigned long long)i * 8ULL), 8u)) break;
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

extern "C" size_t bir_low_recent_lookup(uintptr_t probe, uintptr_t* out_ra, size_t* out_size);

void crash_handler(int sig, siginfo_t* info, void* uctx) {
    {
        const char* lp0 = g_diag_log_path;
        if (lp0 && lp0[0]) {
            char p0[kMaxLogPath + 16];
            CrashBuf b0{p0, sizeof(p0), 0};
            p0[0] = '\0';
            cb_append_str(&b0, lp0);
            cb_append_str(&b0, ".crash");
            int fd0 = open(p0, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd0 >= 0) {
                raw_write_all(fd0, "CRASHSTART\n", 11);
#if defined(__aarch64__) && !defined(__APPLE__)
                if (uctx) {
                    const ucontext_t* ucm = (const ucontext_t*)uctx;
                    char mini[256];
                    CrashBuf mb{mini, sizeof(mini), 0};
                    mini[0] = '\0';
                    cb_append_str(&mb, "sig=");
                    cb_append_u64(&mb, (unsigned long long)(unsigned)sig);
                    cb_append_str(&mb, " pc=");
                    cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.pc);
                    cb_append_str(&mb, " lr=");
                    cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.regs[30]);
                    cb_append_str(&mb, " sp=");
                    cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.sp);
                    cb_append_str(&mb, " x0=");
                    cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.regs[0]);
                    cb_append_str(&mb, " x1=");
                    cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.regs[1]);
                    if (const DiagModuleEntry* mm = find_best_module((unsigned long long)ucm->uc_mcontext.pc)) {
                        cb_append_str(&mb, " pcmod=");
                        cb_append_str(&mb, mm->name);
                        cb_append_str(&mb, "+0x");
                        cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.pc - (unsigned long long)mm->start);
                    }
                    if (const DiagModuleEntry* mm = find_best_module((unsigned long long)ucm->uc_mcontext.regs[30])) {
                        cb_append_str(&mb, " lrmod=");
                        cb_append_str(&mb, mm->name);
                        cb_append_str(&mb, "+0x");
                        cb_append_hex_plain(&mb, (unsigned long long)ucm->uc_mcontext.regs[30] - (unsigned long long)mm->start);
                    }
                    cb_append_str(&mb, "\n");
                    raw_write_all(fd0, mini, mb.len);
                }
#endif
                close(fd0);
            }
        }
    }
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
        cb_append_str(&w, " x8: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[8]);
        cb_append_str(&w, " x9: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[9]);
        cb_append_str(&w, " x10: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[10]);
        cb_append_str(&w, " x11: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[11]);
        cb_append_str(&w, " x12: "); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext.regs[12]);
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
        if (crash_sp >= 0x10000ull && (crash_sp & 7ull) == 0ull) {
            cb_append_str(&w, "mem_sp:");
            for (int mi = 0; mi < 96; ++mi) {
                uint64_t val = 0;
                if (!cb_read_u64((uintptr_t)crash_sp + (uintptr_t)mi * 8u, val)) break;
                cb_append_str(&w, " ");
                cb_append_hex(&w, val);
            }
            cb_append_ch(&w, '\n');
        }
        {
            const uintptr_t probe = (uintptr_t)uc->uc_mcontext.regs[0];
            if (probe >= 0x10000ull && probe < 0x7f0000000000ull &&
                (probe >> 32) == 0x2ull) {
                cb_append_str(&w, "mem_x0:");
                const uintptr_t base = probe - 0x20u;
                for (int mi = 0; mi < 20; ++mi) {
                    uint64_t val = 0;
                    if (!cb_read_u64(base + (uintptr_t)mi * 8u, val)) break;
                    cb_append_str(&w, " ");
                    cb_append_hex(&w, val);
                }
                cb_append_ch(&w, '\n');
                {
                    uint64_t metap = 0;
                    if (cb_read_u64(probe - 0x18u, metap) && metap >= 0x10000ull &&
                        cb_addr_readable(metap + 0x30u, 0x20u)) {
                        uint64_t mk = 0, mdesc = 0, marg = 0, mvwt = 0;
                        cb_read_u64(metap, mk);
                        cb_read_u64(metap + 0x8u, mdesc);
                        cb_read_u64(metap + 0x10u, marg);
                        cb_read_u64(metap - 8u, mvwt);
                        uint64_t vsz = 0, vstr = 0, vfl = 0;
                        if (mvwt >= 0x10000ull && cb_addr_readable(mvwt + 0x40u, 0x18u)) {
                            cb_read_u64(mvwt + 0x40u, vsz);
                            cb_read_u64(mvwt + 0x48u, vstr);
                            cb_read_u64(mvwt + 0x50u, vfl);
                        }
                        cb_append_str(&w, "obj_meta: p=");
                        cb_append_hex(&w, metap);
                        cb_append_str(&w, " kind="); cb_append_hex(&w, mk);
                        cb_append_str(&w, " desc="); cb_append_hex(&w, mdesc);
                        cb_append_str(&w, " arg0="); cb_append_hex(&w, marg);
                        cb_append_str(&w, " vwt="); cb_append_hex(&w, mvwt);
                        cb_append_str(&w, " size="); cb_append_hex(&w, vsz);
                        cb_append_str(&w, " stride="); cb_append_hex(&w, vstr);
                        cb_append_str(&w, " flags="); cb_append_hex(&w, vfl);
                        cb_append_ch(&w, '\n');
                        if (mdesc >= 0x10000ull && cb_addr_readable(mdesc + 0x30u, 0x20u)) {
                            uint64_t dflags = 0; cb_read_u64(mdesc, dflags);
                            cb_append_str(&w, "obj_meta_desc_flags="); cb_append_hex(&w, dflags); cb_append_ch(&w, '\n');
                        }
                    }
                }
                uintptr_t ra = 0; size_t asz = 0;
                if (bir_low_recent_lookup(probe, &ra, &asz)) {
                    cb_append_str(&w, "low_recent: size=");
                    cb_append_u64(&w, (unsigned long long)asz);
                    cb_append_str(&w, " ra=");
                    cb_append_hex(&w, (unsigned long long)ra);
                    cb_append_ch(&w, '\n');
                }
            }
        }
        {
            const uintptr_t x9v = (uintptr_t)uc->uc_mcontext.regs[9];
            if (x9v >= 0x10000ull && x9v < 0x7f0000000000ull) {
                cb_append_str(&w, "x9="); cb_append_hex(&w, x9v);
                uintptr_t ra9 = 0; size_t sz9 = 0;
                if (bir_low_recent_lookup(x9v, &ra9, &sz9)) {
                    cb_append_str(&w, " low_size="); cb_append_u64(&w, (unsigned long long)sz9);
                    cb_append_str(&w, " low_ra="); cb_append_hex(&w, (unsigned long long)ra9);
                }
                cb_append_str(&w, " mem:");
                if (cb_addr_readable(x9v, 64u)) {
                    for (int mi = 0; mi < 8; ++mi) {
                        uint64_t v = 0;
                        if (!cb_read_u64(x9v + (uintptr_t)mi * 8u, v)) break;
                        cb_append_str(&w, " "); cb_append_hex(&w, v);
                    }
                }
                cb_append_ch(&w, '\n');
            }
        }
        {
            const uintptr_t x22v = (uintptr_t)uc->uc_mcontext.regs[22];
            if (x22v >= 0x10000ull && cb_addr_readable(x22v + 0x20u, 8u)) {
                uint64_t tmp = 0;
                if (cb_read_u64(x22v + 0x20u, tmp)) {
                    cb_append_str(&w, "x22_p20:");
                    cb_append_hex(&w, tmp);
                    cb_append_ch(&w, '\n');
                }
                if (cb_addr_readable(x22v + 0xb0u, 0x50u)) {
                    cb_append_str(&w, "x22_plus_b0:");
                    for (int mi = 0; mi < 10; ++mi) {
                        uint64_t val = 0;
                        if (!cb_read_u64(x22v + 0xb0u + (uintptr_t)mi * 8u, val)) break;
                        cb_append_str(&w, " ");
                        cb_append_hex(&w, val);
                    }
                    cb_append_ch(&w, '\n');
                }
            }
        }
        {
                const uintptr_t x20v = (uintptr_t)uc->uc_mcontext.regs[20];
                if (x20v >= 0x10000ull && x20v < 0x7f0000000000ull &&
                    (x20v >> 32) != 0x2ull) {
                    uintptr_t ra2 = 0; size_t asz2 = 0;
                    if (bir_low_recent_lookup(x20v, &ra2, &asz2)) {
                        cb_append_str(&w, "low_x20: size=");
                        cb_append_u64(&w, (unsigned long long)asz2);
                        cb_append_str(&w, " ra=");
                        cb_append_hex(&w, (unsigned long long)ra2);
                        cb_append_ch(&w, '\n');
                        cb_append_str(&w, "mem_x20:");
                        for (int mi = 0; mi < 12; ++mi) {
                            uint64_t val = 0;
                            if (!cb_read_u64(x20v + (uintptr_t)mi * 8u, val)) break;
                            cb_append_str(&w, " ");
                            cb_append_hex(&w, val);
                        }
                        cb_append_ch(&w, '\n');
                    }
                }
                {
                    const uintptr_t x13v = (uintptr_t)uc->uc_mcontext.regs[13];
                    if (x13v >= 0x10000ull && (x13v & 7ull) == 0ull) {
                        cb_append_str(&w, "mem_x13:");
                        for (int mi = 0; mi < 12; ++mi) {
                            uint64_t val = 0;
                            if (!cb_read_u64(x13v + (uintptr_t)mi * 8u, val)) break;
                            cb_append_str(&w, " ");
                            cb_append_hex(&w, val);
                        }
                        cb_append_ch(&w, '\n');
                    }
                    uint64_t s10 = 0;
                    if (cb_read_u64((uintptr_t)crash_sp + 0x10u, s10)) {
                        cb_append_str(&w, "sp10:"); cb_append_hex(&w, s10);
                        if (s10 >= 0x10000ull && (s10 & 7ull) == 0ull) {
                            cb_append_str(&w, " mem_s10:");
                            for (int mi = 0; mi < 8; ++mi) {
                                uint64_t val = 0;
                                if (!cb_read_u64((uintptr_t)s10 + (uintptr_t)mi * 8u, val)) break;
                                cb_append_str(&w, " "); cb_append_hex(&w, val);
                            }
                        }
                        cb_append_ch(&w, '\n');
                    }
                }
                {
                    const uintptr_t x21v = (uintptr_t)uc->uc_mcontext.regs[21];
                    if (x21v >= 0x10000ull && (x21v & 7ull) == 0ull) {
                        cb_append_str(&w, "mem_x21m16:");
                        for (int mi = -2; mi < 2; ++mi) {
                            uint64_t val = 0;
                            if (!cb_read_u64(x21v + (uintptr_t)(intptr_t)mi * 8u, val)) break;
                            cb_append_str(&w, " ");
                            cb_append_hex(&w, val);
                        }
                        cb_append_ch(&w, '\n');
                        cb_append_str(&w, "mem_x21:");
                        for (int mi = 0; mi < 40; ++mi) {
                            uint64_t val = 0;
                            if (!cb_read_u64(x21v + (uintptr_t)mi * 8u, val)) break;
                            cb_append_str(&w, " ");
                            cb_append_hex(&w, val);
                        }
                        cb_append_ch(&w, '\n');
                    }
                }
                if (x20v >= 0x10000ull && x20v < 0x7f0000000000ull &&
                    (x20v & 7ull) == 0ull) {
                    cb_append_str(&w, "mem_x20_any:");
                    for (int mi = 0; mi < 12; ++mi) {
                        uint64_t val = 0;
                        if (!cb_read_u64(x20v + (uintptr_t)mi * 8u, val)) break;
                        cb_append_str(&w, " ");
                        cb_append_hex(&w, val);
                    }
                    cb_append_ch(&w, '\n');
                }
                if (x20v >= 0x10000ull && x20v < 0x7f0000000000ull &&
                    (x20v >> 32) == 0x2ull) {
                    uintptr_t ra2 = 0; size_t asz2 = 0;
                    cb_append_str(&w, "mem_x20:");
                    for (int mi = 0; mi < 12; ++mi) {
                        uint64_t val = 0;
                        if (!cb_read_u64(x20v + (uintptr_t)mi * 8u, val)) break;
                        cb_append_str(&w, " ");
                        cb_append_hex(&w, val);
                    }
                    cb_append_ch(&w, '\n');
                    if (bir_low_recent_lookup(x20v, &ra2, &asz2)) {
                        cb_append_str(&w, "low_x20: size=");
                        cb_append_u64(&w, (unsigned long long)asz2);
                        cb_append_str(&w, " ra=");
                        cb_append_hex(&w, (unsigned long long)ra2);
                        cb_append_ch(&w, '\n');
                    }
                }
        }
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
#elif defined(__x86_64__) && defined(__APPLE__)
    if (uctx) {
        const ucontext_t* uc = (const ucontext_t*)uctx;
        crash_sp = (unsigned long long)uc->uc_mcontext->__ss.__rsp;
        crash_fp = (unsigned long long)uc->uc_mcontext->__ss.__rbp;
        const unsigned long long crash_pc = (unsigned long long)uc->uc_mcontext->__ss.__rip;
        cb_append_kv_hex(&w, "fault_address", info ? (unsigned long long)(uintptr_t)info->si_addr : 0ULL);
        cb_append_kv_hex(&w, "pc", crash_pc);
        cb_append_kv_hex(&w, "sp", (unsigned long long)uc->uc_mcontext->__ss.__rsp);
        cb_append_kv_hex(&w, "fp(rbp)", (unsigned long long)uc->uc_mcontext->__ss.__rbp);
        cb_append_str(&w, "registers: rax="); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__rax);
        cb_append_str(&w, " rbx="); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__rbx);
        cb_append_str(&w, " rdi="); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__rdi);
        cb_append_str(&w, " rsi="); cb_append_hex(&w, (unsigned long long)uc->uc_mcontext->__ss.__rsi);
        cb_append_ch(&w, '\n');
        cb_append_module(&w, "pc_module", crash_pc);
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
    std::lock_guard<std::recursive_mutex> lk(g_diag_mu);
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

    std::lock_guard<std::recursive_mutex> lk(g_diag_mu);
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
    std::lock_guard<std::recursive_mutex> lk(g_diag_mu);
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
    std::lock_guard<std::recursive_mutex> lk(g_diag_mu);
    if (g_diag_file) fflush(g_diag_file);
}

void bir_diag_register_module(const void* start, size_t size, const char* name) {
    if (!start || size == 0) return;
    const uintptr_t st = (uintptr_t)start;
    uintptr_t en = st + size;
    if (en < st) en = UINTPTR_MAX;
    std::lock_guard<std::recursive_mutex> lk(g_diag_mu);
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

void bir_diag_install_thread_altstack(void) {
    stack_t ss{};
    ss.ss_sp = g_crash_alt_stack;
    ss.ss_size = sizeof(g_crash_alt_stack);
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);
}

void bir_diag_install_crash_handlers(void) {
    bir_diag_install_thread_altstack();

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
