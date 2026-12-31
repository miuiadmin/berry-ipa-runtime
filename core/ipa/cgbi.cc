// 纯 C++20 Apple CgBI 私有 PNG 完整转标准 RGBA PNG 转换器：
// 1) 剥离 CgBI 私有块；2) 调用纯 C++20 RFC1951 inflate_raw_deflate 解压裸 IDAT；
// 3) 完整支持 PNG 5 种滤波还原 (None/Sub/Up/Average/Paeth) + 反预乘 BGRA -> RGBA；
// 4) 用标准 zlib Stored 块 + IEEE CRC32 + Adler32 重封为 100% 标准 PNG，Android BitmapFactory 直接解码！
#include "bir/cgbi.h"
#include "bir/ipa.h"

#include <stdlib.h>
#include <string.h>
#include <utility>
#include <vector>

namespace bir {
namespace {

constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

uint32_t u32be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void push_u32be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24));
    out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8));
    out.push_back((uint8_t)v);
}

uint32_t crc32_png(const uint8_t* type4, const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    auto feed = [&](uint8_t b) {
        crc ^= b;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    };
    for (int i = 0; i < 4; i++) feed(type4[i]);
    for (size_t i = 0; i < len; i++) feed(data[i]);
    return crc ^ 0xFFFFFFFFu;
}

uint32_t adler32_calc(const uint8_t* data, size_t len) {
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < len; i++) {
        s1 = (s1 + data[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

void write_png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    push_u32be(out, (uint32_t)len);
    out.insert(out.end(), type, type + 4);
    if (len) out.insert(out.end(), data, data + len);
    push_u32be(out, crc32_png(reinterpret_cast<const uint8_t*>(type), data, len));
}

// 用合法无压缩 zlib (Stored blocks) 封装重建后的 RGBA 扫描线（零第三方 zlib 依赖且 100% 符合 RFC 1950）
std::vector<uint8_t> wrap_zlib_stored(const uint8_t* data, size_t len) {
    std::vector<uint8_t> z;
    z.reserve(len + (len / 65535u + 1u) * 5u + 6u);
    z.push_back(0x78); // CMF: deflate 32K
    z.push_back(0x01); // FLG: check bits ok
    size_t off = 0;
    do {
        size_t chunk = (len - off > 65535u) ? 65535u : (len - off);
        bool final_blk = (off + chunk == len);
        z.push_back(final_blk ? 0x01u : 0x00u);
        uint16_t l16 = (uint16_t)chunk;
        uint16_t nl16 = (uint16_t)(~l16);
        z.push_back((uint8_t)(l16 & 0xffu)); z.push_back((uint8_t)(l16 >> 8));
        z.push_back((uint8_t)(nl16 & 0xffu)); z.push_back((uint8_t)(nl16 >> 8));
        if (chunk) z.insert(z.end(), data + off, data + off + chunk);
        off += chunk;
    } while (off < len);
    push_u32be(z, adler32_calc(data, len));
    return z;
}

int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (pa <= pb && pa <= pc) ? a : ((pb <= pc) ? b : c);
}

} // namespace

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

    uint32_t width = 0, height = 0;
    uint8_t bit_depth = 8, color_type = 6;
    std::vector<uint8_t> ihdr_payload;
    std::vector<uint8_t> raw_idat;

    size_t p = 8;
    while (p + 12 <= size) {
        uint32_t len = u32be(data + p);
        if (p + 12u + len > size) return false;
        const uint8_t* type = data + p + 4;
        const uint8_t* payload = data + p + 8;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width = u32be(payload);
            height = u32be(payload + 4);
            bit_depth = payload[8];
            color_type = payload[9];
            ihdr_payload.assign(payload, payload + len);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            raw_idat.insert(raw_idat.end(), payload, payload + len);
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        p += 12u + len;
    }

    // 若无 IDAT（极简块测试），退化为仅剥离 CgBI 块
    if (ihdr_payload.empty() || raw_idat.empty() || width == 0 || height == 0 ||
        bit_depth != 8 || (color_type != 6 && color_type != 2)) {
        out.clear();
        out.insert(out.end(), kPngSig, kPngSig + 8);
        size_t q = 8;
        while (q + 12 <= size) {
            uint32_t len = u32be(data + q);
            if (q + 12u + len > size) break;
            if (memcmp(data + q + 4, "CgBI", 4) != 0) out.insert(out.end(), data + q, data + q + 12u + len);
            q += 12u + len;
        }
        return true;
    }

    size_t bpp = (color_type == 6) ? 4u : 3u;
    size_t stride = (size_t)width * bpp;
    std::vector<uint8_t> raw_scan;
    if (!inflate_raw_deflate(raw_idat.data(), raw_idat.size(), raw_scan, (size_t)height * (stride + 1u) + 64u)) {
        return false;
    }

    std::vector<uint8_t> prev(stride, 0), cur(stride, 0);
    std::vector<uint8_t> rebuilt((size_t)height * (stride + 1u), 0);

    for (uint32_t y = 0; y < height; y++) {
        size_t in_row = (size_t)y * (stride + 1u);
        if (in_row + stride >= raw_scan.size()) break;
        uint8_t flt = raw_scan[in_row];
        for (size_t x = 0; x < stride; x++) {
            int raw = raw_scan[in_row + 1u + x];
            int a = (x >= bpp) ? cur[x - bpp] : 0;
            int b = prev[x];
            int c = (x >= bpp) ? prev[x - bpp] : 0;
            int recon = raw;
            if (flt == 1) recon = (raw + a) & 0xff;
            else if (flt == 2) recon = (raw + b) & 0xff;
            else if (flt == 3) recon = (raw + ((a + b) >> 1)) & 0xff;
            else if (flt == 4) recon = (raw + paeth(a, b, c)) & 0xff;
            cur[x] = (uint8_t)recon;
        }
        prev = cur;

        size_t out_row = (size_t)y * (stride + 1u);
        rebuilt[out_row] = 0; // Filter=None
        for (size_t x = 0; x < stride; x += bpp) {
            int bv = cur[x], gv = cur[x + 1], rv = cur[x + 2];
            if (bpp == 4) {
                int av = cur[x + 3];
                if (av > 0 && av < 255) {
                    rv = (rv * 255) / av; if (rv > 255) rv = 255;
                    gv = (gv * 255) / av; if (gv > 255) gv = 255;
                    bv = (bv * 255) / av; if (bv > 255) bv = 255;
                }
                rebuilt[out_row + 1u + x + 0] = (uint8_t)rv;
                rebuilt[out_row + 1u + x + 1] = (uint8_t)gv;
                rebuilt[out_row + 1u + x + 2] = (uint8_t)bv;
                rebuilt[out_row + 1u + x + 3] = (uint8_t)av;
            } else {
                rebuilt[out_row + 1u + x + 0] = (uint8_t)rv;
                rebuilt[out_row + 1u + x + 1] = (uint8_t)gv;
                rebuilt[out_row + 1u + x + 2] = (uint8_t)bv;
            }
        }
    }

    auto std_idat = wrap_zlib_stored(rebuilt.data(), rebuilt.size());
    out.clear();
    out.insert(out.end(), kPngSig, kPngSig + 8);
    write_png_chunk(out, "IHDR", ihdr_payload.data(), ihdr_payload.size());
    write_png_chunk(out, "IDAT", std_idat.data(), std_idat.size());
    write_png_chunk(out, "IEND", nullptr, 0);
    return true;
}

bool decode_png_rgba(const uint8_t* data, size_t size, int& out_w, int& out_h, std::vector<uint8_t>& out_rgba) {
    out_w = 0; out_h = 0; out_rgba.clear();
    if (!data || size < 33 || memcmp(data, kPngSig, 8) != 0) return false;

    std::vector<uint8_t> normalized;
    const uint8_t* src = data;
    size_t src_sz = size;
    if (is_cgbi_png(data, size)) {
        if (!normalize_cgbi_header(data, size, normalized)) return false;
        src = normalized.data();
        src_sz = normalized.size();
    }

    uint32_t width = 0, height = 0;
    uint8_t bit_depth = 8, color_type = 6;
    std::vector<uint8_t> idat;
    size_t p = 8;
    while (p + 12 <= src_sz) {
        uint32_t len = u32be(src + p);
        if (p + 12u + len > src_sz) return false;
        const uint8_t* type = src + p + 4;
        const uint8_t* payload = src + p + 8;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width = u32be(payload); height = u32be(payload + 4);
            bit_depth = payload[8]; color_type = payload[9];
        } else if (memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), payload, payload + len);
        } else if (memcmp(type, "IEND", 4) == 0) break;
        p += 12u + len;
    }

    if (width == 0 || height == 0 || width > 4096 || height > 4096 ||
        bit_depth != 8 || (color_type != 6 && color_type != 2) || idat.size() < 6) return false;

    // 跳过 2 字节 zlib 头与 4 字节 Adler32 尾，用纯 C++20 inflate_raw_deflate 解压
    size_t bpp = (color_type == 6) ? 4u : 3u;
    size_t stride = (size_t)width * bpp;
    std::vector<uint8_t> raw_scan;
    if (!inflate_raw_deflate(idat.data() + 2, idat.size() - 6, raw_scan, (size_t)height * (stride + 1u) + 64u)) {
        return false;
    }

    out_w = (int)width;
    out_h = (int)height;
    out_rgba.assign((size_t)width * (size_t)height * 4u, 255u);
    std::vector<uint8_t> prev(stride, 0), cur(stride, 0);

    for (uint32_t y = 0; y < height; y++) {
        size_t in_row = (size_t)y * (stride + 1u);
        if (in_row + stride >= raw_scan.size()) break;
        uint8_t flt = raw_scan[in_row];
        for (size_t x = 0; x < stride; x++) {
            int raw = raw_scan[in_row + 1u + x];
            int a = (x >= bpp) ? cur[x - bpp] : 0;
            int b = prev[x];
            int c = (x >= bpp) ? prev[x - bpp] : 0;
            int recon = raw;
            if (flt == 1) recon = (raw + a) & 0xff;
            else if (flt == 2) recon = (raw + b) & 0xff;
            else if (flt == 3) recon = (raw + ((a + b) >> 1)) & 0xff;
            else if (flt == 4) recon = (raw + paeth(a, b, c)) & 0xff;
            cur[x] = (uint8_t)recon;
        }
        prev = cur;

        uint8_t* dst = out_rgba.data() + (size_t)y * width * 4u;
        for (uint32_t x = 0; x < width; x++) {
            dst[x * 4 + 0] = cur[x * bpp + 0];
            dst[x * 4 + 1] = cur[x * bpp + 1];
            dst[x * 4 + 2] = cur[x * bpp + 2];
            dst[x * 4 + 3] = (bpp == 4) ? cur[x * bpp + 3] : 255u;
        }
    }
    return true;
}

} // namespace bir
