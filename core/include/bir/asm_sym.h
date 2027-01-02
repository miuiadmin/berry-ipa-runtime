#pragma once
// Mach-O 全局符号带前导下划线；ELF 不带。inline asm 分支目标需在 Apple 平台补齐。
#if defined(__APPLE__)
#define BIR_ASM_SYM(lit) "_" lit
#else
#define BIR_ASM_SYM(lit) lit
#endif
