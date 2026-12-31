// Darwin XNU ARM64 svc #0x80 Carry-Flag ABI 桥接、Mach-O __text 指令扫描与 Linux aarch64 SIGSYS 实时捕获
#include "bir/darwin.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <vector>

#if defined(__linux__) && defined(__aarch64__)
#include <signal.h>
#include <ucontext.h>
#endif

namespace bir {

#ifndef BIR_DARWIN_ARM64_REGS_DEFINED
#define BIR_DARWIN_ARM64_REGS_DEFINED
struct DarwinArm64Regs {
    uint64_t x[8];
    int32_t x16;
    uint64_t pstate;
};
#endif

namespace {

// ARM64 PSTATE.C (Carry) 标志位位于第 29 位（NZCV: N=31, Z=30, C=29, V=28）
constexpr uint64_t kArm64PstateCarryBit = 1ull << 29;

// ARM64 小端指令编码：svc #0x80 = 0xD4001001
// 1101 0100 000 [imm16=0x0080] 00001
constexpr uint32_t kArm64Svc80Insn = 0xD4001001u;

} // namespace

void dispatch_darwin_svc80_regs(DarwinArm64Regs& regs) {
    const int64_t ret = dispatch_darwin_syscall(regs.x16, regs.x);
    if (regs.x16 >= 0) {
        // Darwin XNU ARM64 BSD 系统调用返回 ABI：
        // - 失败 (ret < 0)：x0 返回正值 Darwin errno，置位 PSTATE.C (bit 29)
        // - 成功 (ret >= 0)：x0 返回结果值，清零 PSTATE.C (bit 29)
        if (ret < 0) {
            regs.x[0] = 0ull - static_cast<uint64_t>(ret);
            regs.pstate |= kArm64PstateCarryBit;
        } else {
            regs.x[0] = static_cast<uint64_t>(ret);
            regs.pstate &= ~kArm64PstateCarryBit;
        }
    } else {
        // Darwin XNU ARM64 Mach Trap 返回 ABI (x16 < 0)：
        // 直接将 kern_return_t / mach_port_t 写入 x0，不修改 PSTATE.C
        regs.x[0] = static_cast<uint64_t>(ret);
    }
}

size_t scan_macho_text_for_svc80(const uint8_t* text_bytes,
                                 size_t len,
                                 std::vector<size_t>& out_offsets) {
    out_offsets.clear();
    if (!text_bytes || len < 4) {
        return 0;
    }

    const size_t aligned_end = len & ~static_cast<size_t>(3);
    for (size_t off = 0; off < aligned_end; off += 4) {
        const uint32_t insn =
            static_cast<uint32_t>(text_bytes[off]) |
            (static_cast<uint32_t>(text_bytes[off + 1]) << 8) |
            (static_cast<uint32_t>(text_bytes[off + 2]) << 16) |
            (static_cast<uint32_t>(text_bytes[off + 3]) << 24);
        if (insn == kArm64Svc80Insn) {
            out_offsets.push_back(off);
        }
    }
    return out_offsets.size();
}

#if defined(__linux__) && defined(__aarch64__)
namespace {

void darwin_sigsys_handler(int signo, siginfo_t* info, void* uctx) {
    (void)signo;
    (void)info;
    if (!uctx) {
        return;
    }

    auto* uc = reinterpret_cast<ucontext_t*>(uctx);
    DarwinArm64Regs regs{};
    for (size_t i = 0; i < 6; ++i) {
        regs.x[i] = static_cast<uint64_t>(uc->uc_mcontext.regs[i]);
    }
    regs.x[6] = static_cast<uint64_t>(uc->uc_mcontext.regs[6]);
    regs.x[7] = static_cast<uint64_t>(uc->uc_mcontext.regs[7]);
    regs.x16 = static_cast<int32_t>(static_cast<uint32_t>(uc->uc_mcontext.regs[16]));
    regs.pstate = static_cast<uint64_t>(uc->uc_mcontext.pstate);

    dispatch_darwin_svc80_regs(regs);

    uc->uc_mcontext.regs[0] = regs.x[0];
    uc->uc_mcontext.pstate = regs.pstate;
}

} // namespace
#endif

bool install_darwin_sigsys_handler() {
#if defined(__linux__) && defined(__aarch64__)
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = &darwin_sigsys_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGSYS, &sa, nullptr) == 0;
#else
    return true;
#endif
}

} // namespace bir
