// 纯 C++20 安全只读 ZIP 解析器接口（面向不可信 .ipa / .ipsw，强制阻断 Zip Slip 路径穿越）
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace bir {

struct ZipEntryInfo {
    std::string name;
    uint32_t method = 0; // 0=STORED, 8=DEFLATED
    uint32_t crc32 = 0;
    uint64_t data_offset = 0;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
};

bool validate_safe_zip_path(const std::string& path);
bool parse_zip_directory(const uint8_t* data, size_t size, std::vector<ZipEntryInfo>& out, std::string& err);

} // namespace bir
