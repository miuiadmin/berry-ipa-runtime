// 纯 C++20 Apple CgBI PNG 检测与标准 PNG 块清洗接口
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace bir {

bool is_cgbi_png(const uint8_t* data, size_t size);
// 剥离 CgBI 私有头、解压裸 IDAT 并完整还原 BGRA->RGBA 标准 PNG
bool normalize_cgbi_header(const uint8_t* data, size_t size, std::vector<uint8_t>& out);
// 统一解码标准 zlib PNG 与 Apple CgBI PNG 为紧凑 RGBA 像素数组（供 UIImage / UIImageView 使用）
bool decode_png_rgba(const uint8_t* data, size_t size, int& out_w, int& out_h, std::vector<uint8_t>& out_rgba);

} // namespace bir
