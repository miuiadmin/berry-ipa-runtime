// Darwin XNU BSD + Mach 系统调用分发、沙箱路径重映射与标志位/errno 翻译接口
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace bir {

// Darwin ARM64 常用 BSD 系统调用号（正 x16）
constexpr int32_t kDarwinSysExit        = 1;
constexpr int32_t kDarwinSysRead        = 3;
constexpr int32_t kDarwinSysWrite       = 4;
constexpr int32_t kDarwinSysOpen        = 5;
constexpr int32_t kDarwinSysClose       = 6;
constexpr int32_t kDarwinSysGetpid      = 20;
constexpr int32_t kDarwinSysGetuid      = 24;
constexpr int32_t kDarwinSysAccess      = 33;
constexpr int32_t kDarwinSysMunmap      = 73;
constexpr int32_t kDarwinSysMprotect    = 74;
constexpr int32_t kDarwinSysFcntl       = 92;
constexpr int32_t kDarwinSysMkdir       = 136;
constexpr int32_t kDarwinSysMmap        = 197;
constexpr int32_t kDarwinSysSysctl      = 202;
constexpr int32_t kDarwinSysStat64      = 338;
constexpr int32_t kDarwinSysFstat64     = 339;
constexpr int32_t kDarwinSysLstat64     = 340;
constexpr int32_t kDarwinSysThreadSelf  = 372;

// Darwin ARM64 常用 Mach Trap 号（负 x16）
constexpr int32_t kMachTrapReplyPort    = -26;
constexpr int32_t kMachTrapThreadSelf   = -27;
constexpr int32_t kMachTrapTaskSelf     = -28;
constexpr int32_t kMachTrapHostSelf     = -29;
constexpr int32_t kMachTrapMsg          = -31;
constexpr int32_t kMachTrapSemSignal    = -33;
constexpr int32_t kMachTrapSemWait      = -36;

// 将 iOS 沙箱路径（/var/mobile/Containers/..., /private/var/..., /Documents/...）映射为宿主实际路径
bool translate_darwin_path(const char* guest_path, std::string& host_out);

// Darwin O_* -> Linux O_* 标志翻译（如 O_CREAT 0x200 -> 0100, O_NONBLOCK 0x4 -> 04000）
int darwin_open_flags_to_linux(int darwin_flags);

// Darwin MAP_* -> Linux MAP_* 标志翻译（如 MAP_ANON 0x1000 -> MAP_ANONYMOUS 0x20）
int darwin_mmap_flags_to_linux(int darwin_flags);

// Linux errno -> Darwin errno 翻译
int linux_errno_to_darwin(int linux_err);

// 统一分发 Darwin ARM64 svc #0x80（正数 BSD / 负数 Mach Trap）；错误返回负的 Darwin errno
int64_t dispatch_darwin_syscall(int32_t num, const uint64_t args[6]);

// Darwin XNU ARM64 svc #0x80 Carry-Flag ABI 寄存器快照与 SIGSYS 捕获
#ifndef BIR_DARWIN_ARM64_REGS_DEFINED
#define BIR_DARWIN_ARM64_REGS_DEFINED
struct DarwinArm64Regs {
    uint64_t x[8];
    int32_t x16;
    uint64_t pstate;
};
#endif

void dispatch_darwin_svc80_regs(DarwinArm64Regs& regs);
size_t scan_macho_text_for_svc80(const uint8_t* text_bytes,
                                 size_t len,
                                 std::vector<size_t>& out_offsets);
bool install_darwin_sigsys_handler();

const std::string& runtime_space_id();
const std::string& runtime_bundle_dir();
const std::string& runtime_data_dir();
const std::string& runtime_optional_base_dir();

} // namespace bir
