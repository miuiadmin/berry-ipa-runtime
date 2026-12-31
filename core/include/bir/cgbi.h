// 纯 C++20 Apple CgBI PNG 检测与标准 PNG 块清洗接口
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace bir {

bool is_cgbi_png(const uint8_t* data, size_t size);
// 剥离 CgBI 私有头、校验 IHDR，完整解压/BGRA->RGBA 还原接口（可接入 zlib/miniz）
bool normalize_cgbi_header(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

} // namespace bir
