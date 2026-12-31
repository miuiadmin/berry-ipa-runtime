// 纯 C++20 安全只读 ZIP Central Directory 解析器（零第三方依赖，严格阻断 Zip Slip）
#include "bir/zip.h"
#include <string.h>

namespace bir {
namespace {

uint16_t u16le(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
uint32_t u32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

constexpr uint32_t kSigEocd  = 0x06054b50u;
constexpr uint32_t kSigCd    = 0x02014b50u;
constexpr uint32_t kSigLocal = 0x04034b50u;

} // namespace

bool validate_safe_zip_path(const std::string& path) {
    if (path.empty() || path[0] == '/') return false;
    for (char c : path) if (c == '\0' || c == '\\') return false;
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        size_t len = (slash == std::string::npos) ? (path.size() - start) : (slash - start);
        if (len == 2 && path[start] == '.' && path[start + 1] == '.') return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

bool parse_zip_directory(const uint8_t* data, size_t size, std::vector<ZipEntryInfo>& out, std::string& err) {
    out.clear();
    if (!data || size < 22) { err = "zip too short"; return false; }

    size_t search_start = (size > 65557u) ? (size - 65557u) : 0u;
    size_t eocd = SIZE_MAX;
    for (size_t i = size - 22; ; i--) {
        if (u32le(data + i) == kSigEocd && i + 22 + u16le(data + i + 20) == size) {
            eocd = i;
            break;
        }
        if (i == search_start) break;
    }
    if (eocd == SIZE_MAX) { err = "EOCD not found"; return false; }

    uint16_t count = u16le(data + eocd + 10);
    uint32_t cd_sz = u32le(data + eocd + 12);
    uint32_t cd_off = u32le(data + eocd + 16);
    if (count == 0xffffu || (uint64_t)cd_off + cd_sz != eocd) {
        err = "corrupt central directory bounds";
        return false;
    }

    size_t p = cd_off;
    out.reserve(count);
    for (uint16_t i = 0; i < count; i++) {
        if (p + 46 > eocd || u32le(data + p) != kSigCd) { err = "corrupt CD entry"; return false; }
        uint16_t flags = u16le(data + p + 8);
        if (flags & 1u) { err = "encrypted zip entry unsupported"; return false; }
        uint16_t method = u16le(data + p + 10);
        uint32_t crc = u32le(data + p + 16);
        uint32_t comp = u32le(data + p + 20);
        uint32_t uncomp = u32le(data + p + 24);
        uint16_t nlen = u16le(data + p + 28);
        uint16_t elen = u16le(data + p + 30);
        uint16_t clen = u16le(data + p + 32);
        uint32_t lh_off = u32le(data + p + 42);
        size_t next = p + 46 + nlen + elen + clen;
        if (next > eocd || lh_off + 30 > cd_off) { err = "entry out of range"; return false; }

        std::string name(reinterpret_cast<const char*>(data + p + 46), nlen);
        if (!validate_safe_zip_path(name)) { err = "blocked unsafe path (Zip Slip): " + name; return false; }

        if (u32le(data + lh_off) != kSigLocal) { err = "corrupt local header"; return false; }
        uint64_t data_off = (uint64_t)lh_off + 30u + u16le(data + lh_off + 26) + u16le(data + lh_off + 28);
        if (data_off + comp > cd_off) { err = "data out of bounds"; return false; }

        out.push_back({std::move(name), method, crc, data_off, comp, uncomp});
        p = next;
    }
    return true;
}

} // namespace bir
