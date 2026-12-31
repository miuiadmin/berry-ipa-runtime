// CommonCrypto (纯 C++20 FIPS-197 AES-128 CCCrypt + RFC 2104 CCHmac HMAC-SHA256) +
// libz.1.dylib 核心 C API (zlibVersion / crc32 / adler32 / uncompress，复用 bir::inflate_raw_deflate) +
// Foundation NSRegularExpression (POSIX <regex.h> REG_EXTENDED，100% -fno-exceptions 安全)
#include "bir/ipa.h"
#include "bir/objc.h"

#include <regex.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 1. CommonCrypto FIPS-197 AES-128 (ECB & CBC, optional PKCS7 padding)
// ============================================================================

constexpr uint32_t kCCEncrypt = 0u;
constexpr uint32_t kCCDecrypt = 1u;

constexpr uint32_t kCCAlgorithmAES128 = 0u;

constexpr uint32_t kCCOptionPKCS7Padding = 1u << 0;
constexpr uint32_t kCCOptionECBMode      = 1u << 1;

constexpr int32_t kCCSuccess        = 0;
constexpr int32_t kCCParamError     = -4300;
constexpr int32_t kCCBufferTooSmall = -4301;
constexpr int32_t kCCAlignmentError = -4303;
constexpr int32_t kCCDecodeError    = -4304;
constexpr int32_t kCCUnimplemented  = -4305;

constexpr size_t kAesBlockSize = 16u;
constexpr size_t kAes128KeyLen = 16u;

constexpr uint8_t kAesSbox[256] = {
    0x63u,0x7cu,0x77u,0x7bu,0xf2u,0x6bu,0x6fu,0xc5u,0x30u,0x01u,0x67u,0x2bu,0xfeu,0xd7u,0xabu,0x76u,
    0xcau,0x82u,0xc9u,0x7du,0xfau,0x59u,0x47u,0xf0u,0xadu,0xd4u,0xa2u,0xafu,0x9cu,0xa4u,0x72u,0xc0u,
    0xb7u,0xfdu,0x93u,0x26u,0x36u,0x3fu,0xf7u,0xccu,0x34u,0xa5u,0xe5u,0xf1u,0x71u,0xd8u,0x31u,0x15u,
    0x04u,0xc7u,0x23u,0xc3u,0x18u,0x96u,0x05u,0x9au,0x07u,0x12u,0x80u,0xe2u,0xebu,0x27u,0xb2u,0x75u,
    0x09u,0x83u,0x2cu,0x1au,0x1bu,0x6eu,0x5au,0xa0u,0x52u,0x3bu,0xd6u,0xb3u,0x29u,0xe3u,0x2fu,0x84u,
    0x53u,0xd1u,0x00u,0xedu,0x20u,0xfcu,0xb1u,0x5bu,0x6au,0xcbu,0xbeu,0x39u,0x4au,0x4cu,0x58u,0xcfu,
    0xd0u,0xefu,0xaau,0xfbu,0x43u,0x4du,0x33u,0x85u,0x45u,0xf9u,0x02u,0x7fu,0x50u,0x3cu,0x9fu,0xa8u,
    0x51u,0xa3u,0x40u,0x8fu,0x92u,0x9du,0x38u,0xf5u,0xbcu,0xb6u,0xdau,0x21u,0x10u,0xffu,0xf3u,0xd2u,
    0xcdu,0x0cu,0x13u,0xecu,0x5fu,0x97u,0x44u,0x17u,0xc4u,0xa7u,0x7eu,0x3du,0x64u,0x5du,0x19u,0x73u,
    0x60u,0x81u,0x4fu,0xdcu,0x22u,0x2au,0x90u,0x88u,0x46u,0xeeu,0xb8u,0x14u,0xdeu,0x5eu,0x0bu,0xdbu,
    0xe0u,0x32u,0x3au,0x0au,0x49u,0x06u,0x24u,0x5cu,0xc2u,0xd3u,0xacu,0x62u,0x91u,0x95u,0xe4u,0x79u,
    0xe7u,0xc8u,0x37u,0x6du,0x8du,0xd5u,0x4eu,0xa9u,0x6cu,0x56u,0xf4u,0xeau,0x65u,0x7au,0xaeu,0x08u,
    0xbau,0x78u,0x25u,0x2eu,0x1cu,0xa6u,0xb4u,0xc6u,0xe8u,0xddu,0x74u,0x1fu,0x4bu,0xbdu,0x8bu,0x8au,
    0x70u,0x3eu,0xb5u,0x66u,0x48u,0x03u,0xf6u,0x0eu,0x61u,0x35u,0x57u,0xb9u,0x86u,0xc1u,0x1du,0x9eu,
    0xe1u,0xf8u,0x98u,0x11u,0x69u,0xd9u,0x8eu,0x94u,0x9bu,0x1eu,0x87u,0xe9u,0xceu,0x55u,0x28u,0xdfu,
    0x8cu,0xa1u,0x89u,0x0du,0xbfu,0xe6u,0x42u,0x68u,0x41u,0x99u,0x2du,0x0fu,0xb0u,0x54u,0xbbu,0x16u
};

constexpr uint8_t kAesInvSbox[256] = {
    0x52u,0x09u,0x6au,0xd5u,0x30u,0x36u,0xa5u,0x38u,0xbfu,0x40u,0xa3u,0x9eu,0x81u,0xf3u,0xd7u,0xfbu,
    0x7cu,0xe3u,0x39u,0x82u,0x9bu,0x2fu,0xffu,0x87u,0x34u,0x8eu,0x43u,0x44u,0xc4u,0xdeu,0xe9u,0xcbu,
    0x54u,0x7bu,0x94u,0x32u,0xa6u,0xc2u,0x23u,0x3du,0xeeu,0x4cu,0x95u,0x0bu,0x42u,0xfau,0xc3u,0x4eu,
    0x08u,0x2eu,0xa1u,0x66u,0x28u,0xd9u,0x24u,0xb2u,0x76u,0x5bu,0xa2u,0x49u,0x6du,0x8bu,0xd1u,0x25u,
    0x72u,0xf8u,0xf6u,0x64u,0x86u,0x68u,0x98u,0x16u,0xd4u,0xa4u,0x5cu,0xccu,0x5du,0x65u,0xb6u,0x92u,
    0x6cu,0x70u,0x48u,0x50u,0xfdu,0xedu,0xb9u,0xdau,0x5eu,0x15u,0x46u,0x57u,0xa7u,0x8du,0x9du,0x84u,
    0x90u,0xd8u,0xabu,0x00u,0x8cu,0xbcu,0xd3u,0x0au,0xf7u,0xe4u,0x58u,0x05u,0xb8u,0xb3u,0x45u,0x06u,
    0xd0u,0x2cu,0x1eu,0x8fu,0xcau,0x3fu,0x0fu,0x02u,0xc1u,0xafu,0xbdu,0x03u,0x01u,0x13u,0x8au,0x6bu,
    0x3au,0x91u,0x11u,0x41u,0x4fu,0x67u,0xdcu,0xeau,0x97u,0xf2u,0xcfu,0xceu,0xf0u,0xb4u,0xe6u,0x73u,
    0x96u,0xacu,0x74u,0x22u,0xe7u,0xadu,0x35u,0x85u,0xe2u,0xf9u,0x37u,0xe8u,0x1cu,0x75u,0xdfu,0x6eu,
    0x47u,0xf1u,0x1au,0x71u,0x1du,0x29u,0xc5u,0x89u,0x6fu,0xb7u,0x62u,0x0eu,0xaau,0x18u,0xbeu,0x1bu,
    0xfcu,0x56u,0x3eu,0x4bu,0xc6u,0xd2u,0x79u,0x20u,0x9au,0xdbu,0xc0u,0xfeu,0x78u,0xcdu,0x5au,0xf4u,
    0x1fu,0xddu,0xa8u,0x33u,0x88u,0x07u,0xc7u,0x31u,0xb1u,0x12u,0x10u,0x59u,0x27u,0x80u,0xecu,0x5fu,
    0x60u,0x51u,0x7fu,0xa9u,0x19u,0xb5u,0x4au,0x0du,0x2du,0xe5u,0x7au,0x9fu,0x93u,0xc9u,0x9cu,0xefu,
    0xa0u,0xe0u,0x3bu,0x4du,0xaeu,0x2au,0xf5u,0xb0u,0xc8u,0xebu,0xbbu,0x3cu,0x83u,0x53u,0x99u,0x61u,
    0x17u,0x2bu,0x04u,0x7eu,0xbau,0x77u,0xd6u,0x26u,0xe1u,0x69u,0x14u,0x63u,0x55u,0x21u,0x0cu,0x7du
};

constexpr uint8_t kAesRcon[11] = {
    0x00u, 0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u, 0x80u, 0x1bu, 0x36u
};

inline uint8_t aes_gf_mul(uint8_t a, uint8_t b) {
    uint8_t prod = 0u;
    for (int bit = 0; bit < 8; ++bit) {
        if ((b & 1u) != 0u) prod ^= a;
        const bool hi = (a & 0x80u) != 0u;
        a = static_cast<uint8_t>(a << 1);
        if (hi) a ^= 0x1bu;
        b = static_cast<uint8_t>(b >> 1);
    }
    return prod;
}

void aes128_expand_key(const uint8_t key[16], uint8_t round_keys[176]) {
    memcpy(round_keys, key, 16u);
    for (size_t word = 4u; word < 44u; ++word) {
        uint8_t temp[4] = {
            round_keys[(word - 1u) * 4u + 0u],
            round_keys[(word - 1u) * 4u + 1u],
            round_keys[(word - 1u) * 4u + 2u],
            round_keys[(word - 1u) * 4u + 3u]
        };
        if ((word % 4u) == 0u) {
            const uint8_t rot0 = temp[0];
            temp[0] = static_cast<uint8_t>(kAesSbox[temp[1]] ^ kAesRcon[word / 4u]);
            temp[1] = kAesSbox[temp[2]];
            temp[2] = kAesSbox[temp[3]];
            temp[3] = kAesSbox[rot0];
        }
        for (size_t b = 0u; b < 4u; ++b) {
            round_keys[word * 4u + b] = static_cast<uint8_t>(round_keys[(word - 4u) * 4u + b] ^ temp[b]);
        }
    }
}

inline void aes_add_round_key(uint8_t state[16], const uint8_t* rk) {
    for (size_t i = 0u; i < 16u; ++i) {
        state[i] ^= rk[i];
    }
}

inline void aes_sub_bytes(uint8_t state[16]) {
    for (size_t i = 0u; i < 16u; ++i) {
        state[i] = kAesSbox[state[i]];
    }
}

inline void aes_inv_sub_bytes(uint8_t state[16]) {
    for (size_t i = 0u; i < 16u; ++i) {
        state[i] = kAesInvSbox[state[i]];
    }
}

inline void aes_shift_rows(uint8_t s[16]) {
    uint8_t tmp = s[1];
    s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = tmp;

    tmp = s[2]; s[2] = s[10]; s[10] = tmp;
    tmp = s[6]; s[6] = s[14]; s[14] = tmp;

    tmp = s[15];
    s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = tmp;
}

inline void aes_inv_shift_rows(uint8_t s[16]) {
    uint8_t tmp = s[13];
    s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = tmp;

    tmp = s[2]; s[2] = s[10]; s[10] = tmp;
    tmp = s[6]; s[6] = s[14]; s[14] = tmp;

    tmp = s[3];
    s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = tmp;
}

inline void aes_mix_columns(uint8_t s[16]) {
    for (size_t col = 0u; col < 4u; ++col) {
        uint8_t* c = s + col * 4u;
        const uint8_t a0 = c[0], a1 = c[1], a2 = c[2], a3 = c[3];
        c[0] = static_cast<uint8_t>(aes_gf_mul(a0, 0x02u) ^ aes_gf_mul(a1, 0x03u) ^ a2 ^ a3);
        c[1] = static_cast<uint8_t>(a0 ^ aes_gf_mul(a1, 0x02u) ^ aes_gf_mul(a2, 0x03u) ^ a3);
        c[2] = static_cast<uint8_t>(a0 ^ a1 ^ aes_gf_mul(a2, 0x02u) ^ aes_gf_mul(a3, 0x03u));
        c[3] = static_cast<uint8_t>(aes_gf_mul(a0, 0x03u) ^ a1 ^ a2 ^ aes_gf_mul(a3, 0x02u));
    }
}

inline void aes_inv_mix_columns(uint8_t s[16]) {
    for (size_t col = 0u; col < 4u; ++col) {
        uint8_t* c = s + col * 4u;
        const uint8_t a0 = c[0], a1 = c[1], a2 = c[2], a3 = c[3];
        c[0] = static_cast<uint8_t>(aes_gf_mul(a0, 0x0eu) ^ aes_gf_mul(a1, 0x0bu) ^ aes_gf_mul(a2, 0x0du) ^ aes_gf_mul(a3, 0x09u));
        c[1] = static_cast<uint8_t>(aes_gf_mul(a0, 0x09u) ^ aes_gf_mul(a1, 0x0eu) ^ aes_gf_mul(a2, 0x0bu) ^ aes_gf_mul(a3, 0x0du));
        c[2] = static_cast<uint8_t>(aes_gf_mul(a0, 0x0du) ^ aes_gf_mul(a1, 0x09u) ^ aes_gf_mul(a2, 0x0eu) ^ aes_gf_mul(a3, 0x0bu));
        c[3] = static_cast<uint8_t>(aes_gf_mul(a0, 0x0bu) ^ aes_gf_mul(a1, 0x0du) ^ aes_gf_mul(a2, 0x09u) ^ aes_gf_mul(a3, 0x0eu));
    }
}

void aes128_encrypt_block(const uint8_t round_keys[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t state[16];
    memcpy(state, in, 16u);
    aes_add_round_key(state, round_keys);
    for (size_t round = 1u; round <= 9u; ++round) {
        aes_sub_bytes(state);
        aes_shift_rows(state);
        aes_mix_columns(state);
        aes_add_round_key(state, round_keys + round * 16u);
    }
    aes_sub_bytes(state);
    aes_shift_rows(state);
    aes_add_round_key(state, round_keys + 160u);
    memcpy(out, state, 16u);
}

void aes128_decrypt_block(const uint8_t round_keys[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t state[16];
    memcpy(state, in, 16u);
    aes_add_round_key(state, round_keys + 160u);
    for (size_t round = 9u; round >= 1u; --round) {
        aes_inv_shift_rows(state);
        aes_inv_sub_bytes(state);
        aes_add_round_key(state, round_keys + round * 16u);
        aes_inv_mix_columns(state);
    }
    aes_inv_shift_rows(state);
    aes_inv_sub_bytes(state);
    aes_add_round_key(state, round_keys);
    memcpy(out, state, 16u);
}

int32_t darwin_CCCrypt(
    uint32_t op,
    uint32_t alg,
    uint32_t options,
    const void* key,
    size_t keyLen,
    const void* iv,
    const void* dataIn,
    size_t dataInLen,
    void* dataOut,
    size_t dataOutAvail,
    size_t* dataOutMoved) {
    if (alg != kCCAlgorithmAES128) return kCCUnimplemented;
    if (op != kCCEncrypt && op != kCCDecrypt) return kCCParamError;
    if (!key || keyLen != kAes128KeyLen) return kCCParamError;
    if (dataInLen > 0u && !dataIn) return kCCParamError;

    const bool use_pkcs7 = (options & kCCOptionPKCS7Padding) != 0u;
    const bool use_ecb   = (options & kCCOptionECBMode) != 0u;

    uint8_t round_keys[176];
    aes128_expand_key(static_cast<const uint8_t*>(key), round_keys);

    uint8_t chain_iv[16]{};
    if (!use_ecb && iv) {
        memcpy(chain_iv, iv, kAesBlockSize);
    }

    const auto* in_bytes = static_cast<const uint8_t*>(dataIn);

    if (op == kCCEncrypt) {
        size_t total_len = dataInLen;
        uint8_t pad_val = 0u;
        if (use_pkcs7) {
            pad_val = static_cast<uint8_t>(kAesBlockSize - (dataInLen % kAesBlockSize));
            total_len = dataInLen + pad_val;
        } else {
            if ((dataInLen % kAesBlockSize) != 0u) return kCCAlignmentError;
        }

        if (dataOutMoved) *dataOutMoved = total_len;
        if (total_len > dataOutAvail || (total_len > 0u && !dataOut)) return kCCBufferTooSmall;
        if (total_len == 0u) return kCCSuccess;

        std::vector<uint8_t> padded(total_len);
        if (dataInLen > 0u) memcpy(padded.data(), in_bytes, dataInLen);
        if (use_pkcs7) {
            memset(padded.data() + dataInLen, pad_val, pad_val);
        }

        std::vector<uint8_t> out_buf(total_len);
        for (size_t off = 0u; off < total_len; off += kAesBlockSize) {
            uint8_t block_in[16];
            memcpy(block_in, padded.data() + off, kAesBlockSize);
            if (!use_ecb) {
                for (size_t i = 0u; i < kAesBlockSize; ++i) {
                    block_in[i] ^= chain_iv[i];
                }
            }
            aes128_encrypt_block(round_keys, block_in, out_buf.data() + off);
            if (!use_ecb) {
                memcpy(chain_iv, out_buf.data() + off, kAesBlockSize);
            }
        }

        memcpy(dataOut, out_buf.data(), total_len);
        return kCCSuccess;
    }

    // Decrypt
    if ((dataInLen % kAesBlockSize) != 0u) return kCCAlignmentError;
    if (use_pkcs7 && dataInLen == 0u) return kCCDecodeError;

    std::vector<uint8_t> plain(dataInLen);
    for (size_t off = 0u; off < dataInLen; off += kAesBlockSize) {
        const uint8_t* ct_block = in_bytes + off;
        uint8_t dec_block[16];
        aes128_decrypt_block(round_keys, ct_block, dec_block);
        if (!use_ecb) {
            for (size_t i = 0u; i < kAesBlockSize; ++i) {
                dec_block[i] ^= chain_iv[i];
            }
            memcpy(chain_iv, ct_block, kAesBlockSize);
        }
        memcpy(plain.data() + off, dec_block, kAesBlockSize);
    }

    size_t out_len = dataInLen;
    if (use_pkcs7) {
        const uint8_t pad_val = plain.back();
        if (pad_val == 0u || pad_val > kAesBlockSize || pad_val > plain.size()) {
            return kCCDecodeError;
        }
        for (size_t i = 0u; i < pad_val; ++i) {
            if (plain[plain.size() - 1u - i] != pad_val) {
                return kCCDecodeError;
            }
        }
        out_len = plain.size() - pad_val;
    }

    if (dataOutMoved) *dataOutMoved = out_len;
    if (out_len > dataOutAvail || (out_len > 0u && !dataOut)) return kCCBufferTooSmall;
    if (out_len > 0u) {
        memcpy(dataOut, plain.data(), out_len);
    }
    return kCCSuccess;
}

// ============================================================================
// 2. CommonCrypto RFC 2104 CCHmac (HMAC-SHA256 reusing CC_SHA256, + MD5)
// ============================================================================

constexpr uint32_t kCCHmacAlgMD5    = 1u;
constexpr uint32_t kCCHmacAlgSHA256 = 2u;

using DigestFn = uint8_t* (*)(const void*, uint32_t, uint8_t*);

void compute_hmac_generic(
    DigestFn digest_fn,
    size_t block_size,
    size_t digest_size,
    const void* key,
    size_t keyLen,
    const void* data,
    size_t dataLen,
    void* macOut) {
    if (!digest_fn || !macOut) return;

    std::vector<uint8_t> k0(block_size, 0u);
    if (key && keyLen > 0u) {
        if (keyLen > block_size) {
            digest_fn(key, static_cast<uint32_t>(keyLen), k0.data());
        } else {
            memcpy(k0.data(), key, keyLen);
        }
    }

    std::vector<uint8_t> inner(block_size + dataLen);
    for (size_t i = 0u; i < block_size; ++i) {
        inner[i] = static_cast<uint8_t>(k0[i] ^ 0x36u);
    }
    if (data && dataLen > 0u) {
        memcpy(inner.data() + block_size, data, dataLen);
    }

    std::vector<uint8_t> inner_digest(digest_size, 0u);
    digest_fn(inner.data(), static_cast<uint32_t>(inner.size()), inner_digest.data());

    std::vector<uint8_t> outer(block_size + digest_size);
    for (size_t i = 0u; i < block_size; ++i) {
        outer[i] = static_cast<uint8_t>(k0[i] ^ 0x5cu);
    }
    memcpy(outer.data() + block_size, inner_digest.data(), digest_size);

    digest_fn(outer.data(), static_cast<uint32_t>(outer.size()), static_cast<uint8_t*>(macOut));
}

void darwin_CCHmac(
    uint32_t alg,
    const void* key,
    size_t keyLen,
    const void* data,
    size_t dataLen,
    void* macOut) {
    if (!macOut) return;
    if (alg == kCCHmacAlgSHA256) {
        auto sha256_fn = reinterpret_cast<DigestFn>(bir_resolve_security_symbol("CC_SHA256"));
        compute_hmac_generic(sha256_fn, 64u, 32u, key, keyLen, data, dataLen, macOut);
        return;
    }
    if (alg == kCCHmacAlgMD5) {
        auto md5_fn = reinterpret_cast<DigestFn>(bir_resolve_security_symbol("CC_MD5"));
        compute_hmac_generic(md5_fn, 64u, 16u, key, keyLen, data, dataLen, macOut);
        return;
    }
}

// ============================================================================
// 3. libz.1.dylib Core C APIs (zlibVersion / crc32 / adler32 / uncompress)
// ============================================================================

constexpr int kZOk        = 0;
constexpr int kZStreamErr = -2;
constexpr int kZDataErr   = -3;
constexpr int kZBufErr    = -5;

constexpr std::array<uint32_t, 256> make_crc32_table() {
    std::array<uint32_t, 256> tbl{};
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            c = ((c & 1u) != 0u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }
    return tbl;
}

constexpr std::array<uint32_t, 256> kCrc32Table = make_crc32_table();

const char* darwin_zlibVersion() {
    return "1.2.12-bir";
}

unsigned long darwin_crc32(unsigned long crc, const uint8_t* buf, uint32_t len) {
    if (!buf) return 0ul;
    uint32_t c = static_cast<uint32_t>(crc) ^ 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        c = kCrc32Table[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
    }
    return static_cast<unsigned long>(c ^ 0xFFFFFFFFu);
}

unsigned long darwin_adler32(unsigned long adler, const uint8_t* buf, uint32_t len) {
    if (!buf) return 1ul;
    constexpr uint32_t kModAdler = 65521u;
    uint32_t s1 = static_cast<uint32_t>(adler & 0xFFFFu) % kModAdler;
    uint32_t s2 = static_cast<uint32_t>((adler >> 16) & 0xFFFFu) % kModAdler;
    for (uint32_t i = 0u; i < len; ++i) {
        s1 += buf[i];
        if (s1 >= kModAdler) s1 -= kModAdler;
        s2 += s1;
        if (s2 >= kModAdler) s2 -= kModAdler;
    }
    return static_cast<unsigned long>((s2 << 16) | s1);
}

int darwin_uncompress(uint8_t* dest, unsigned long* destLen, const uint8_t* src, unsigned long srcLen) {
    if (!dest || !destLen || !src) return kZStreamErr;
    // RFC 1950 zlib stream: 2-byte header (CMF, FLG) + deflate payload + 4-byte Adler32 trailer
    if (srcLen < 6ul) return kZDataErr;

    const uint8_t cmf = src[0];
    const uint8_t flg = src[1];
    const uint8_t cm = static_cast<uint8_t>(cmf & 0x0Fu);
    const uint8_t cinfo = static_cast<uint8_t>((cmf >> 4) & 0x0Fu);
    const uint32_t hdr_word = (static_cast<uint32_t>(cmf) << 8) | static_cast<uint32_t>(flg);
    const bool fdict = (flg & 0x20u) != 0u;

    if (cm != 8u || cinfo > 7u || (hdr_word % 31u) != 0u || fdict) {
        return kZDataErr;
    }

    const uint8_t* deflate_data = src + 2u;
    const size_t deflate_len = static_cast<size_t>(srcLen - 6ul);
    const size_t avail = static_cast<size_t>(*destLen);
    const size_t max_inflate = std::min<size_t>(std::max<size_t>(avail, 16u << 20), 128u << 20);

    std::vector<uint8_t> inflated;
    if (!inflate_raw_deflate(deflate_data, deflate_len, inflated, max_inflate)) {
        return kZDataErr;
    }

    const uint8_t* trailer = src + (srcLen - 4ul);
    const uint32_t expected_adler =
        (static_cast<uint32_t>(trailer[0]) << 24) |
        (static_cast<uint32_t>(trailer[1]) << 16) |
        (static_cast<uint32_t>(trailer[2]) << 8)  |
        static_cast<uint32_t>(trailer[3]);

    uint32_t actual_adler = 1u;
    if (!inflated.empty()) {
        actual_adler = static_cast<uint32_t>(
            darwin_adler32(1ul, inflated.data(), static_cast<uint32_t>(inflated.size())));
    }
    if (actual_adler != expected_adler) {
        return kZDataErr;
    }

    if (inflated.size() > avail) {
        return kZBufErr;
    }
    if (!inflated.empty()) {
        memcpy(dest, inflated.data(), inflated.size());
    }
    *destLen = static_cast<unsigned long>(inflated.size());
    return kZOk;
}

// ============================================================================
// 4. Foundation NSRegularExpression (POSIX <regex.h> REG_EXTENDED)
// ============================================================================

struct BirRange {
    uint64_t location;
    uint64_t length;
};

struct BirRegexObj {
    ObjcObject hdr;
    std::string pattern;
    uint64_t options = 0u;
    regex_t compiled{};
    bool valid = false;
};

ObjcClass* g_regex_cls = nullptr;

void* get_objc_class(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? fn(name) : nullptr;
}

void* make_nsstring_obj(const std::string& text) {
    auto* cls = static_cast<ObjcClass*>(get_objc_class("NSString"));
    if (cls) {
        auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
        if (o) {
            o->text = text;
            return o;
        }
    }
    auto* o = new BirStringObj();
    o->hdr.isa = cls;
    o->hdr.kind = 1u;
    o->text = text;
    return o;
}

void* imp_NSRegex_alloc(void* cls, const char*) {
    auto* rx = new BirRegexObj();
    rx->hdr.isa = static_cast<ObjcClass*>(cls ? cls : g_regex_cls);
    return rx;
}

void* imp_NSRegex_initWithPattern(void* self, const char*, void* ns_pattern, uint64_t options, void** out_error) {
    if (out_error) *out_error = nullptr;
    if (!self || !ns_pattern) return nullptr;
    const char* pat = nsstring_to_cstr(ns_pattern);
    if (!pat) return nullptr;

    auto* rx = static_cast<BirRegexObj*>(self);
    if (rx->valid) {
        regfree(&rx->compiled);
        rx->valid = false;
    }

    int cflags = REG_EXTENDED;
    if ((options & 1u) != 0u) cflags |= REG_ICASE;
    if ((options & 16u) != 0u) cflags |= REG_NEWLINE;

    rx->pattern = pat;
    rx->options = options;

    if (regcomp(&rx->compiled, rx->pattern.c_str(), cflags) != 0) {
        if (out_error) {
            if (void* err_cls = get_objc_class("NSError")) {
                if (void* imp = bir_objc_lookup_imp(err_cls, "errorWithDomain:code:userInfo:")) {
                    void* domain = make_nsstring_obj("NSCocoaErrorDomain");
                    *out_error = reinterpret_cast<void* (*)(void*, const char*, void*, int64_t, void*)>(imp)(
                        err_cls, "errorWithDomain:code:userInfo:", domain, 2048, nullptr);
                }
            }
        }
        return nullptr;
    }

    rx->valid = true;
    return rx;
}

void* imp_NSRegex_withPattern(void* cls, const char*, void* ns_pattern, uint64_t options, void** out_error) {
    if (out_error) *out_error = nullptr;
    if (!ns_pattern) return nullptr;
    auto* rx = static_cast<BirRegexObj*>(imp_NSRegex_alloc(cls, "alloc"));
    if (!imp_NSRegex_initWithPattern(rx, "initWithPattern:options:error:", ns_pattern, options, out_error)) {
        delete rx;
        return nullptr;
    }
    return rx;
}

uint64_t imp_NSRegex_numberOfMatches(void* self, const char*, void* ns_str, uint64_t match_options, BirRange range) {
    (void)match_options;
    if (!self || !ns_str) return 0u;
    auto* rx = static_cast<BirRegexObj*>(self);
    if (!rx->valid) return 0u;

    const char* raw = nsstring_to_cstr(ns_str);
    if (!raw) return 0u;

    const size_t full_len = strlen(raw);
    if (range.location > full_len) return 0u;

    const size_t start_pos = static_cast<size_t>(range.location);
    const size_t max_len = full_len - start_pos;
    const size_t sub_len = (range.length > max_len) ? max_len : static_cast<size_t>(range.length);

    std::string slice(raw + start_pos, sub_len);
    const char* base = slice.c_str();

    const bool anchors_match_lines = (rx->options & 16u) != 0u;
    const int eol_flag = (start_pos + sub_len < full_len &&
                          (!anchors_match_lines || raw[start_pos + sub_len] != '\n'))
                             ? REG_NOTEOL
                             : 0;
    int bol_flag = (start_pos > 0u && (!anchors_match_lines || raw[start_pos - 1u] != '\n'))
                       ? REG_NOTBOL
                       : 0;

    size_t offset = 0u;
    uint64_t count = 0u;

    while (offset <= slice.size()) {
        regmatch_t pm{};
        const int rc = regexec(&rx->compiled, base + offset, 1u, &pm, bol_flag | eol_flag);
        if (rc != 0) break;
        if (pm.rm_so < 0 || pm.rm_eo < pm.rm_so) break;
        ++count;
        if (pm.rm_eo == 0) {
            if (offset >= slice.size()) break;
            ++offset;
        } else {
            offset += static_cast<size_t>(pm.rm_eo);
        }
        bol_flag = (offset > 0u && (!anchors_match_lines || slice[offset - 1u] != '\n'))
                       ? REG_NOTBOL
                       : 0;
    }
    return count;
}

void* imp_NSRegex_pattern(void* self, const char*) {
    if (!self) return make_nsstring_obj("");
    return make_nsstring_obj(static_cast<BirRegexObj*>(self)->pattern);
}

void imp_NSRegex_dealloc(void* self, const char*) {
    if (!self) return;
    auto* rx = static_cast<BirRegexObj*>(self);
    if (rx->valid) {
        regfree(&rx->compiled);
        rx->valid = false;
    }
}

} // namespace

void register_regex_class() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    g_regex_cls = objc_register_builtin_class("NSRegularExpression", nsObj);
    objc_add_class_method(g_regex_cls, "alloc", reinterpret_cast<void*>(imp_NSRegex_alloc));
    objc_add_class_method(g_regex_cls, "regularExpressionWithPattern:options:error:",
                          reinterpret_cast<void*>(imp_NSRegex_withPattern));
    objc_add_instance_method(g_regex_cls, "initWithPattern:options:error:",
                             reinterpret_cast<void*>(imp_NSRegex_initWithPattern));
    objc_add_instance_method(g_regex_cls, "numberOfMatchesInString:options:range:",
                             reinterpret_cast<void*>(imp_NSRegex_numberOfMatches));
    objc_add_instance_method(g_regex_cls, "pattern", reinterpret_cast<void*>(imp_NSRegex_pattern));
    objc_add_instance_method(g_regex_cls, "dealloc", reinterpret_cast<void*>(imp_NSRegex_dealloc));
}

} // namespace bir

extern "C" void* bir_resolve_compression_crypto_symbol(const char* sym) {
    if (!sym) return nullptr;
    if (strcmp(sym, "CCCrypt") == 0) return reinterpret_cast<void*>(bir::darwin_CCCrypt);
    if (strcmp(sym, "CCHmac") == 0) return reinterpret_cast<void*>(bir::darwin_CCHmac);
    if (strcmp(sym, "zlibVersion") == 0) return reinterpret_cast<void*>(bir::darwin_zlibVersion);
    if (strcmp(sym, "crc32") == 0) return reinterpret_cast<void*>(bir::darwin_crc32);
    if (strcmp(sym, "adler32") == 0) return reinterpret_cast<void*>(bir::darwin_adler32);
    if (strcmp(sym, "uncompress") == 0) return reinterpret_cast<void*>(bir::darwin_uncompress);
    return nullptr;
}
