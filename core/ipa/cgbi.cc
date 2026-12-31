// 纯 C++20 Apple CgBI 私有 PNG 识别与块剥离框架
#include "bir/cgbi.h"
#include <string.h>

namespace bir {

static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

static uint32_t read_u32_be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

bool is_cgbi_png(const uint8_t* data, size_t size) {
    if (!data || size < 20) return false;
    if (memcmp(data, kPngSig, 8) != 0) return false;
    return memcmp(data + 12, "CgBI", 4) == 0;
}

bool normalize_cgbi_header(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (!data || size < 20 || memcmp(data, kPngSig, 8) != 0) return false;
    if (!is_cgbi_png(data, size)) {
        out.assign(data, data + size);
        return true;
    }
    out.clear();
    out.insert(out.end(), kPngSig, kPngSig + 8);
    size_t p = 8;
    while (p + 12 <= size) {
        uint32_t len = read_u32_be(data + p);
        size_t chunk_total = 12u + len;
        if (p + chunk_total > size) return false;
        if (memcmp(data + p + 4, "CgBI", 4) != 0) {
            out.insert(out.end(), data + p, data + p + chunk_total);
        }
        p += chunk_total;
    }
    return true;
}

} // namespace bir
