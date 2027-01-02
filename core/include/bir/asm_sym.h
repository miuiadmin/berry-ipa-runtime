#pragma once
#include <stdint.h>

// Mach-O 全局符号带前导下划线；ELF 不带。inline asm 分支目标需在 Apple 平台补齐。
#if defined(__APPLE__)
#define BIR_ASM_SYM(lit) "_" lit
#else
#define BIR_ASM_SYM(lit) lit
#endif

// 供 C++ 侧读取 Swift 调用约定保留寄存器；非 ARM64 平台返回 0。
inline uintptr_t bir_asm_read_x20() {
#if defined(__aarch64__)
    uintptr_t v = 0;
    __asm__ volatile("mov %0, x20" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

inline uintptr_t bir_asm_read_x29() {
#if defined(__aarch64__)
    uintptr_t v = 0;
    __asm__ volatile("mov %0, x29" : "=r"(v));
    return v;
#else
    return 0;
#endif
}
