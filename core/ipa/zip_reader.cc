// 纯 C++20 安全只读 ZIP / ZIP64 Central Directory 解析器（零第三方依赖，严格阻断 Zip Slip）
#include "bir/zip.h"
#include <string.h>

namespace bir {
namespace {

uint16_t u16le(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
uint32_t u32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint64_t u64le(const uint8_t* p) {
    return (uint64_t)u32le(p) | ((uint64_t)u32le(p + 4) << 32);
}

constexpr uint32_t kSigEocd        = 0x06054b50u;
constexpr uint32_t kSigZip64Eocd   = 0x06064b50u;
constexpr uint32_t kSigZip64Locator = 0x07064b50u;
constexpr uint32_t kSigCd          = 0x02014b50u;
constexpr uint32_t kSigLocal       = 0x04034b50u;
constexpr uint16_t kZip64Sentinel16 = 0xffffu;
constexpr uint32_t kZip64Sentinel32 = 0xffffffffu;
constexpr uint16_t kExtraZip64     = 0x0001u;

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

    uint64_t count = u16le(data + eocd + 10);
    uint64_t cd_sz = u32le(data + eocd + 12);
    uint64_t cd_off = u32le(data + eocd + 16);
    size_t cd_limit = eocd;

    // ZIP64 EOCD：任一 EOCD 字段为哨兵值时，从 ZIP64 EOCD Locator 读取 64 位目录信息
    if (count == kZip64Sentinel16 || cd_sz == kZip64Sentinel32 || cd_off == kZip64Sentinel32) {
        if (eocd < 20 || u32le(data + eocd - 20) != kSigZip64Locator) {
            err = "zip64 locator missing";
            return false;
        }
        uint64_t z64_off = u64le(data + eocd - 20 + 8);
        if (z64_off > size || size - (size_t)z64_off < 56 || (size_t)z64_off > eocd - 20 ||
            u32le(data + (size_t)z64_off) != kSigZip64Eocd) {
            err = "zip64 EOCD corrupt";
            return false;
        }
        count = u64le(data + (size_t)z64_off + 32);
        cd_sz = u64le(data + (size_t)z64_off + 40);
        cd_off = u64le(data + (size_t)z64_off + 48);
        cd_limit = (size_t)z64_off;
    }
    if (cd_off > size || cd_sz > size - (size_t)cd_off || cd_off + cd_sz > cd_limit) {
        err = "corrupt central directory bounds";
        return false;
    }
    const size_t cd_end = (size_t)(cd_off + cd_sz);

    size_t p = (size_t)cd_off;
    out.reserve(count > 4096u ? 4096u : (size_t)count);
    for (uint64_t idx = 0; idx < count; idx++) {
        if (p + 46 > cd_end || u32le(data + p) != kSigCd) { err = "corrupt CD entry"; return false; }
        const uint8_t* hdr = data + p;
        uint16_t flags = u16le(hdr + 8);
        if (flags & 1u) { err = "encrypted zip entry unsupported"; return false; }
        uint16_t method = u16le(hdr + 10);
        uint32_t crc = u32le(hdr + 16);
        uint64_t comp = u32le(hdr + 20);
        uint64_t uncomp = u32le(hdr + 24);
        uint16_t nlen = u16le(hdr + 28);
        uint16_t elen = u16le(hdr + 30);
        uint16_t clen = u16le(hdr + 32);
        uint64_t lh_off = u32le(hdr + 42);
        size_t next = p + 46 + nlen + elen + clen;
        if (next > cd_end) { err = "corrupt CD entry"; return false; }

        // ZIP64 Extra Field (0x0001)：按未压缩大小、压缩大小、本地偏移顺序补齐 0xffffffff 哨兵
        if (uncomp == kZip64Sentinel32 || comp == kZip64Sentinel32 || lh_off == kZip64Sentinel32) {
            const uint8_t* ex = hdr + 46 + nlen;
            size_t ep = 0;
            bool found = false;
            while (ep + 4 <= elen) {
                uint16_t hid = u16le(ex + ep);
                uint16_t dsz = u16le(ex + ep + 2);
                ep += 4;
                if (ep + dsz > elen) break;
                if (hid == kExtraZip64) {
                    found = true;
                    size_t q = ep, qe = ep + dsz;
                    auto take64 = [&](uint64_t& v) -> bool {
                        if (q + 8 > qe) return false;
                        v = u64le(ex + q);
                        q += 8;
                        return true;
                    };
                    if (uncomp == kZip64Sentinel32 && !take64(uncomp)) { err = "corrupt zip64 extra"; return false; }
                    if (comp == kZip64Sentinel32 && !take64(comp)) { err = "corrupt zip64 extra"; return false; }
                    if (lh_off == kZip64Sentinel32 && !take64(lh_off)) { err = "corrupt zip64 extra"; return false; }
                    break;
                }
                ep += dsz;
            }
            if (!found || uncomp == kZip64Sentinel32 || comp == kZip64Sentinel32 || lh_off == kZip64Sentinel32) {
                err = "missing zip64 extra";
                return false;
            }
        }

        if (lh_off > cd_off || cd_off - (size_t)lh_off < 30) { err = "entry out of range"; return false; }
        const uint8_t* lh = data + (size_t)lh_off;
        if (u32le(lh) != kSigLocal) { err = "corrupt local header"; return false; }
        uint64_t data_off = lh_off + 30u + u16le(lh + 26) + u16le(lh + 28);
        if (data_off > cd_off || comp > cd_off - data_off) { err = "data out of bounds"; return false; }

        std::string name(reinterpret_cast<const char*>(hdr + 46), nlen);
        if (!validate_safe_zip_path(name)) { err = "blocked unsafe path (Zip Slip): " + name; return false; }

        out.push_back({std::move(name), method, crc, data_off, comp, uncomp});
        p = next;
    }
    return true;
}

} // namespace bir
