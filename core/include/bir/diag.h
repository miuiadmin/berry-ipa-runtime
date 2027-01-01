// Berry IPA Runtime 原生诊断日志 / 崩溃捕获 C API（纯 C 头文件，可在 -fno-exceptions -fno-rtti 下被 C++ 包含）
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BIR_DIAG_DEBUG 0
#define BIR_DIAG_INFO  1
#define BIR_DIAG_WARN  2
#define BIR_DIAG_ERROR 3
#define BIR_DIAG_CRASH 4

void bir_diag_init(const char* log_path);
void bir_diag_log(int level, const char* tag, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));
void bir_diag_set_context(const char* key, const char* value);
size_t bir_diag_tail(char* out, size_t cap);
void bir_diag_install_crash_handlers(void);
// 登记已映射模块地址范围（崩溃报告用于把 PC/LR 映射到模块名+偏移）
void bir_diag_register_module(const void* start, size_t size, const char* name);
// 判断地址是否落在已登记的 Mach-O 模块映射范围内（0=否，1=是）
int bir_diag_is_module_address(const void* addr);
void bir_diag_session_end(int exit_code);
const char* bir_diag_log_path(void);

#ifdef __cplusplus
}
#endif