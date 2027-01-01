// M22 (Track A / CI Gate #6): Live Metal -> Vulkan 1.3 SPIR-V GPU End-to-End Test
// Verifies the full Objective-C Metal API -> embedded SPIR-V 1.0 VkShaderModule ->
// VkPipeline -> offscreen VkRenderPass -> Staging Buffer RGBA8 readback pipeline
// (targeting Mesa Lavapipe mesa-vulkan-swrast in Alpine ARM64 CI when BIR_REQUIRE_VULKAN=1).
#include "bir/objc.h"
#include "bir/runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "[m22_metal_vk] FAIL: %s\n", (msg));               \
            return 1;                                                          \
        }                                                                      \
    } while (0)

namespace {

struct TestMtlRegion {
    uint64_t ox = 0;
    uint64_t oy = 0;
    uint64_t oz = 0;
    uint64_t w = 0;
    uint64_t h = 0;
    uint64_t d = 1;
};

int abs_diff_u8(uint8_t a, uint8_t b) {
    return (a >= b) ? static_cast<int>(a - b) : static_cast<int>(b - a);
}

bool is_clear_color_rgba(const uint8_t* px) {
    // Expected clearColor = (0.06, 0.12, 0.25, 1.0) -> approx (15, 31, 64, 255)
    return abs_diff_u8(px[0], 15u) <= 2 &&
           abs_diff_u8(px[1], 31u) <= 2 &&
           abs_diff_u8(px[2], 64u) <= 2 &&
           px[3] == 255u;
}

} // namespace

int main() {
    const BirRuntimeConfig cfg{"metal_vk_ci", "", "/tmp/bir_m22_metal_vk", ""};
    bir_runtime_init(&cfg);

    // 1. Verify embedded SPIR-V 1.0 shader bytecode magic & size
    uint32_t spv_magic = 0u;
    const size_t spv_words = bir_metal_embedded_spirv_words(&spv_magic);
    CHECK(spv_magic == 0x07230203u && spv_words > 10u,
          "bir_metal_embedded_spirv_words returned valid SPIR-V 1.0 magic and word count");

    // 2. Resolve MTLCreateSystemDefaultDevice and objc_getClass
    auto create_dev = reinterpret_cast<void* (*)()>(
        bir_resolve_metal_symbol("MTLCreateSystemDefaultDevice"));
    CHECK(create_dev != nullptr, "bir_resolve_metal_symbol(MTLCreateSystemDefaultDevice)");

    auto get_cls = reinterpret_cast<void* (*)(const char*)>(
        bir_resolve_objc_symbol("objc_getClass"));
    CHECK(get_cls != nullptr, "bir_resolve_objc_symbol(objc_getClass)");

    void* device = create_dev();
    CHECK(device != nullptr, "MTLCreateSystemDefaultDevice() returned non-null device");

    // 3. Query -[MTLDevice name] and -[MTLDevice supportsVulkanHardware]
    auto dev_name_imp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(device, "name"));
    auto dev_vk_hw_imp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(device, "supportsVulkanHardware"));
    CHECK(dev_name_imp != nullptr && dev_vk_hw_imp != nullptr,
          "MTLDevice -name and -supportsVulkanHardware selectors registered");

    void* gpu_name_ns = dev_name_imp(device, "name");
    const char* gpu_name = bir::nsstring_to_cstr(gpu_name_ns);
    CHECK(gpu_name != nullptr && gpu_name[0] != '\0', "-[MTLDevice name] returned non-empty string");

    const int vk_hw = dev_vk_hw_imp(device, "supportsVulkanHardware");
    CHECK(vk_hw == 0 || vk_hw == 1, "-[MTLDevice supportsVulkanHardware] returns boolean");

    const char* req_vk_env = getenv("BIR_REQUIRE_VULKAN");
    const bool require_vulkan =
        (req_vk_env != nullptr && req_vk_env[0] != '\0' && strcmp(req_vk_env, "0") != 0);

    printf("[m22_metal_vk] device=%s supportsVulkanHardware=%d BIR_REQUIRE_VULKAN=%d\n",
           gpu_name, vk_hw, require_vulkan ? 1 : 0);

    if (require_vulkan) {
        CHECK(vk_hw == 1,
              "BIR_REQUIRE_VULKAN=1 requires -[MTLDevice supportsVulkanHardware] == 1");
    }

    // 4. Create command queue, default library, and shader functions
    auto new_queue_imp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(device, "newCommandQueue"));
    auto new_def_lib_imp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(device, "newDefaultLibrary"));
    auto new_tex_imp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(device, "newTextureWithDescriptor:"));
    auto new_pso_imp = reinterpret_cast<void* (*)(void*, const char*, void*, void**)>(
        bir_objc_lookup_imp(device, "newRenderPipelineStateWithDescriptor:error:"));
    CHECK(new_queue_imp && new_def_lib_imp && new_tex_imp && new_pso_imp,
          "MTLDevice factory selectors resolved");

    void* queue = new_queue_imp(device, "newCommandQueue");
    CHECK(queue != nullptr, "-[MTLDevice newCommandQueue]");

    void* library = new_def_lib_imp(device, "newDefaultLibrary");
    CHECK(library != nullptr, "-[MTLDevice newDefaultLibrary]");

    void* nsstring_cls = get_cls("NSString");
    CHECK(nsstring_cls != nullptr, "NSString class registered");
    auto str_utf8_imp = reinterpret_cast<void* (*)(void*, const char*, const char*)>(
        bir_objc_lookup_imp(nsstring_cls, "stringWithUTF8String:"));
    CHECK(str_utf8_imp != nullptr, "+[NSString stringWithUTF8String:] resolved");

    auto new_fn_imp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(library, "newFunctionWithName:"));
    CHECK(new_fn_imp != nullptr, "-[MTLLibrary newFunctionWithName:] resolved");

    void* vert_name = str_utf8_imp(nsstring_cls, "stringWithUTF8String:", "vertex_main");
    void* frag_name = str_utf8_imp(nsstring_cls, "stringWithUTF8String:", "fragment_main");
    void* vert_fn = new_fn_imp(library, "newFunctionWithName:", vert_name);
    void* frag_fn = new_fn_imp(library, "newFunctionWithName:", frag_name);
    CHECK(vert_fn != nullptr && frag_fn != nullptr,
          "-[MTLLibrary newFunctionWithName:] resolved vertex_main & fragment_main");

    // 5. Build MTLRenderPipelineDescriptor and MTLRenderPipelineState
    void* pipe_desc_cls = get_cls("MTLRenderPipelineDescriptor");
    CHECK(pipe_desc_cls != nullptr, "MTLRenderPipelineDescriptor class registered");
    auto pipe_desc_new = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(pipe_desc_cls, "new"));
    CHECK(pipe_desc_new != nullptr, "+[MTLRenderPipelineDescriptor new] resolved");

    void* pipe_desc = pipe_desc_new(pipe_desc_cls, "new");
    CHECK(pipe_desc != nullptr, "MTLRenderPipelineDescriptor allocated");

    auto set_vfn_imp = reinterpret_cast<void (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(pipe_desc, "setVertexFunction:"));
    auto set_ffn_imp = reinterpret_cast<void (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(pipe_desc, "setFragmentFunction:"));
    auto set_pfmt_imp = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
        bir_objc_lookup_imp(pipe_desc, "setColorAttachmentPixelFormat:"));
    CHECK(set_vfn_imp && set_ffn_imp && set_pfmt_imp,
          "MTLRenderPipelineDescriptor setters resolved");

    constexpr uint64_t kMtlPixelFormatRGBA8Unorm = 70u;
    set_vfn_imp(pipe_desc, "setVertexFunction:", vert_fn);
    set_ffn_imp(pipe_desc, "setFragmentFunction:", frag_fn);
    set_pfmt_imp(pipe_desc, "setColorAttachmentPixelFormat:", kMtlPixelFormatRGBA8Unorm);

    void* pso_err = nullptr;
    void* pso = new_pso_imp(device, "newRenderPipelineStateWithDescriptor:error:", pipe_desc, &pso_err);
    CHECK(pso != nullptr && pso_err == nullptr,
          "-[MTLDevice newRenderPipelineStateWithDescriptor:error:] succeeded");

    // 6. Create 64x64 RGBA8Unorm MTLTexture
    constexpr uint64_t kWidth = 64u;
    constexpr uint64_t kHeight = 64u;
    void* tex_desc_cls = get_cls("MTLTextureDescriptor");
    CHECK(tex_desc_cls != nullptr, "MTLTextureDescriptor class registered");
    auto tex_desc_2d_imp =
        reinterpret_cast<void* (*)(void*, const char*, uint64_t, uint64_t, uint64_t, int)>(
            bir_objc_lookup_imp(tex_desc_cls,
                                "texture2DDescriptorWithPixelFormat:width:height:mipmapped:"));
    CHECK(tex_desc_2d_imp != nullptr,
          "+[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:width:height:mipmapped:] resolved");

    void* tex_desc = tex_desc_2d_imp(
        tex_desc_cls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
        kMtlPixelFormatRGBA8Unorm, kWidth, kHeight, 0);
    CHECK(tex_desc != nullptr, "MTLTextureDescriptor created");

    void* texture = new_tex_imp(device, "newTextureWithDescriptor:", tex_desc);
    CHECK(texture != nullptr, "-[MTLDevice newTextureWithDescriptor:] created 64x64 texture");

    auto tex_w_imp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
        bir_objc_lookup_imp(texture, "width"));
    auto tex_h_imp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
        bir_objc_lookup_imp(texture, "height"));
    CHECK(tex_w_imp && tex_h_imp &&
              tex_w_imp(texture, "width") == kWidth &&
              tex_h_imp(texture, "height") == kHeight,
          "MTLTexture dimensions verified 64x64");

    // 7. Create MTLRenderPassDescriptor with clearColor = (0.06, 0.12, 0.25, 1.0)
    void* rpd_cls = get_cls("MTLRenderPassDescriptor");
    CHECK(rpd_cls != nullptr, "MTLRenderPassDescriptor class registered");
    auto rpd_new_imp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(rpd_cls, "renderPassDescriptor"));
    CHECK(rpd_new_imp != nullptr, "+[MTLRenderPassDescriptor renderPassDescriptor] resolved");

    void* rpd = rpd_new_imp(rpd_cls, "renderPassDescriptor");
    CHECK(rpd != nullptr, "MTLRenderPassDescriptor allocated");

    auto rpd_set_tex_imp = reinterpret_cast<void (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(rpd, "setColorAttachmentTexture:"));
    auto rpd_set_clr_imp =
        reinterpret_cast<void (*)(void*, const char*, double, double, double, double)>(
            bir_objc_lookup_imp(rpd, "setClearColorRed:green:blue:alpha:"));
    CHECK(rpd_set_tex_imp && rpd_set_clr_imp,
          "MTLRenderPassDescriptor color attachment & clearColor setters resolved");

    rpd_set_tex_imp(rpd, "setColorAttachmentTexture:", texture);
    rpd_set_clr_imp(rpd, "setClearColorRed:green:blue:alpha:", 0.06, 0.12, 0.25, 1.0);

    // 8. Encode command buffer -> bind pipeline -> draw 3 vertices -> endEncoding -> commit
    auto cmd_buf_imp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(queue, "commandBuffer"));
    CHECK(cmd_buf_imp != nullptr, "-[MTLCommandQueue commandBuffer] resolved");

    void* cmd_buf = cmd_buf_imp(queue, "commandBuffer");
    CHECK(cmd_buf != nullptr, "MTLCommandBuffer created");

    auto render_enc_imp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(cmd_buf, "renderCommandEncoderWithDescriptor:"));
    auto commit_imp = reinterpret_cast<void (*)(void*, const char*)>(
        bir_objc_lookup_imp(cmd_buf, "commit"));
    auto exec_vk_imp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(cmd_buf, "executedOnVulkan"));
    auto cb_vk_pipe_imp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(cmd_buf, "vulkanPipelineUsed"));
    CHECK(render_enc_imp && commit_imp && exec_vk_imp && cb_vk_pipe_imp,
          "MTLCommandBuffer selectors resolved");

    void* encoder = render_enc_imp(cmd_buf, "renderCommandEncoderWithDescriptor:", rpd);
    CHECK(encoder != nullptr, "-[MTLCommandBuffer renderCommandEncoderWithDescriptor:] created encoder");

    auto set_pso_imp = reinterpret_cast<void (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(encoder, "setRenderPipelineState:"));
    auto draw_imp = reinterpret_cast<void (*)(void*, const char*, uint64_t, uint64_t, uint64_t)>(
        bir_objc_lookup_imp(encoder, "drawPrimitives:vertexStart:vertexCount:"));
    auto end_enc_imp = reinterpret_cast<void (*)(void*, const char*)>(
        bir_objc_lookup_imp(encoder, "endEncoding"));
    auto enc_vk_pipe_imp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(encoder, "vulkanPipelineUsed"));
    CHECK(set_pso_imp && draw_imp && end_enc_imp && enc_vk_pipe_imp,
          "MTLRenderCommandEncoder selectors resolved");

    constexpr uint64_t kMtlPrimitiveTypeTriangle = 3u;
    set_pso_imp(encoder, "setRenderPipelineState:", pso);
    draw_imp(encoder, "drawPrimitives:vertexStart:vertexCount:", kMtlPrimitiveTypeTriangle, 0u, 3u);
    end_enc_imp(encoder, "endEncoding");
    commit_imp(cmd_buf, "commit");

    // 9. Verify Vulkan execution & graphics pipeline flags
    const int executed_on_vk = exec_vk_imp(cmd_buf, "executedOnVulkan");
    const int cmd_vk_pipe = cb_vk_pipe_imp(cmd_buf, "vulkanPipelineUsed");
    const int enc_vk_pipe = enc_vk_pipe_imp(encoder, "vulkanPipelineUsed");

    CHECK((executed_on_vk == 0 || executed_on_vk == 1) &&
              (cmd_vk_pipe == 0 || cmd_vk_pipe == 1) &&
              cmd_vk_pipe == enc_vk_pipe,
          "executedOnVulkan and vulkanPipelineUsed report consistent boolean flags");

    if (require_vulkan) {
        CHECK(executed_on_vk == 1,
              "BIR_REQUIRE_VULKAN=1 requires -[MTLCommandBuffer executedOnVulkan] == 1");
        CHECK(cmd_vk_pipe == 1 && enc_vk_pipe == 1,
              "BIR_REQUIRE_VULKAN=1 requires -[MTLCommandBuffer vulkanPipelineUsed] == 1");
    } else if (vk_hw == 0) {
        CHECK(executed_on_vk == 0 && cmd_vk_pipe == 0,
              "without Vulkan ICD, executedOnVulkan and vulkanPipelineUsed remain 0");
    } else if (cmd_vk_pipe == 1) {
        CHECK(executed_on_vk == 1, "vulkanPipelineUsed == 1 implies executedOnVulkan == 1");
    }

    // 10. Read back RGBA8 texture pixels via BOTH -pixelData and -getBytes:...
    auto pixel_data_imp = reinterpret_cast<uint8_t* (*)(void*, const char*)>(
        bir_objc_lookup_imp(texture, "pixelData"));
    auto get_bytes_imp =
        reinterpret_cast<void (*)(void*, const char*, void*, uint64_t, const TestMtlRegion*, uint64_t)>(
            bir_objc_lookup_imp(texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:"));
    CHECK(pixel_data_imp && get_bytes_imp, "MTLTexture -pixelData and -getBytes:... resolved");

    const uint8_t* raw_px = pixel_data_imp(texture, "pixelData");
    CHECK(raw_px != nullptr, "-[MTLTexture pixelData] returned non-null buffer");

    const size_t total_bytes = static_cast<size_t>(kWidth * kHeight * 4u);
    std::vector<uint8_t> readback(total_bytes, 0u);
    const TestMtlRegion full_region{0u, 0u, 0u, kWidth, kHeight, 1u};
    get_bytes_imp(texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:",
                  readback.data(), kWidth * 4u, &full_region, 0u);
    CHECK(memcmp(raw_px, readback.data(), total_bytes) == 0,
          "-[MTLTexture getBytes:...] matches -[MTLTexture pixelData] byte-for-byte");

    // 11. Verify corner clear color (approx R=15, G=31, B=64, A=255)
    const uint8_t* corner_tl = readback.data();
    const uint8_t* corner_tr = readback.data() + (kWidth - 1u) * 4u;
    const uint8_t* corner_bl = readback.data() + ((kHeight - 1u) * kWidth) * 4u;
    const uint8_t* corner_br = readback.data() + ((kHeight - 1u) * kWidth + (kWidth - 1u)) * 4u;
    CHECK(is_clear_color_rgba(corner_tl) &&
              is_clear_color_rgba(corner_tr) &&
              is_clear_color_rgba(corner_bl) &&
              is_clear_color_rgba(corner_br),
          "all 4 corners match clearColor (0.06, 0.12, 0.25, 1.0) ~= RGBA(15, 31, 64, 255)");

    // 12. Verify center SPIR-V shaded triangle pixel differs clearly from background clear color
    const uint8_t* center = readback.data() + ((kHeight / 2u) * kWidth + (kWidth / 2u)) * 4u;
    const int center_diff = abs_diff_u8(center[0], corner_tl[0]) +
                            abs_diff_u8(center[1], corner_tl[1]) +
                            abs_diff_u8(center[2], corner_tl[2]);
    CHECK(center[3] == 255u && center_diff >= 80 && center[0] > 80u,
          "center (32,32) GPU-shaded SPIR-V triangle pixel differs strongly from clear color");

    size_t shaded_pixels = 0u;
    for (size_t i = 0u; i + 3u < total_bytes; i += 4u) {
        const int diff = abs_diff_u8(readback[i + 0u], corner_tl[0]) +
                         abs_diff_u8(readback[i + 1u], corner_tl[1]) +
                         abs_diff_u8(readback[i + 2u], corner_tl[2]);
        if (diff >= 30) {
            ++shaded_pixels;
        }
    }
    CHECK(shaded_pixels >= 500u,
          "rendered SPIR-V triangle covers >= 500 distinct shaded pixels inside 64x64 target");

    printf("[m22_metal_vk] LIVE METAL -> VULKAN 1.3 SPIR-V GPU PIPELINE VERIFIED! "
           "gpu=%s vk_hw=%d exec_vk=%d vk_pipe=%d spirv_words=%zu shaded_px=%zu "
           "corner=(%u,%u,%u,%u) center=(%u,%u,%u,%u)\n",
           gpu_name, vk_hw, executed_on_vk, cmd_vk_pipe, spv_words, shaded_pixels,
           static_cast<unsigned>(corner_tl[0]), static_cast<unsigned>(corner_tl[1]),
           static_cast<unsigned>(corner_tl[2]), static_cast<unsigned>(corner_tl[3]),
           static_cast<unsigned>(center[0]), static_cast<unsigned>(center[1]),
           static_cast<unsigned>(center[2]), static_cast<unsigned>(center[3]));
    return 0;
}
