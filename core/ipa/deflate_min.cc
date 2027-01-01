// 纯 C++20 零依赖 RFC 1951 Inflate（完整支持 Stored / Fixed Huffman / Dynamic Huffman + 流式输出）
#include "bir/ipa.h"

#include <algorithm>
#include <array>
#include <stdint.h>
#include <string.h>

namespace bir {
namespace {

struct BitReader {
    const uint8_t* p;
    size_t len;
    size_t byte_pos = 0;
    uint64_t buf = 0;
    int bits = 0;

    void refill() {
        while (bits <= 56 && byte_pos < len) {
            buf |= uint64_t(p[byte_pos++]) << bits;
            bits += 8;
        }
    }
    bool read(int n, uint32_t& out) {
        if (bits < n) refill();
        if (bits < n) return false;
        out = (uint32_t)(buf & ((1ull << n) - 1ull));
        buf >>= n;
        bits -= n;
        return true;
    }
    void align_byte() {
        int drop = bits & 7;
        buf >>= drop;
        bits -= drop;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int count[kMaxBits + 1]{};
    uint16_t sym[288]{};
    int max_len = 0;

    bool build(const uint8_t* lengths, int num_syms) {
        memset(count, 0, sizeof(count));
        max_len = 0;
        for (int i = 0; i < num_syms; i++) {
            if (lengths[i] > kMaxBits) return false;
            if (lengths[i] > 0) {
                count[lengths[i]]++;
                if (lengths[i] > max_len) max_len = lengths[i];
            }
        }
        int offs[kMaxBits + 1]{};
        int total = 0;
        for (int b = 1; b <= kMaxBits; b++) { offs[b] = total; total += count[b]; }
        if (total > 288) return false;
        for (int i = 0; i < num_syms; i++) {
            if (lengths[i] > 0) sym[offs[lengths[i]]++] = (uint16_t)i;
        }
        return true;
    }

    bool decode(BitReader& br, uint32_t& out_sym) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= max_len; len++) {
            uint32_t bit = 0;
            if (!br.read(1, bit)) return false;
            code = (code << 1) | (int)bit;
            int cnt = count[len];
            if (code - cnt < first) {
                out_sym = sym[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
        }
        return false;
    }
};

// 流式输出端：64KB 输出批缓冲 + 32KB 环形历史窗口（支持 deflate 最大距离 32768 的回溯复制）
struct StreamWriter {
    InflateSink sink = nullptr;
    void* user = nullptr;
    size_t max_out = static_cast<size_t>(-1);
    size_t written = 0;
    size_t buf_len = 0;
    bool truncated = false;
    bool sink_failed = false;
    uint8_t hist[32768]{};
    uint8_t buf[65536]{};

    bool flush() {
        if (buf_len == 0) return true;
        const size_t n = buf_len;
        buf_len = 0;
        if (sink && !sink(buf, n, user)) {
            sink_failed = true;
            return false;
        }
        return true;
    }

    bool put(uint8_t b) {
        if (written >= max_out) {
            truncated = true;
            return false;
        }
        buf[buf_len++] = b;
        hist[written & 32767u] = b;
        written++;
        if (buf_len == sizeof(buf)) return flush();
        return true;
    }

    bool copy_match(size_t distance, size_t len) {
        for (size_t i = 0; i < len; i++) {
            const uint8_t b = hist[(written - distance) & 32767u];
            if (!put(b)) return false;
        }
        return true;
    }
};

bool decode_huff_block(BitReader& br, const HuffTable& litlen, const HuffTable& dist, StreamWriter& out) {
    static const uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const uint16_t kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    static const uint8_t kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

    while (true) {
        uint32_t sym = 0;
        if (!litlen.decode(br, sym)) return false;
        if (sym < 256) {
            if (!out.put((uint8_t)sym)) return false;
        } else if (sym == 256) {
            return true;
        } else {
            uint32_t li = sym - 257;
            if (li >= 29) return false;
            uint32_t extra = 0;
            if (kLenExtra[li] && !br.read(kLenExtra[li], extra)) return false;
            const size_t match_len = kLenBase[li] + extra;

            uint32_t ds = 0;
            if (!dist.decode(br, ds) || ds >= 30) return false;
            uint32_t dex = 0;
            if (kDistExtra[ds] && !br.read(kDistExtra[ds], dex)) return false;
            const size_t distance = kDistBase[ds] + dex;
            if (distance == 0 || distance > out.written) return false;
            if (!out.copy_match(distance, match_len)) return false;
        }
    }
}

bool vector_sink(const uint8_t* data, size_t len, void* user) {
    auto* out = static_cast<std::vector<uint8_t>*>(user);
    out->insert(out->end(), data, data + len);
    return true;
}

} // namespace

InflateStreamResult inflate_raw_deflate_stream(const uint8_t* src, size_t src_len,
                                               InflateSink sink, void* user, size_t max_out) {
    InflateStreamResult res{};
    if (!src) return res;

    BitReader br{src, src_len};
    StreamWriter out;
    out.sink = sink;
    out.user = user;
    out.max_out = max_out;

    while (true) {
        uint32_t bfinal = 0, btype = 0;
        if (!br.read(1, bfinal) || !br.read(2, btype)) return res;

        if (btype == 0) {
            br.align_byte();
            uint32_t len = 0, nlen = 0;
            if (!br.read(16, len) || !br.read(16, nlen)) return res;
            if (((len ^ 0xffffu) & 0xffffu) != nlen) return res;
            for (uint32_t i = 0; i < len; i++) {
                uint32_t b = 0;
                if (!br.read(8, b)) return res;
                if (!out.put((uint8_t)b)) {
                    if (!out.truncated) return res;
                    break;
                }
            }
        } else if (btype == 1) {
            uint8_t ll[288], dl[32];
            for (int i = 0; i <= 143; i++) ll[i] = 8;
            for (int i = 144; i <= 255; i++) ll[i] = 9;
            for (int i = 256; i <= 279; i++) ll[i] = 7;
            for (int i = 280; i <= 287; i++) ll[i] = 8;
            for (int i = 0; i < 32; i++) dl[i] = 5;
            HuffTable lt, dt;
            if (!lt.build(ll, 288) || !dt.build(dl, 32)) return res;
            if (!decode_huff_block(br, lt, dt, out)) {
                if (out.truncated) break;
                return res;
            }
        } else if (btype == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.read(5, hlit) || !br.read(5, hdist) || !br.read(4, hclen)) return res;
            hlit += 257; hdist += 1; hclen += 4;
            if (hlit > 286 || hdist > 30) return res;

            static const uint8_t kOrder[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            uint8_t cl[19]{};
            for (uint32_t i = 0; i < hclen; i++) {
                uint32_t v = 0;
                if (!br.read(3, v)) return res;
                cl[kOrder[i]] = (uint8_t)v;
            }
            HuffTable ct;
            if (!ct.build(cl, 19)) return res;

            uint8_t lens[320]{};
            const uint32_t total = hlit + hdist;
            uint32_t idx = 0;
            while (idx < total) {
                uint32_t s = 0;
                if (!ct.decode(br, s)) return res;
                if (s < 16) {
                    lens[idx++] = (uint8_t)s;
                } else {
                    uint32_t rep = 0; uint8_t val = 0;
                    if (s == 16) {
                        if (idx == 0 || !br.read(2, rep)) return res;
                        val = lens[idx - 1]; rep += 3;
                    } else if (s == 17) {
                        if (!br.read(3, rep)) return res;
                        rep += 3;
                    } else if (s == 18) {
                        if (!br.read(7, rep)) return res;
                        rep += 11;
                    } else return res;
                    if (idx + rep > total) return res;
                    while (rep--) lens[idx++] = val;
                }
            }
            HuffTable lt, dt;
            if (!lt.build(lens, (int)hlit) || !dt.build(lens + hlit, (int)hdist)) return res;
            if (!decode_huff_block(br, lt, dt, out)) {
                if (out.truncated) break;
                return res;
            }
        } else {
            return res;
        }

        if (out.truncated) break;
        if (bfinal) break;
    }

    if (!out.flush()) return res;
    res.ok = true;
    res.truncated = out.truncated;
    res.sink_failed = out.sink_failed;
    res.written = out.written;
    return res;
}

bool inflate_raw_deflate(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t max_out) {
    out.clear();
    if (!src) return false;
    InflateStreamResult r = inflate_raw_deflate_stream(src, src_len, &vector_sink, &out, max_out);
    if (!r.ok || r.truncated || r.sink_failed) {
        out.clear();
        return false;
    }
    return true;
}

} // namespace bir
