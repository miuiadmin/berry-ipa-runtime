// 纯 C++20 iOS 沙箱容器路径规范与可选 dyld_shared_cache 校验实现
#include "bir/runtime.h"
#include <string.h>

extern "C" int bir_check_dyld_shared_cache_header(
    const uint8_t* data, size_t len, char* arch_out, size_t arch_cap) {
    if (!data || len < 16) return 0;
    if (memcmp(data, "dyld_v1", 7) != 0) return 0;
    size_t s = 7;
    while (s < 16 && data[s] == ' ') s++;
    size_t e = s;
    while (e < 16 && data[e] != '\0' && data[e] != ' ') e++;
    if (arch_out && arch_cap > 0) {
        size_t n = e - s;
        if (n >= arch_cap) n = arch_cap - 1;
        memcpy(arch_out, data + s, n);
        arch_out[n] = '\0';
    }
    return (e > s) ? 1 : 0;
}

extern "C" const char* bir_runtime_version(void) {
    return "1.4.0-ios-wine";
}
