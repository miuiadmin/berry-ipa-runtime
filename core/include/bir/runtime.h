// 统一 iOS Wine 引擎对外 C 接口（供原生 CLI 与极薄 Android JNI 壳共同调用）
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct BirRuntimeConfig {
    const char* space_id;
    const char* bundle_dir;
    const char* data_dir;
    const char* optional_base_dir; // 可选用户自备 iOS dyld_shared_cache / Frameworks 底座目录
};

void bir_runtime_init(const struct BirRuntimeConfig* cfg);
int  bir_runtime_exec_macho(const char* macho_path, int argc, char** argv);
const char* bir_runtime_version(void);
int  bir_check_dyld_shared_cache_header(const uint8_t* data, size_t len, char* arch_out, size_t arch_cap);

#ifdef __cplusplus
}
#endif
