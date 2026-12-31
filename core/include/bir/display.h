// 宿主与 iOS Wine 运行时共享的唯一显示/音频/焦点协议 ABI（纯 C 头文件）
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BIR_DISP_ABI_VERSION 1u
#define BIR_DISP_MAX_LAYERS  12u
#define BIR_USAGE_GPU_DIRECT (1ull << 62)

enum BirDispOp {
    BIR_OP_DISPLAY = 1,
    BIR_OP_HELLO   = 2,
    BIR_OP_ALLOC   = 3,
    BIR_OP_FREE    = 4,
    BIR_OP_SHOW    = 5,
    BIR_OP_DONE    = 6,
    BIR_OP_VSYNC   = 7,
    BIR_OP_AUDIO   = 8,
    BIR_OP_FOCUS   = 9,
};

enum BirPixFmt {
    BIR_FMT_RGBA8888 = 1,
    BIR_FMT_RGBX8888 = 2,
    BIR_FMT_BGRA8888 = 3,
};

struct BirDispLayer {
    uint64_t buffer_id;
    int32_t  dst[4];
    int32_t  crop[4];
    uint32_t transform;
    uint32_t blend;
    float    alpha;
    int32_t  fence_idx;
    uint32_t solid_argb;
    uint32_t pad;
};

struct BirDispMsg {
    uint32_t abi_version;
    uint32_t op;
    uint64_t seq;
    uint64_t buffer_id;
    uint64_t usage;
    uint64_t byte_size;
    int32_t  width;
    int32_t  height;
    uint32_t fmt;
    uint32_t stride;
    int32_t  refresh_hz;
    int32_t  dpi;
    uint32_t layer_count;
    uint32_t pad;
    struct BirDispLayer layers[BIR_DISP_MAX_LAYERS];
};

#define BIR_DISP_HEAD_SIZE offsetof(struct BirDispMsg, layers)

static inline uint32_t bir_row_stride(uint32_t row_bytes) {
    return (row_bytes + 255u) & ~255u;
}

#ifdef __cplusplus
}
#endif
