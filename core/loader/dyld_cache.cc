// 可选用户自备 iOS `dyld_shared_cache` 头部、映射段表与内嵌系统 dylib 映像列表索引器（纯 C++20）
#include "bir/macho.h"

#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>

namespace bir {

DyldCacheIndex parse_dyld_shared_cache_index(const uint8_t* data, size_t size) {
    DyldCacheIndex idx{};
    if (!data || size < 0x30 || memcmp(data, "dyld_v1", 7) != 0) return idx;

    // 1. 提取架构字符串 ("arm64" / "arm64e")
    size_t s = 7;
    while (s < 16 && data[s] == ' ') s++;
    size_t e = s;
    while (e < 16 && data[e] != '\0' && data[e] != ' ') e++;
    idx.arch.assign(reinterpret_cast<const char*>(data + s), e - s);

    // 2. 读取标准 dyld_cache_header 核心字段（0x10..0x24）
    uint32_t mapping_off = 0, mapping_cnt = 0, images_off_old = 0, images_cnt_old = 0;
    memcpy(&mapping_off, data + 0x10, 4);
    memcpy(&mapping_cnt, data + 0x14, 4);
    memcpy(&images_off_old, data + 0x18, 4);
    memcpy(&images_cnt_old, data + 0x1C, 4);

    if (mapping_cnt <= 32 && (uint64_t)mapping_off + (uint64_t)mapping_cnt * sizeof(DyldCacheMappingInfo) <= size) {
        idx.mappings.resize(mapping_cnt);
        memcpy(idx.mappings.data(), data + mapping_off, mapping_cnt * sizeof(DyldCacheMappingInfo));
    }

    // 兼容 iOS 16+ 新字段 imagesOffset(0x1C0)/imagesCount(0x1C4) 与经典 imagesOffsetOld(0x18)/imagesCountOld(0x1C)
    uint32_t img_off = images_off_old, img_cnt = images_cnt_old;
    if (img_cnt == 0 && size >= 0x1C8) {
        memcpy(&img_off, data + 0x1C0, 4);
        memcpy(&img_cnt, data + 0x1C4, 4);
    }

    struct RawImageInfo { uint64_t address, modTime, inode; uint32_t pathFileOffset, pad; };
    if (img_cnt > 0 && img_cnt <= 16384 && (uint64_t)img_off + (uint64_t)img_cnt * sizeof(RawImageInfo) <= size) {
        idx.images.reserve(img_cnt);
        for (uint32_t i = 0; i < img_cnt; i++) {
            RawImageInfo ri{};
            memcpy(&ri, data + img_off + i * sizeof(RawImageInfo), sizeof(ri));
            if (ri.pathFileOffset < size) {
                const char* ps = reinterpret_cast<const char*>(data + ri.pathFileOffset);
                idx.images.push_back({ri.address, std::string(ps, strnlen(ps, size - ri.pathFileOffset))});
            }
        }
    }

    idx.ok = !idx.arch.empty();
    return idx;
}

} // namespace bir
