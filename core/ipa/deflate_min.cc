// 纯 C++20 零依赖 RFC 1951 Inflate（完整支持 Stored / Fixed Huffman / Dynamic Huffman）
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

bool decode_huff_block(BitReader& br, const HuffTable& litlen, const HuffTable& dist,
                       std::vector<uint8_t>& out, size_t max_out) {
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
            if (out.size() >= max_out) return false;
            out.push_back((uint8_t)sym);
        } else if (sym == 256) {
            return true;
        } else {
            uint32_t li = sym - 257;
            if (li >= 29) return false;
            uint32_t extra = 0;
            if (kLenExtra[li] && !br.read(kLenExtra[li], extra)) return false;
            size_t match_len = kLenBase[li] + extra;

            uint32_t ds = 0;
            if (!dist.decode(br, ds) || ds >= 30) return false;
            uint32_t dex = 0;
            if (kDistExtra[ds] && !br.read(kDistExtra[ds], dex)) return false;
            size_t distance = kDistBase[ds] + dex;
            if (distance == 0 || distance > out.size() || out.size() + match_len > max_out) return false;

            for (size_t i = 0; i < match_len; i++) {
                out.push_back(out[out.size() - distance]);
            }
        }
    }
}

} // namespace

bool inflate_raw_deflate(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t max_out) {
    out.clear();
    if (!src) return false;
    BitReader br{src, src_len};

    while (true) {
        uint32_t bfinal = 0, btype = 0;
        if (!br.read(1, bfinal) || !br.read(2, btype)) return false;

        if (btype == 0) {
            br.align_byte();
            uint32_t len = 0, nlen = 0;
            if (!br.read(16, len) || !br.read(16, nlen)) return false;
            if (((len ^ 0xffffu) & 0xffffu) != nlen) return false;
            if (out.size() + len > max_out) return false;
            for (uint32_t i = 0; i < len; i++) {
                uint32_t b = 0;
                if (!br.read(8, b)) return false;
                out.push_back((uint8_t)b);
            }
        } else if (btype == 1) {
            uint8_t ll[288], dl[32];
            for (int i = 0; i <= 143; i++) ll[i] = 8;
            for (int i = 144; i <= 255; i++) ll[i] = 9;
            for (int i = 256; i <= 279; i++) ll[i] = 7;
            for (int i = 280; i <= 287; i++) ll[i] = 8;
            for (int i = 0; i < 32; i++) dl[i] = 5;
            HuffTable lt, dt;
            if (!lt.build(ll, 288) || !dt.build(dl, 32)) return false;
            if (!decode_huff_block(br, lt, dt, out, max_out)) return false;
        } else if (btype == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.read(5, hlit) || !br.read(5, hdist) || !br.read(4, hclen)) return false;
            hlit += 257; hdist += 1; hclen += 4;
            if (hlit > 286 || hdist > 30) return false;

            static const uint8_t kOrder[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            uint8_t cl[19]{};
            for (uint32_t i = 0; i < hclen; i++) {
                uint32_t v = 0;
                if (!br.read(3, v)) return false;
                cl[kOrder[i]] = (uint8_t)v;
            }
            HuffTable ct;
            if (!ct.build(cl, 19)) return false;

            uint8_t lens[320]{};
            uint32_t total = hlit + hdist;
            uint32_t idx = 0;
            while (idx < total) {
                uint32_t s = 0;
                if (!ct.decode(br, s)) return false;
                if (s < 16) {
                    lens[idx++] = (uint8_t)s;
                } else {
                    uint32_t rep = 0; uint8_t val = 0;
                    if (s == 16) {
                        if (idx == 0 || !br.read(2, rep)) return false;
                        val = lens[idx - 1]; rep += 3;
                    } else if (s == 17) {
                        if (!br.read(3, rep)) return false;
                        rep += 3;
                    } else if (s == 18) {
                        if (!br.read(7, rep)) return false;
                        rep += 11;
                    } else return false;
                    if (idx + rep > total) return false;
                    while (rep--) lens[idx++] = val;
                }
            }
            HuffTable lt, dt;
            if (!lt.build(lens, (int)hlit) || !dt.build(lens + hlit, (int)hdist)) return false;
            if (!decode_huff_block(br, lt, dt, out, max_out)) return false;
        } else {
            return false;
        }
        if (bfinal) return true;
    }
}

} // namespace bir
