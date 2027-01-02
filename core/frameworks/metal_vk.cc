// Metal -> Vulkan 1.3 洁净室命令编码与硬件 GPU 探测桥接：
// 运行时动态加载宿主 libvulkan.so (Adreno / Mali / Lavapipe)，通过零头文件 Vulkan 1.0/1.3 ABI
// 探测物理 GPU、内嵌 SPIR-V 1.0 Vertex/Fragment 着色器字节码、创建真实 VkDevice +
// VkShaderModule + VkPipeline + 离屏 VkRenderPass + Staging Buffer 回读，
// 无 Vulkan ICD 或图形队列时平滑回落至洁净室软渲染设备。
#include "bir/diag.h"
#include "bir/objc.h"

#include <algorithm>
#include <cmath>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>
#include <vector>

namespace bir {

struct BirMtlRegion {
    uint64_t ox = 0, oy = 0, oz = 0;
    uint64_t w = 0, h = 0, d = 1;
};

struct BirMtlBufferObj { ObjcObject hdr; std::vector<uint8_t> storage; };
struct BirMtlTexDescObj {
    ObjcObject hdr;
    uint64_t pixel_format = 70; // MTLPixelFormatRGBA8Unorm
    uint64_t width = 1;
    uint64_t height = 1;
    bool mipmapped = false;
};
struct BirMtlTextureObj {
    ObjcObject hdr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pixel_format = 70;
    std::vector<uint8_t> rgba;
};
struct BirMtlRenderPassDescObj {
    ObjcObject hdr;
    BirMtlTextureObj* color_texture = nullptr;
    double clear_r = 0.0;
    double clear_g = 0.0;
    double clear_b = 0.0;
    double clear_a = 1.0;
};
struct VkDrawVert {
    float x = 0.f, y = 0.f;
    float r = 1.f, g = 1.f, b = 1.f, a = 1.f;
};
struct BirMtlCmdBufObj {
    ObjcObject hdr;
    uint32_t draw_calls = 0;
    bool committed = false;
    bool executed_on_vulkan = false;
    bool vulkan_pipeline_used = false;
};
struct BirMtlFunctionObj {
    ObjcObject hdr;
    std::string name;
    uint64_t function_type = 0; // 1=vertex, 2=fragment, 3=kernel
    std::string source;
};
struct BirMtlLibraryObj {
    ObjcObject hdr;
    std::string source;
    bool is_default = false;
    std::vector<std::pair<std::string, uint64_t>> functions;
};
struct BirMtlColorAttachDescObj {
    ObjcObject hdr;
    uint64_t pixel_format = 70; // MTLPixelFormatRGBA8Unorm
    bool blending_enabled = false;
};
struct BirMtlColorAttachArrayObj {
    ObjcObject hdr;
    BirMtlColorAttachDescObj* slots[8]{};
};
struct BirMtlPipelineDescObj {
    ObjcObject hdr;
    BirMtlFunctionObj* vertex_fn = nullptr;
    BirMtlFunctionObj* fragment_fn = nullptr;
    BirMtlColorAttachArrayObj* color_attachments = nullptr;
    std::string label;
};
struct BirMtlPipelineStateObj {
    ObjcObject hdr;
    BirMtlFunctionObj* vertex_fn = nullptr;
    BirMtlFunctionObj* fragment_fn = nullptr;
    uint64_t color_pixel_format = 70;
    bool blending_enabled = false;
    std::string label;
};
struct BirMtlEncoderObj {
    ObjcObject hdr;
    BirMtlCmdBufObj* parent = nullptr;
    BirMtlPipelineStateObj* pipeline_state = nullptr;
    void* vertex_bufs[8]{};
    uint64_t vertex_offsets[8]{};
    std::vector<uint8_t> vertex_inline_bytes[8];
    void* fragment_bufs[8]{};
    uint64_t fragment_offsets[8]{};
    std::vector<uint8_t> fragment_inline_bytes[8];
    BirMtlTextureObj* color_target = nullptr;
    float clear_r = 0.f;
    float clear_g = 0.f;
    float clear_b = 0.f;
    float clear_a = 1.f;
    std::vector<VkDrawVert> pending_vk_verts;
    bool pending_alpha_blend = false;
    bool vulkan_pipeline_used = false;
    bool ended = false;
};

constexpr uint32_t spv_op(uint16_t word_count, uint16_t opcode) {
    return (static_cast<uint32_t>(word_count) << 16) | static_cast<uint32_t>(opcode);
}

// 内嵌 SPIR-V 1.0 Vertex Shader（严格遵循 Khronos SPIR-V 1.0 规范）：
// layout(location = 0) in vec2 inPos;
// layout(location = 1) in vec4 inColor;
// layout(location = 0) out vec4 outColor;
// void main() { gl_Position = vec4(inPos.x, inPos.y, 0.0, 1.0); outColor = inColor; }
constexpr uint32_t kEmbeddedVertSpv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 27u, 0x00000000u,
    spv_op(2, 17), 1u,                                                   // OpCapability Shader
    spv_op(3, 14), 0u, 1u,                                               // OpMemoryModel Logical GLSL450
    spv_op(9, 15), 0u, 19u, 0x6E69616Du, 0x00000000u, 8u, 12u, 14u, 16u, // OpEntryPoint Vertex %19 "main" ...
    spv_op(5, 72), 6u, 0u, 11u, 0u,                                      // OpMemberDecorate %6 0 BuiltIn Position
    spv_op(3, 71), 6u, 2u,                                               // OpDecorate %6 Block
    spv_op(4, 71), 12u, 30u, 0u,                                         // OpDecorate %12 Location 0
    spv_op(4, 71), 14u, 30u, 1u,                                         // OpDecorate %14 Location 1
    spv_op(4, 71), 16u, 30u, 0u,                                         // OpDecorate %16 Location 0
    spv_op(2, 19), 1u,                                                   // %1 = OpTypeVoid
    spv_op(3, 33), 2u, 1u,                                               // %2 = OpTypeFunction %1
    spv_op(3, 22), 3u, 32u,                                              // %3 = OpTypeFloat 32
    spv_op(4, 23), 4u, 3u, 2u,                                           // %4 = OpTypeVector %3 2
    spv_op(4, 23), 5u, 3u, 4u,                                           // %5 = OpTypeVector %3 4
    spv_op(3, 30), 6u, 5u,                                               // %6 = OpTypeStruct %5
    spv_op(4, 32), 7u, 3u, 6u,                                           // %7 = OpTypePointer Output %6
    spv_op(4, 59), 7u, 8u, 3u,                                           // %8 = OpVariable %7 Output
    spv_op(4, 21), 9u, 32u, 1u,                                          // %9 = OpTypeInt 32 1
    spv_op(4, 43), 9u, 10u, 0u,                                          // %10 = OpConstant %9 0
    spv_op(4, 32), 11u, 1u, 4u,                                          // %11 = OpTypePointer Input %4
    spv_op(4, 59), 11u, 12u, 1u,                                         // %12 = OpVariable %11 Input
    spv_op(4, 32), 13u, 1u, 5u,                                          // %13 = OpTypePointer Input %5
    spv_op(4, 59), 13u, 14u, 1u,                                         // %14 = OpVariable %13 Input
    spv_op(4, 32), 15u, 3u, 5u,                                          // %15 = OpTypePointer Output %5
    spv_op(4, 59), 15u, 16u, 3u,                                         // %16 = OpVariable %15 Output
    spv_op(4, 43), 3u, 17u, 0x00000000u,                                 // %17 = OpConstant %3 0.0f
    spv_op(4, 43), 3u, 18u, 0x3F800000u,                                 // %18 = OpConstant %3 1.0f
    spv_op(5, 54), 1u, 19u, 0u, 2u,                                      // %19 = OpFunction %1 None %2
    spv_op(2, 248), 20u,                                                 // %20 = OpLabel
    spv_op(4, 61), 4u, 21u, 12u,                                         // %21 = OpLoad %4 %12
    spv_op(5, 81), 3u, 22u, 21u, 0u,                                     // %22 = OpCompositeExtract %3 %21 0
    spv_op(5, 81), 3u, 23u, 21u, 1u,                                     // %23 = OpCompositeExtract %3 %21 1
    spv_op(7, 80), 5u, 24u, 22u, 23u, 17u, 18u,                          // %24 = OpCompositeConstruct %5 ...
    spv_op(5, 65), 15u, 25u, 8u, 10u,                                    // %25 = OpAccessChain %15 %8 %10
    spv_op(3, 62), 25u, 24u,                                             // OpStore %25 %24
    spv_op(4, 61), 5u, 26u, 14u,                                         // %26 = OpLoad %5 %14
    spv_op(3, 62), 16u, 26u,                                             // OpStore %16 %26
    spv_op(1, 253),                                                      // OpReturn
    spv_op(1, 56),                                                       // OpFunctionEnd
};

// 内嵌 SPIR-V 1.0 Fragment Shader（严格遵循 Khronos SPIR-V 1.0 规范）：
// layout(location = 0) in vec4 inColor;
// layout(location = 0) out vec4 fragColor;
// void main() { fragColor = inColor; }
constexpr uint32_t kEmbeddedFragSpv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 12u, 0x00000000u,
    spv_op(2, 17), 1u,                                                   // OpCapability Shader
    spv_op(3, 14), 0u, 1u,                                               // OpMemoryModel Logical GLSL450
    spv_op(7, 15), 4u, 9u, 0x6E69616Du, 0x00000000u, 6u, 8u,             // OpEntryPoint Fragment %9 "main" %6 %8
    spv_op(3, 16), 9u, 7u,                                               // OpExecutionMode %9 OriginUpperLeft
    spv_op(4, 71), 6u, 30u, 0u,                                          // OpDecorate %6 Location 0
    spv_op(4, 71), 8u, 30u, 0u,                                          // OpDecorate %8 Location 0
    spv_op(2, 19), 1u,                                                   // %1 = OpTypeVoid
    spv_op(3, 33), 2u, 1u,                                               // %2 = OpTypeFunction %1
    spv_op(3, 22), 3u, 32u,                                              // %3 = OpTypeFloat 32
    spv_op(4, 23), 4u, 3u, 4u,                                           // %4 = OpTypeVector %3 4
    spv_op(4, 32), 5u, 1u, 4u,                                           // %5 = OpTypePointer Input %4
    spv_op(4, 59), 5u, 6u, 1u,                                           // %6 = OpVariable %5 Input
    spv_op(4, 32), 7u, 3u, 4u,                                           // %7 = OpTypePointer Output %4
    spv_op(4, 59), 7u, 8u, 3u,                                           // %8 = OpVariable %7 Output
    spv_op(5, 54), 1u, 9u, 0u, 2u,                                       // %9 = OpFunction %1 None %2
    spv_op(2, 248), 10u,                                                 // %10 = OpLabel
    spv_op(4, 61), 4u, 11u, 6u,                                          // %11 = OpLoad %4 %6
    spv_op(3, 62), 8u, 11u,                                              // OpStore %8 %11
    spv_op(1, 253),                                                      // OpReturn
    spv_op(1, 56),                                                       // OpFunctionEnd
};

namespace {

ObjcClass* g_mtl_dev_cls = nullptr;
ObjcClass* g_mtl_queue_cls = nullptr;
ObjcClass* g_mtl_buf_cls = nullptr;
ObjcClass* g_mtl_tex_desc_cls = nullptr;
ObjcClass* g_mtl_tex_cls = nullptr;
ObjcClass* g_mtl_rpd_cls = nullptr;
ObjcClass* g_mtl_lib_cls = nullptr;
ObjcClass* g_mtl_fn_cls = nullptr;
ObjcClass* g_mtl_color_att_cls = nullptr;
ObjcClass* g_mtl_color_att_arr_cls = nullptr;
ObjcClass* g_mtl_pipe_desc_cls = nullptr;
ObjcClass* g_mtl_pipe_state_cls = nullptr;
ObjcClass* g_mtl_cmdbuf_cls = nullptr;
ObjcClass* g_mtl_enc_cls = nullptr;

bool g_vk_probed = false;
bool g_vk_hw_supported = false;
bool g_vk_has_graphics_queue = false;
void* g_vk_so = nullptr;
std::string g_gpu_name = "Berry Clean-room Software GPU";

// ============================================================================
// 零头文件最小 Vulkan 1.0/1.3 C ABI 定义（严格对齐 Khronos vulkan_core.h）
// ============================================================================
using VkResult = int32_t;
using VkBool32 = uint32_t;
using VkFlags = uint32_t;
using VkDeviceSize = uint64_t;

// Dispatchable handles (始终为指针)
using VkInstance = void*;
using VkPhysicalDevice = void*;
using VkDevice = void*;
using VkQueue = void*;
using VkCommandBuffer = void*;

// Non-dispatchable handles (32/64 位平台始终为 uint64_t)
using VkDeviceMemory = uint64_t;
using VkBuffer = uint64_t;
using VkImage = uint64_t;
using VkImageView = uint64_t;
using VkRenderPass = uint64_t;
using VkFramebuffer = uint64_t;
using VkCommandPool = uint64_t;
using VkSemaphore = uint64_t;
using VkFence = uint64_t;
using VkShaderModule = uint64_t;
using VkPipelineLayout = uint64_t;
using VkPipeline = uint64_t;
using VkPipelineCache = uint64_t;

constexpr VkResult kVkSuccess = 0;
constexpr uint64_t kVkNullHandle = 0ull;
constexpr VkDeviceSize kVkWholeSize = ~0ull;
constexpr uint32_t kVkSubpassExternal = ~0u;
constexpr uint32_t kVkMaxMemoryTypes = 32u;
constexpr uint32_t kVkMaxMemoryHeaps = 16u;

constexpr uint32_t vk_make_version(uint32_t major, uint32_t minor, uint32_t patch) {
    return (major << 22) | (minor << 12) | patch;
}

// VkStructureType
constexpr uint32_t kVkSTypeApplicationInfo = 0u;
constexpr uint32_t kVkSTypeInstanceCreateInfo = 1u;
constexpr uint32_t kVkSTypeDeviceQueueCreateInfo = 2u;
constexpr uint32_t kVkSTypeDeviceCreateInfo = 3u;
constexpr uint32_t kVkSTypeSubmitInfo = 4u;
constexpr uint32_t kVkSTypeMemoryAllocateInfo = 5u;
constexpr uint32_t kVkSTypeMappedMemoryRange = 6u;
constexpr uint32_t kVkSTypeBufferCreateInfo = 12u;
constexpr uint32_t kVkSTypeImageCreateInfo = 14u;
constexpr uint32_t kVkSTypeImageViewCreateInfo = 15u;
constexpr uint32_t kVkSTypeShaderModuleCreateInfo = 16u;
constexpr uint32_t kVkSTypePipelineShaderStageCreateInfo = 18u;
constexpr uint32_t kVkSTypePipelineVertexInputStateCreateInfo = 19u;
constexpr uint32_t kVkSTypePipelineInputAssemblyStateCreateInfo = 20u;
constexpr uint32_t kVkSTypePipelineViewportStateCreateInfo = 22u;
constexpr uint32_t kVkSTypePipelineRasterizationStateCreateInfo = 23u;
constexpr uint32_t kVkSTypePipelineMultisampleStateCreateInfo = 24u;
constexpr uint32_t kVkSTypePipelineColorBlendStateCreateInfo = 26u;
constexpr uint32_t kVkSTypeGraphicsPipelineCreateInfo = 28u;
constexpr uint32_t kVkSTypePipelineLayoutCreateInfo = 30u;
constexpr uint32_t kVkSTypeFramebufferCreateInfo = 37u;
constexpr uint32_t kVkSTypeRenderPassCreateInfo = 38u;
constexpr uint32_t kVkSTypeCommandPoolCreateInfo = 39u;
constexpr uint32_t kVkSTypeCommandBufferAllocateInfo = 40u;
constexpr uint32_t kVkSTypeCommandBufferBeginInfo = 42u;
constexpr uint32_t kVkSTypeRenderPassBeginInfo = 43u;

// Vulkan 枚举与位标志常量
constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37u;
constexpr uint32_t kVkFormatR32G32Sfloat = 103u;
constexpr uint32_t kVkFormatR32G32B32A32Sfloat = 109u;
constexpr uint32_t kVkImageType2D = 1u;
constexpr uint32_t kVkImageViewType2D = 1u;
constexpr uint32_t kVkImageTilingOptimal = 0u;
constexpr uint32_t kVkImageUsageTransferSrcBit = 0x00000001u;
constexpr uint32_t kVkImageUsageColorAttachmentBit = 0x00000010u;
constexpr uint32_t kVkBufferUsageTransferDstBit = 0x00000002u;
constexpr uint32_t kVkBufferUsageVertexBufferBit = 0x00000080u;
constexpr uint32_t kVkSharingModeExclusive = 0u;
constexpr uint32_t kVkSampleCount1Bit = 0x00000001u;
constexpr uint32_t kVkComponentSwizzleIdentity = 0u;
constexpr uint32_t kVkImageAspectColorBit = 0x00000001u;
constexpr uint32_t kVkImageLayoutUndefined = 0u;
constexpr uint32_t kVkImageLayoutColorAttachmentOptimal = 2u;
constexpr uint32_t kVkImageLayoutTransferSrcOptimal = 6u;
constexpr uint32_t kVkAttachmentLoadOpClear = 1u;
constexpr uint32_t kVkAttachmentLoadOpDontCare = 2u;
constexpr uint32_t kVkAttachmentStoreOpStore = 0u;
constexpr uint32_t kVkAttachmentStoreOpDontCare = 1u;
constexpr uint32_t kVkPipelineBindPointGraphics = 0u;
constexpr uint32_t kVkSubpassContentsInline = 0u;
constexpr uint32_t kVkQueueGraphicsBit = 0x00000001u;
constexpr uint32_t kVkMemoryPropertyDeviceLocalBit = 0x00000001u;
constexpr uint32_t kVkMemoryPropertyHostVisibleBit = 0x00000002u;
constexpr uint32_t kVkMemoryPropertyHostCoherentBit = 0x00000004u;
constexpr uint32_t kVkCommandPoolCreateTransientBit = 0x00000001u;
constexpr uint32_t kVkCommandBufferLevelPrimary = 0u;
constexpr uint32_t kVkCommandBufferUsageOneTimeSubmitBit = 0x00000001u;
constexpr uint32_t kVkPipelineStageColorAttachmentOutputBit = 0x00000400u;
constexpr uint32_t kVkPipelineStageTransferBit = 0x00001000u;
constexpr uint32_t kVkAccessColorAttachmentWriteBit = 0x00000100u;
constexpr uint32_t kVkAccessTransferReadBit = 0x00000800u;
constexpr uint32_t kVkShaderStageVertexBit = 0x00000001u;
constexpr uint32_t kVkShaderStageFragmentBit = 0x00000010u;
constexpr uint32_t kVkVertexInputRateVertex = 0u;
constexpr uint32_t kVkPrimitiveTopologyTriangleList = 3u;
constexpr uint32_t kVkPolygonModeFill = 0u;
constexpr uint32_t kVkCullModeNone = 0u;
constexpr uint32_t kVkFrontFaceCounterClockwise = 0u;
constexpr uint32_t kVkBlendFactorOne = 1u;
constexpr uint32_t kVkBlendFactorSrcAlpha = 6u;
constexpr uint32_t kVkBlendFactorOneMinusSrcAlpha = 7u;
constexpr uint32_t kVkBlendOpAdd = 0u;
constexpr uint32_t kVkColorComponentAllBits = 0x0000000Fu;

struct VkAppInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkAppInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct alignas(8) VkPhysDevProps {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pad[1024];
};

struct VkOffset2D { int32_t x; int32_t y; };
struct VkExtent2D { uint32_t width; uint32_t height; };
struct VkRect2D { VkOffset2D offset; VkExtent2D extent; };
struct VkOffset3D { int32_t x; int32_t y; int32_t z; };
struct VkExtent3D { uint32_t width; uint32_t height; uint32_t depth; };

struct VkQueueFamilyProps {
    VkFlags queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3D minImageTransferGranularity;
};

struct VkMemoryType {
    VkFlags propertyFlags;
    uint32_t heapIndex;
};

struct VkMemoryHeap {
    VkDeviceSize size;
    VkFlags flags;
};

struct VkPhysDevMemProps {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[kVkMaxMemoryTypes];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[kVkMaxMemoryHeaps];
};

struct VkDeviceQueueCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
};

struct VkMemoryAllocateInfo {
    uint32_t sType;
    const void* pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex;
};

struct VkMappedMemoryRange {
    uint32_t sType;
    const void* pNext;
    VkDeviceMemory memory;
    VkDeviceSize offset;
    VkDeviceSize size;
};

struct VkImageCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t imageType;
    uint32_t format;
    VkExtent3D extent;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint32_t samples;
    uint32_t tiling;
    VkFlags usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    uint32_t initialLayout;
};

struct VkComponentMapping {
    uint32_t r;
    uint32_t g;
    uint32_t b;
    uint32_t a;
};

struct VkImageSubresourceRange {
    VkFlags aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct VkImageViewCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkImage image;
    uint32_t viewType;
    uint32_t format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
};

struct VkBufferCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
};

struct VkAttachmentDescription {
    VkFlags flags;
    uint32_t format;
    uint32_t samples;
    uint32_t loadOp;
    uint32_t storeOp;
    uint32_t stencilLoadOp;
    uint32_t stencilStoreOp;
    uint32_t initialLayout;
    uint32_t finalLayout;
};

struct VkAttachmentReference {
    uint32_t attachment;
    uint32_t layout;
};

struct VkSubpassDescription {
    VkFlags flags;
    uint32_t pipelineBindPoint;
    uint32_t inputAttachmentCount;
    const VkAttachmentReference* pInputAttachments;
    uint32_t colorAttachmentCount;
    const VkAttachmentReference* pColorAttachments;
    const VkAttachmentReference* pResolveAttachments;
    const VkAttachmentReference* pDepthStencilAttachment;
    uint32_t preserveAttachmentCount;
    const uint32_t* pPreserveAttachments;
};

struct VkSubpassDependency {
    uint32_t srcSubpass;
    uint32_t dstSubpass;
    VkFlags srcStageMask;
    VkFlags dstStageMask;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    VkFlags dependencyFlags;
};

struct VkRenderPassCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t attachmentCount;
    const VkAttachmentDescription* pAttachments;
    uint32_t subpassCount;
    const VkSubpassDescription* pSubpasses;
    uint32_t dependencyCount;
    const VkSubpassDependency* pDependencies;
};

struct VkFramebufferCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkRenderPass renderPass;
    uint32_t attachmentCount;
    const VkImageView* pAttachments;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
};

struct VkCommandPoolCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
};

struct VkCommandBufferAllocateInfo {
    uint32_t sType;
    const void* pNext;
    VkCommandPool commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
};

struct VkCommandBufferBeginInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const void* pInheritanceInfo;
};

union VkClearColorValue {
    float float32[4];
    int32_t int32[4];
    uint32_t uint32[4];
};

struct VkClearDepthStencilValue {
    float depth;
    uint32_t stencil;
};

union VkClearValue {
    VkClearColorValue color;
    VkClearDepthStencilValue depthStencil;
};

struct VkRenderPassBeginInfo {
    uint32_t sType;
    const void* pNext;
    VkRenderPass renderPass;
    VkFramebuffer framebuffer;
    VkRect2D renderArea;
    uint32_t clearValueCount;
    const VkClearValue* pClearValues;
};

struct VkImageSubresourceLayers {
    VkFlags aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
};

struct VkBufferImageCopy {
    VkDeviceSize bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
};

struct VkSubmitInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores;
    const VkFlags* pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer* pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore* pSignalSemaphores;
};

struct VkShaderModuleCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    size_t codeSize;
    const uint32_t* pCode;
};

struct VkPipelineShaderStageCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t stage;
    VkShaderModule module;
    const char* pName;
    const void* pSpecializationInfo;
};

struct VkVertexInputBindingDescription {
    uint32_t binding;
    uint32_t stride;
    uint32_t inputRate;
};

struct VkVertexInputAttributeDescription {
    uint32_t location;
    uint32_t binding;
    uint32_t format;
    uint32_t offset;
};

struct VkPipelineVertexInputStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription* pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
};

struct VkPipelineInputAssemblyStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t topology;
    VkBool32 primitiveRestartEnable;
};

struct VkViewport {
    float x;
    float y;
    float width;
    float height;
    float minDepth;
    float maxDepth;
};

struct VkPipelineViewportStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t viewportCount;
    const VkViewport* pViewports;
    uint32_t scissorCount;
    const VkRect2D* pScissors;
};

struct VkPipelineRasterizationStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkBool32 depthClampEnable;
    VkBool32 rasterizerDiscardEnable;
    uint32_t polygonMode;
    VkFlags cullMode;
    uint32_t frontFace;
    VkBool32 depthBiasEnable;
    float depthBiasConstantFactor;
    float depthBiasClamp;
    float depthBiasSlopeFactor;
    float lineWidth;
};

struct VkPipelineMultisampleStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t rasterizationSamples;
    VkBool32 sampleShadingEnable;
    float minSampleShading;
    const uint32_t* pSampleMask;
    VkBool32 alphaToCoverageEnable;
    VkBool32 alphaToOneEnable;
};

struct VkPipelineColorBlendAttachmentState {
    VkBool32 blendEnable;
    uint32_t srcColorBlendFactor;
    uint32_t dstColorBlendFactor;
    uint32_t colorBlendOp;
    uint32_t srcAlphaBlendFactor;
    uint32_t dstAlphaBlendFactor;
    uint32_t alphaBlendOp;
    VkFlags colorWriteMask;
};

struct VkPipelineColorBlendStateCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkBool32 logicOpEnable;
    uint32_t logicOp;
    uint32_t attachmentCount;
    const VkPipelineColorBlendAttachmentState* pAttachments;
    float blendConstants[4];
};

struct VkPipelineLayoutCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t setLayoutCount;
    const void* pSetLayouts;
    uint32_t pushConstantRangeCount;
    const void* pPushConstantRanges;
};

struct VkGraphicsPipelineCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t stageCount;
    const VkPipelineShaderStageCreateInfo* pStages;
    const VkPipelineVertexInputStateCreateInfo* pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo* pInputAssemblyState;
    const void* pTessellationState;
    const VkPipelineViewportStateCreateInfo* pViewportState;
    const VkPipelineRasterizationStateCreateInfo* pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo* pMultisampleState;
    const void* pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo* pColorBlendState;
    const void* pDynamicState;
    VkPipelineLayout layout;
    VkRenderPass renderPass;
    uint32_t subpass;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
};

// Vulkan 函数指针类型
using PFN_vkVoidFunction = void (*)();
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction (*)(VkDevice, const char*);
using PFN_vkCreateInstance = VkResult (*)(const VkInstCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void (*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult (*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void (*)(VkPhysicalDevice, VkPhysDevProps*);
using PFN_vkGetPhysicalDeviceQueueFamilyProperties = void (*)(VkPhysicalDevice, uint32_t*, VkQueueFamilyProps*);
using PFN_vkGetPhysicalDeviceMemoryProperties = void (*)(VkPhysicalDevice, VkPhysDevMemProps*);
using PFN_vkCreateDevice = VkResult (*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
using PFN_vkDestroyDevice = void (*)(VkDevice, const void*);
using PFN_vkGetDeviceQueue = void (*)(VkDevice, uint32_t, uint32_t, VkQueue*);
using PFN_vkCreateImage = VkResult (*)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
using PFN_vkDestroyImage = void (*)(VkDevice, VkImage, const void*);
using PFN_vkGetImageMemoryRequirements = void (*)(VkDevice, VkImage, VkMemoryRequirements*);
using PFN_vkBindImageMemory = VkResult (*)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
using PFN_vkCreateImageView = VkResult (*)(VkDevice, const VkImageViewCreateInfo*, const void*, VkImageView*);
using PFN_vkDestroyImageView = void (*)(VkDevice, VkImageView, const void*);
using PFN_vkCreateBuffer = VkResult (*)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
using PFN_vkDestroyBuffer = void (*)(VkDevice, VkBuffer, const void*);
using PFN_vkGetBufferMemoryRequirements = void (*)(VkDevice, VkBuffer, VkMemoryRequirements*);
using PFN_vkBindBufferMemory = VkResult (*)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
using PFN_vkAllocateMemory = VkResult (*)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
using PFN_vkFreeMemory = void (*)(VkDevice, VkDeviceMemory, const void*);
using PFN_vkMapMemory = VkResult (*)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void**);
using PFN_vkUnmapMemory = void (*)(VkDevice, VkDeviceMemory);
using PFN_vkFlushMappedMemoryRanges = VkResult (*)(VkDevice, uint32_t, const VkMappedMemoryRange*);
using PFN_vkInvalidateMappedMemoryRanges = VkResult (*)(VkDevice, uint32_t, const VkMappedMemoryRange*);
using PFN_vkCreateRenderPass = VkResult (*)(VkDevice, const VkRenderPassCreateInfo*, const void*, VkRenderPass*);
using PFN_vkDestroyRenderPass = void (*)(VkDevice, VkRenderPass, const void*);
using PFN_vkCreateFramebuffer = VkResult (*)(VkDevice, const VkFramebufferCreateInfo*, const void*, VkFramebuffer*);
using PFN_vkDestroyFramebuffer = void (*)(VkDevice, VkFramebuffer, const void*);
using PFN_vkCreateCommandPool = VkResult (*)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
using PFN_vkDestroyCommandPool = void (*)(VkDevice, VkCommandPool, const void*);
using PFN_vkAllocateCommandBuffers = VkResult (*)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
using PFN_vkFreeCommandBuffers = void (*)(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*);
using PFN_vkBeginCommandBuffer = VkResult (*)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
using PFN_vkEndCommandBuffer = VkResult (*)(VkCommandBuffer);
using PFN_vkCmdBeginRenderPass = void (*)(VkCommandBuffer, const VkRenderPassBeginInfo*, uint32_t);
using PFN_vkCmdEndRenderPass = void (*)(VkCommandBuffer);
using PFN_vkCmdCopyImageToBuffer = void (*)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy*);
using PFN_vkQueueSubmit = VkResult (*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
using PFN_vkQueueWaitIdle = VkResult (*)(VkQueue);
using PFN_vkCreateShaderModule = VkResult (*)(VkDevice, const VkShaderModuleCreateInfo*, const void*, VkShaderModule*);
using PFN_vkDestroyShaderModule = void (*)(VkDevice, VkShaderModule, const void*);
using PFN_vkCreatePipelineLayout = VkResult (*)(VkDevice, const VkPipelineLayoutCreateInfo*, const void*, VkPipelineLayout*);
using PFN_vkDestroyPipelineLayout = void (*)(VkDevice, VkPipelineLayout, const void*);
using PFN_vkCreateGraphicsPipelines = VkResult (*)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const void*, VkPipeline*);
using PFN_vkDestroyPipeline = void (*)(VkDevice, VkPipeline, const void*);
using PFN_vkCmdBindPipeline = void (*)(VkCommandBuffer, uint32_t, VkPipeline);
using PFN_vkCmdBindVertexBuffers = void (*)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*);
using PFN_vkCmdDraw = void (*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);

template <typename Fn>
Fn vk_load_inst_fn(void* so, PFN_vkGetInstanceProcAddr pGipa, VkInstance inst, const char* name) {
    PFN_vkVoidFunction fn = nullptr;
    if (pGipa && inst) fn = pGipa(inst, name);
    if (fn) return reinterpret_cast<Fn>(fn);
    return so ? reinterpret_cast<Fn>(dlsym(so, name)) : nullptr;
}

template <typename Fn>
Fn vk_load_dev_fn(void* so, PFN_vkGetDeviceProcAddr pGdpa, PFN_vkGetInstanceProcAddr pGipa,
                  VkInstance inst, VkDevice dev, const char* name) {
    PFN_vkVoidFunction fn = nullptr;
    if (pGdpa && dev) fn = pGdpa(dev, name);
    if (!fn && pGipa && inst) fn = pGipa(inst, name);
    if (fn) return reinterpret_cast<Fn>(fn);
    return so ? reinterpret_cast<Fn>(dlsym(so, name)) : nullptr;
}

VkInstance vk_create_instance_compat(void* so, PFN_vkGetInstanceProcAddr pGipa) {
    PFN_vkCreateInstance pCreate = nullptr;
    if (pGipa) pCreate = reinterpret_cast<PFN_vkCreateInstance>(pGipa(nullptr, "vkCreateInstance"));
    if (!pCreate && so) pCreate = reinterpret_cast<PFN_vkCreateInstance>(dlsym(so, "vkCreateInstance"));
    if (!pCreate) return nullptr;

    const uint32_t versions[2] = { vk_make_version(1u, 3u, 0u), vk_make_version(1u, 0u, 0u) };
    for (uint32_t ver : versions) {
        VkAppInfo ai{kVkSTypeApplicationInfo, nullptr, "BerryIOSWine", 1u, "BerryMetalVk", 1u, ver};
        VkInstCreateInfo ci{kVkSTypeInstanceCreateInfo, nullptr, 0u, &ai, 0u, nullptr, 0u, nullptr};
        VkInstance inst = nullptr;
        if (pCreate(&ci, nullptr, &inst) == kVkSuccess && inst) {
            return inst;
        }
    }
    return nullptr;
}

bool vk_find_graphics_queue_family(PFN_vkGetPhysicalDeviceQueueFamilyProperties pGetQfp,
                                   VkPhysicalDevice pd, uint32_t& out_family) {
    if (!pGetQfp || !pd) return false;
    uint32_t qcnt = 0u;
    pGetQfp(pd, &qcnt, nullptr);
    if (qcnt == 0u || qcnt > 1024u) return false;
    std::vector<VkQueueFamilyProps> qprops(qcnt);
    pGetQfp(pd, &qcnt, qprops.data());
    for (uint32_t i = 0u; i < qcnt; ++i) {
        if ((qprops[i].queueFlags & kVkQueueGraphicsBit) != 0u && qprops[i].queueCount > 0u) {
            out_family = i;
            return true;
        }
    }
    return false;
}

bool vk_find_memory_type(const VkPhysDevMemProps& mem_props, uint32_t type_bits,
                         VkFlags required_flags, uint32_t& out_index) {
    const uint32_t count = std::min(mem_props.memoryTypeCount, kVkMaxMemoryTypes);
    for (uint32_t i = 0u; i < count; ++i) {
        if ((type_bits & (1u << i)) != 0u &&
            (mem_props.memoryTypes[i].propertyFlags & required_flags) == required_flags) {
            out_index = i;
            return true;
        }
    }
    return false;
}

float clamp_unit_f32(float v) {
    if (!(v > 0.0f)) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return v;
}

void probe_host_vulkan() {
    if (g_vk_probed) return;
    g_vk_probed = true;
    void* so = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (!so) so = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!so) return;
    g_vk_so = so;

    auto pGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(so, "vkGetInstanceProcAddr"));
    VkInstance inst = vk_create_instance_compat(so, pGipa);
    if (!inst) return;

    auto pEnum   = vk_load_inst_fn<PFN_vkEnumeratePhysicalDevices>(so, pGipa, inst, "vkEnumeratePhysicalDevices");
    auto pProps  = vk_load_inst_fn<PFN_vkGetPhysicalDeviceProperties>(so, pGipa, inst, "vkGetPhysicalDeviceProperties");
    auto pGetQfp = vk_load_inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        so, pGipa, inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pDest   = vk_load_inst_fn<PFN_vkDestroyInstance>(so, pGipa, inst, "vkDestroyInstance");

    if (pEnum && pProps) {
        uint32_t cnt = 0u;
        if (pEnum(inst, &cnt, nullptr) >= 0 && cnt > 0u) {
            if (cnt > 64u) cnt = 64u;
            std::vector<VkPhysicalDevice> pdevs(cnt, nullptr);
            if (pEnum(inst, &cnt, pdevs.data()) >= 0 && cnt > 0u) {
                VkPhysicalDevice chosen = nullptr;
                for (uint32_t i = 0u; i < cnt; ++i) {
                    if (!pdevs[i]) continue;
                    if (!chosen) chosen = pdevs[i];
                    uint32_t qfam = 0u;
                    if (vk_find_graphics_queue_family(pGetQfp, pdevs[i], qfam)) {
                        chosen = pdevs[i];
                        g_vk_has_graphics_queue = true;
                        break;
                    }
                }
                if (chosen) {
                    g_vk_hw_supported = true;
                    VkPhysDevProps props{};
                    pProps(chosen, &props);
                    if (props.deviceName[0]) {
                        g_gpu_name = std::string("Vulkan: ") + props.deviceName;
                    }
                }
            }
        }
    }
    if (pDest) pDest(inst, nullptr);
}

} // namespace

bool try_vulkan_clear_renderpass(uint32_t w, uint32_t h, float r, float g, float b, float a,
                                 std::vector<uint8_t>& out_rgba) {
    if (w == 0u || h == 0u || w > 16384u || h > 16384u) return false;
    probe_host_vulkan();
    if (!g_vk_so || !g_vk_hw_supported || !g_vk_has_graphics_queue) return false;

    void* so = g_vk_so;
    auto pGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(so, "vkGetInstanceProcAddr"));
    VkInstance instance = vk_create_instance_compat(so, pGipa);
    if (!instance) return false;

    auto pDestroyInstance = vk_load_inst_fn<PFN_vkDestroyInstance>(so, pGipa, instance, "vkDestroyInstance");
    auto pEnumPhys = vk_load_inst_fn<PFN_vkEnumeratePhysicalDevices>(so, pGipa, instance, "vkEnumeratePhysicalDevices");
    auto pGetQfp = vk_load_inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        so, pGipa, instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pGetMemProps = vk_load_inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(
        so, pGipa, instance, "vkGetPhysicalDeviceMemoryProperties");
    auto pCreateDevice = vk_load_inst_fn<PFN_vkCreateDevice>(so, pGipa, instance, "vkCreateDevice");
    auto pGdpa = vk_load_inst_fn<PFN_vkGetDeviceProcAddr>(so, pGipa, instance, "vkGetDeviceProcAddr");

    VkDevice device = nullptr;
    VkQueue queue = nullptr;
    VkImage image = kVkNullHandle;
    VkDeviceMemory image_mem = kVkNullHandle;
    VkImageView image_view = kVkNullHandle;
    VkRenderPass render_pass = kVkNullHandle;
    VkFramebuffer framebuffer = kVkNullHandle;
    VkBuffer staging_buf = kVkNullHandle;
    VkDeviceMemory staging_mem = kVkNullHandle;
    VkCommandPool cmd_pool = kVkNullHandle;
    VkCommandBuffer cmd_buf = nullptr;

    PFN_vkDestroyDevice pDestroyDevice = nullptr;
    PFN_vkDestroyImage pDestroyImage = nullptr;
    PFN_vkDestroyImageView pDestroyImageView = nullptr;
    PFN_vkDestroyBuffer pDestroyBuffer = nullptr;
    PFN_vkFreeMemory pFreeMemory = nullptr;
    PFN_vkDestroyRenderPass pDestroyRenderPass = nullptr;
    PFN_vkDestroyFramebuffer pDestroyFramebuffer = nullptr;
    PFN_vkDestroyCommandPool pDestroyCommandPool = nullptr;
    PFN_vkFreeCommandBuffers pFreeCommandBuffers = nullptr;

    bool ok = false;
    do {
        if (!pDestroyInstance || !pEnumPhys || !pGetQfp || !pGetMemProps || !pCreateDevice) break;

        uint32_t phys_cnt = 0u;
        if (pEnumPhys(instance, &phys_cnt, nullptr) < 0 || phys_cnt == 0u) break;
        if (phys_cnt > 64u) phys_cnt = 64u;
        std::vector<VkPhysicalDevice> pdevs(phys_cnt, nullptr);
        if (pEnumPhys(instance, &phys_cnt, pdevs.data()) < 0 || phys_cnt == 0u) break;

        VkPhysicalDevice phys_dev = nullptr;
        uint32_t graphics_qfam = 0u;
        for (uint32_t i = 0u; i < phys_cnt; ++i) {
            if (pdevs[i] && vk_find_graphics_queue_family(pGetQfp, pdevs[i], graphics_qfam)) {
                phys_dev = pdevs[i];
                break;
            }
        }
        if (!phys_dev) break;

        VkPhysDevMemProps mem_props{};
        pGetMemProps(phys_dev, &mem_props);

        const float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{
            kVkSTypeDeviceQueueCreateInfo, nullptr, 0u, graphics_qfam, 1u, &q_prio
        };
        VkDeviceCreateInfo dci{
            kVkSTypeDeviceCreateInfo, nullptr, 0u,
            1u, &qci,
            0u, nullptr,
            0u, nullptr,
            nullptr
        };
        if (pCreateDevice(phys_dev, &dci, nullptr, &device) != kVkSuccess || !device) break;

        pDestroyDevice = vk_load_dev_fn<PFN_vkDestroyDevice>(so, pGdpa, pGipa, instance, device, "vkDestroyDevice");
        auto pGetDeviceQueue = vk_load_dev_fn<PFN_vkGetDeviceQueue>(so, pGdpa, pGipa, instance, device, "vkGetDeviceQueue");
        auto pCreateImage = vk_load_dev_fn<PFN_vkCreateImage>(so, pGdpa, pGipa, instance, device, "vkCreateImage");
        pDestroyImage = vk_load_dev_fn<PFN_vkDestroyImage>(so, pGdpa, pGipa, instance, device, "vkDestroyImage");
        auto pGetImgMemReq = vk_load_dev_fn<PFN_vkGetImageMemoryRequirements>(
            so, pGdpa, pGipa, instance, device, "vkGetImageMemoryRequirements");
        auto pBindImgMem = vk_load_dev_fn<PFN_vkBindImageMemory>(so, pGdpa, pGipa, instance, device, "vkBindImageMemory");
        auto pCreateImgView = vk_load_dev_fn<PFN_vkCreateImageView>(so, pGdpa, pGipa, instance, device, "vkCreateImageView");
        pDestroyImageView = vk_load_dev_fn<PFN_vkDestroyImageView>(so, pGdpa, pGipa, instance, device, "vkDestroyImageView");
        auto pCreateBuffer = vk_load_dev_fn<PFN_vkCreateBuffer>(so, pGdpa, pGipa, instance, device, "vkCreateBuffer");
        pDestroyBuffer = vk_load_dev_fn<PFN_vkDestroyBuffer>(so, pGdpa, pGipa, instance, device, "vkDestroyBuffer");
        auto pGetBufMemReq = vk_load_dev_fn<PFN_vkGetBufferMemoryRequirements>(
            so, pGdpa, pGipa, instance, device, "vkGetBufferMemoryRequirements");
        auto pBindBufMem = vk_load_dev_fn<PFN_vkBindBufferMemory>(so, pGdpa, pGipa, instance, device, "vkBindBufferMemory");
        auto pAllocMem = vk_load_dev_fn<PFN_vkAllocateMemory>(so, pGdpa, pGipa, instance, device, "vkAllocateMemory");
        pFreeMemory = vk_load_dev_fn<PFN_vkFreeMemory>(so, pGdpa, pGipa, instance, device, "vkFreeMemory");
        auto pMapMem = vk_load_dev_fn<PFN_vkMapMemory>(so, pGdpa, pGipa, instance, device, "vkMapMemory");
        auto pUnmapMem = vk_load_dev_fn<PFN_vkUnmapMemory>(so, pGdpa, pGipa, instance, device, "vkUnmapMemory");
        auto pInvalidateMem = vk_load_dev_fn<PFN_vkInvalidateMappedMemoryRanges>(
            so, pGdpa, pGipa, instance, device, "vkInvalidateMappedMemoryRanges");
        auto pCreateRP = vk_load_dev_fn<PFN_vkCreateRenderPass>(so, pGdpa, pGipa, instance, device, "vkCreateRenderPass");
        pDestroyRenderPass = vk_load_dev_fn<PFN_vkDestroyRenderPass>(so, pGdpa, pGipa, instance, device, "vkDestroyRenderPass");
        auto pCreateFB = vk_load_dev_fn<PFN_vkCreateFramebuffer>(so, pGdpa, pGipa, instance, device, "vkCreateFramebuffer");
        pDestroyFramebuffer = vk_load_dev_fn<PFN_vkDestroyFramebuffer>(so, pGdpa, pGipa, instance, device, "vkDestroyFramebuffer");
        auto pCreatePool = vk_load_dev_fn<PFN_vkCreateCommandPool>(so, pGdpa, pGipa, instance, device, "vkCreateCommandPool");
        pDestroyCommandPool = vk_load_dev_fn<PFN_vkDestroyCommandPool>(so, pGdpa, pGipa, instance, device, "vkDestroyCommandPool");
        auto pAllocCB = vk_load_dev_fn<PFN_vkAllocateCommandBuffers>(
            so, pGdpa, pGipa, instance, device, "vkAllocateCommandBuffers");
        pFreeCommandBuffers = vk_load_dev_fn<PFN_vkFreeCommandBuffers>(
            so, pGdpa, pGipa, instance, device, "vkFreeCommandBuffers");
        auto pBeginCB = vk_load_dev_fn<PFN_vkBeginCommandBuffer>(so, pGdpa, pGipa, instance, device, "vkBeginCommandBuffer");
        auto pEndCB = vk_load_dev_fn<PFN_vkEndCommandBuffer>(so, pGdpa, pGipa, instance, device, "vkEndCommandBuffer");
        auto pCmdBeginRP = vk_load_dev_fn<PFN_vkCmdBeginRenderPass>(so, pGdpa, pGipa, instance, device, "vkCmdBeginRenderPass");
        auto pCmdEndRP = vk_load_dev_fn<PFN_vkCmdEndRenderPass>(so, pGdpa, pGipa, instance, device, "vkCmdEndRenderPass");
        auto pCmdCopyImgToBuf = vk_load_dev_fn<PFN_vkCmdCopyImageToBuffer>(
            so, pGdpa, pGipa, instance, device, "vkCmdCopyImageToBuffer");
        auto pQueueSubmit = vk_load_dev_fn<PFN_vkQueueSubmit>(so, pGdpa, pGipa, instance, device, "vkQueueSubmit");
        auto pQueueWaitIdle = vk_load_dev_fn<PFN_vkQueueWaitIdle>(so, pGdpa, pGipa, instance, device, "vkQueueWaitIdle");

        if (!pDestroyDevice || !pGetDeviceQueue || !pCreateImage || !pDestroyImage ||
            !pGetImgMemReq || !pBindImgMem || !pCreateImgView || !pDestroyImageView ||
            !pCreateBuffer || !pDestroyBuffer || !pGetBufMemReq || !pBindBufMem ||
            !pAllocMem || !pFreeMemory || !pMapMem || !pUnmapMem ||
            !pCreateRP || !pDestroyRenderPass || !pCreateFB || !pDestroyFramebuffer ||
            !pCreatePool || !pDestroyCommandPool || !pAllocCB || !pFreeCommandBuffers ||
            !pBeginCB || !pEndCB || !pCmdBeginRP || !pCmdEndRP ||
            !pCmdCopyImgToBuf || !pQueueSubmit || !pQueueWaitIdle) {
            break;
        }

        pGetDeviceQueue(device, graphics_qfam, 0u, &queue);
        if (!queue) break;

        // 1. 创建离屏 RGBA8 图像 (TRANSFER_SRC | COLOR_ATTACHMENT)
        VkImageCreateInfo img_ci{
            kVkSTypeImageCreateInfo, nullptr, 0u,
            kVkImageType2D,
            kVkFormatR8G8B8A8Unorm,
            VkExtent3D{w, h, 1u},
            1u, 1u,
            kVkSampleCount1Bit,
            kVkImageTilingOptimal,
            kVkImageUsageColorAttachmentBit | kVkImageUsageTransferSrcBit,
            kVkSharingModeExclusive,
            0u, nullptr,
            kVkImageLayoutUndefined
        };
        if (pCreateImage(device, &img_ci, nullptr, &image) != kVkSuccess || image == kVkNullHandle) break;

        VkMemoryRequirements img_req{};
        pGetImgMemReq(device, image, &img_req);
        uint32_t img_mem_idx = 0u;
        if (!vk_find_memory_type(mem_props, img_req.memoryTypeBits, kVkMemoryPropertyDeviceLocalBit, img_mem_idx) &&
            !vk_find_memory_type(mem_props, img_req.memoryTypeBits, 0u, img_mem_idx)) {
            break;
        }
        VkMemoryAllocateInfo img_alloc{
            kVkSTypeMemoryAllocateInfo, nullptr, img_req.size, img_mem_idx
        };
        if (pAllocMem(device, &img_alloc, nullptr, &image_mem) != kVkSuccess || image_mem == kVkNullHandle) break;
        if (pBindImgMem(device, image, image_mem, 0ull) != kVkSuccess) break;

        // 2. 创建 VkImageView
        VkImageViewCreateInfo view_ci{
            kVkSTypeImageViewCreateInfo, nullptr, 0u,
            image,
            kVkImageViewType2D,
            kVkFormatR8G8B8A8Unorm,
            VkComponentMapping{
                kVkComponentSwizzleIdentity, kVkComponentSwizzleIdentity,
                kVkComponentSwizzleIdentity, kVkComponentSwizzleIdentity
            },
            VkImageSubresourceRange{kVkImageAspectColorBit, 0u, 1u, 0u, 1u}
        };
        if (pCreateImgView(device, &view_ci, nullptr, &image_view) != kVkSuccess || image_view == kVkNullHandle) break;

        // 3. 创建 VkRenderPass (LOAD_OP_CLEAR -> STORE -> TRANSFER_SRC_OPTIMAL)
        VkAttachmentDescription color_att{
            0u,
            kVkFormatR8G8B8A8Unorm,
            kVkSampleCount1Bit,
            kVkAttachmentLoadOpClear,
            kVkAttachmentStoreOpStore,
            kVkAttachmentLoadOpDontCare,
            kVkAttachmentStoreOpDontCare,
            kVkImageLayoutUndefined,
            kVkImageLayoutTransferSrcOptimal
        };
        VkAttachmentReference color_ref{0u, kVkImageLayoutColorAttachmentOptimal};
        VkSubpassDescription subpass{
            0u,
            kVkPipelineBindPointGraphics,
            0u, nullptr,
            1u, &color_ref,
            nullptr,
            nullptr,
            0u, nullptr
        };
        VkSubpassDependency dep{
            0u,
            kVkSubpassExternal,
            kVkPipelineStageColorAttachmentOutputBit,
            kVkPipelineStageTransferBit,
            kVkAccessColorAttachmentWriteBit,
            kVkAccessTransferReadBit,
            0u
        };
        VkRenderPassCreateInfo rp_ci{
            kVkSTypeRenderPassCreateInfo, nullptr, 0u,
            1u, &color_att,
            1u, &subpass,
            1u, &dep
        };
        if (pCreateRP(device, &rp_ci, nullptr, &render_pass) != kVkSuccess || render_pass == kVkNullHandle) break;

        // 4. 创建 VkFramebuffer
        VkFramebufferCreateInfo fb_ci{
            kVkSTypeFramebufferCreateInfo, nullptr, 0u,
            render_pass,
            1u, &image_view,
            w, h, 1u
        };
        if (pCreateFB(device, &fb_ci, nullptr, &framebuffer) != kVkSuccess || framebuffer == kVkNullHandle) break;

        // 5. 创建宿主可见 Staging Buffer
        const VkDeviceSize byte_size = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4ull;
        VkBufferCreateInfo buf_ci{
            kVkSTypeBufferCreateInfo, nullptr, 0u,
            byte_size,
            kVkBufferUsageTransferDstBit,
            kVkSharingModeExclusive,
            0u, nullptr
        };
        if (pCreateBuffer(device, &buf_ci, nullptr, &staging_buf) != kVkSuccess || staging_buf == kVkNullHandle) break;

        VkMemoryRequirements buf_req{};
        pGetBufMemReq(device, staging_buf, &buf_req);
        uint32_t buf_mem_idx = 0u;
        bool staging_coherent = true;
        if (!vk_find_memory_type(mem_props, buf_req.memoryTypeBits,
                                 kVkMemoryPropertyHostVisibleBit | kVkMemoryPropertyHostCoherentBit,
                                 buf_mem_idx)) {
            staging_coherent = false;
            if (!vk_find_memory_type(mem_props, buf_req.memoryTypeBits,
                                     kVkMemoryPropertyHostVisibleBit, buf_mem_idx)) {
                break;
            }
        }
        VkMemoryAllocateInfo buf_alloc{
            kVkSTypeMemoryAllocateInfo, nullptr, buf_req.size, buf_mem_idx
        };
        if (pAllocMem(device, &buf_alloc, nullptr, &staging_mem) != kVkSuccess || staging_mem == kVkNullHandle) break;
        if (pBindBufMem(device, staging_buf, staging_mem, 0ull) != kVkSuccess) break;

        // 6. 创建 VkCommandPool 与主命令缓冲区
        VkCommandPoolCreateInfo pool_ci{
            kVkSTypeCommandPoolCreateInfo, nullptr, kVkCommandPoolCreateTransientBit, graphics_qfam
        };
        if (pCreatePool(device, &pool_ci, nullptr, &cmd_pool) != kVkSuccess || cmd_pool == kVkNullHandle) break;

        VkCommandBufferAllocateInfo cb_ai{
            kVkSTypeCommandBufferAllocateInfo, nullptr, cmd_pool, kVkCommandBufferLevelPrimary, 1u
        };
        if (pAllocCB(device, &cb_ai, &cmd_buf) != kVkSuccess || !cmd_buf) break;

        // 7. 录制 RenderPass Clear + CopyImageToBuffer
        VkCommandBufferBeginInfo cb_bi{
            kVkSTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr
        };
        if (pBeginCB(cmd_buf, &cb_bi) != kVkSuccess) break;

        VkClearValue clear_val{};
        clear_val.color.float32[0] = clamp_unit_f32(r);
        clear_val.color.float32[1] = clamp_unit_f32(g);
        clear_val.color.float32[2] = clamp_unit_f32(b);
        clear_val.color.float32[3] = clamp_unit_f32(a);

        VkRenderPassBeginInfo rp_bi{
            kVkSTypeRenderPassBeginInfo, nullptr,
            render_pass,
            framebuffer,
            VkRect2D{VkOffset2D{0, 0}, VkExtent2D{w, h}},
            1u, &clear_val
        };
        pCmdBeginRP(cmd_buf, &rp_bi, kVkSubpassContentsInline);
        pCmdEndRP(cmd_buf);

        VkBufferImageCopy copy_reg{
            0ull,
            0u, 0u,
            VkImageSubresourceLayers{kVkImageAspectColorBit, 0u, 0u, 1u},
            VkOffset3D{0, 0, 0},
            VkExtent3D{w, h, 1u}
        };
        pCmdCopyImgToBuf(cmd_buf, image, kVkImageLayoutTransferSrcOptimal, staging_buf, 1u, &copy_reg);

        if (pEndCB(cmd_buf) != kVkSuccess) break;

        // 8. 提交队列并等待 GPU 完成
        VkSubmitInfo submit_info{
            kVkSTypeSubmitInfo, nullptr,
            0u, nullptr, nullptr,
            1u, &cmd_buf,
            0u, nullptr
        };
        if (pQueueSubmit(queue, 1u, &submit_info, kVkNullHandle) != kVkSuccess) break;
        if (pQueueWaitIdle(queue) != kVkSuccess) break;

        // 9. 映射回读像素到 out_rgba
        void* mapped = nullptr;
        if (pMapMem(device, staging_mem, 0ull, byte_size, 0u, &mapped) != kVkSuccess || !mapped) break;
        if (!staging_coherent && pInvalidateMem) {
            VkMappedMemoryRange rng{kVkSTypeMappedMemoryRange, nullptr, staging_mem, 0ull, kVkWholeSize};
            pInvalidateMem(device, 1u, &rng);
        }
        out_rgba.resize(static_cast<size_t>(byte_size));
        memcpy(out_rgba.data(), mapped, static_cast<size_t>(byte_size));
        pUnmapMem(device, staging_mem);
        ok = true;
    } while (false);

    // 10. 按逆序严格销毁所有 Vulkan 句柄，避免任何驱动资源泄漏
    if (device) {
        if (cmd_buf && cmd_pool != kVkNullHandle && pFreeCommandBuffers) {
            pFreeCommandBuffers(device, cmd_pool, 1u, &cmd_buf);
        }
        if (cmd_pool != kVkNullHandle && pDestroyCommandPool) {
            pDestroyCommandPool(device, cmd_pool, nullptr);
        }
        if (framebuffer != kVkNullHandle && pDestroyFramebuffer) {
            pDestroyFramebuffer(device, framebuffer, nullptr);
        }
        if (render_pass != kVkNullHandle && pDestroyRenderPass) {
            pDestroyRenderPass(device, render_pass, nullptr);
        }
        if (image_view != kVkNullHandle && pDestroyImageView) {
            pDestroyImageView(device, image_view, nullptr);
        }
        if (image != kVkNullHandle && pDestroyImage) {
            pDestroyImage(device, image, nullptr);
        }
        if (image_mem != kVkNullHandle && pFreeMemory) {
            pFreeMemory(device, image_mem, nullptr);
        }
        if (staging_buf != kVkNullHandle && pDestroyBuffer) {
            pDestroyBuffer(device, staging_buf, nullptr);
        }
        if (staging_mem != kVkNullHandle && pFreeMemory) {
            pFreeMemory(device, staging_mem, nullptr);
        }
        if (pDestroyDevice) {
            pDestroyDevice(device, nullptr);
        }
    }
    if (instance && pDestroyInstance) {
        pDestroyInstance(instance, nullptr);
    }
    return ok;
}

bool try_vulkan_draw_renderpass(uint32_t w, uint32_t h,
                                float r, float g, float b, float a,
                                const std::vector<VkDrawVert>& verts,
                                bool alpha_blend,
                                std::vector<uint8_t>& out_rgba) {
    if (w == 0u || h == 0u || w > 16384u || h > 16384u || verts.size() < 3u) return false;
    probe_host_vulkan();
    if (!g_vk_so || !g_vk_hw_supported || !g_vk_has_graphics_queue) return false;

    void* so = g_vk_so;
    auto pGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(so, "vkGetInstanceProcAddr"));
    VkInstance instance = vk_create_instance_compat(so, pGipa);
    if (!instance) return false;

    auto pDestroyInstance = vk_load_inst_fn<PFN_vkDestroyInstance>(so, pGipa, instance, "vkDestroyInstance");
    auto pEnumPhys = vk_load_inst_fn<PFN_vkEnumeratePhysicalDevices>(so, pGipa, instance, "vkEnumeratePhysicalDevices");
    auto pGetQfp = vk_load_inst_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        so, pGipa, instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pGetMemProps = vk_load_inst_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(
        so, pGipa, instance, "vkGetPhysicalDeviceMemoryProperties");
    auto pCreateDevice = vk_load_inst_fn<PFN_vkCreateDevice>(so, pGipa, instance, "vkCreateDevice");
    auto pGdpa = vk_load_inst_fn<PFN_vkGetDeviceProcAddr>(so, pGipa, instance, "vkGetDeviceProcAddr");

    VkDevice device = nullptr;
    VkQueue queue = nullptr;
    VkImage image = kVkNullHandle;
    VkDeviceMemory image_mem = kVkNullHandle;
    VkImageView image_view = kVkNullHandle;
    VkRenderPass render_pass = kVkNullHandle;
    VkFramebuffer framebuffer = kVkNullHandle;
    VkShaderModule vert_mod = kVkNullHandle;
    VkShaderModule frag_mod = kVkNullHandle;
    VkPipelineLayout pipe_layout = kVkNullHandle;
    VkPipeline graphics_pipe = kVkNullHandle;
    VkBuffer vertex_buf = kVkNullHandle;
    VkDeviceMemory vertex_mem = kVkNullHandle;
    VkBuffer staging_buf = kVkNullHandle;
    VkDeviceMemory staging_mem = kVkNullHandle;
    VkCommandPool cmd_pool = kVkNullHandle;
    VkCommandBuffer cmd_buf = nullptr;

    PFN_vkDestroyDevice pDestroyDevice = nullptr;
    PFN_vkDestroyImage pDestroyImage = nullptr;
    PFN_vkDestroyImageView pDestroyImageView = nullptr;
    PFN_vkDestroyBuffer pDestroyBuffer = nullptr;
    PFN_vkFreeMemory pFreeMemory = nullptr;
    PFN_vkDestroyRenderPass pDestroyRenderPass = nullptr;
    PFN_vkDestroyFramebuffer pDestroyFramebuffer = nullptr;
    PFN_vkDestroyShaderModule pDestroyShaderModule = nullptr;
    PFN_vkDestroyPipelineLayout pDestroyPipeLayout = nullptr;
    PFN_vkDestroyPipeline pDestroyPipeline = nullptr;
    PFN_vkDestroyCommandPool pDestroyCommandPool = nullptr;
    PFN_vkFreeCommandBuffers pFreeCommandBuffers = nullptr;

    bool ok = false;
    do {
        if (!pDestroyInstance || !pEnumPhys || !pGetQfp || !pGetMemProps || !pCreateDevice) break;

        uint32_t phys_cnt = 0u;
        if (pEnumPhys(instance, &phys_cnt, nullptr) < 0 || phys_cnt == 0u) break;
        if (phys_cnt > 64u) phys_cnt = 64u;
        std::vector<VkPhysicalDevice> pdevs(phys_cnt, nullptr);
        if (pEnumPhys(instance, &phys_cnt, pdevs.data()) < 0 || phys_cnt == 0u) break;

        VkPhysicalDevice phys_dev = nullptr;
        uint32_t graphics_qfam = 0u;
        for (uint32_t i = 0u; i < phys_cnt; ++i) {
            if (pdevs[i] && vk_find_graphics_queue_family(pGetQfp, pdevs[i], graphics_qfam)) {
                phys_dev = pdevs[i];
                break;
            }
        }
        if (!phys_dev) break;

        VkPhysDevMemProps mem_props{};
        pGetMemProps(phys_dev, &mem_props);

        const float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{kVkSTypeDeviceQueueCreateInfo, nullptr, 0u, graphics_qfam, 1u, &q_prio};
        VkDeviceCreateInfo dci{kVkSTypeDeviceCreateInfo, nullptr, 0u, 1u, &qci, 0u, nullptr, 0u, nullptr, nullptr};
        if (pCreateDevice(phys_dev, &dci, nullptr, &device) != kVkSuccess || !device) break;

        pDestroyDevice = vk_load_dev_fn<PFN_vkDestroyDevice>(so, pGdpa, pGipa, instance, device, "vkDestroyDevice");
        auto pGetDeviceQueue = vk_load_dev_fn<PFN_vkGetDeviceQueue>(so, pGdpa, pGipa, instance, device, "vkGetDeviceQueue");
        auto pCreateImage = vk_load_dev_fn<PFN_vkCreateImage>(so, pGdpa, pGipa, instance, device, "vkCreateImage");
        pDestroyImage = vk_load_dev_fn<PFN_vkDestroyImage>(so, pGdpa, pGipa, instance, device, "vkDestroyImage");
        auto pGetImgMemReq = vk_load_dev_fn<PFN_vkGetImageMemoryRequirements>(so, pGdpa, pGipa, instance, device, "vkGetImageMemoryRequirements");
        auto pBindImgMem = vk_load_dev_fn<PFN_vkBindImageMemory>(so, pGdpa, pGipa, instance, device, "vkBindImageMemory");
        auto pCreateImgView = vk_load_dev_fn<PFN_vkCreateImageView>(so, pGdpa, pGipa, instance, device, "vkCreateImageView");
        pDestroyImageView = vk_load_dev_fn<PFN_vkDestroyImageView>(so, pGdpa, pGipa, instance, device, "vkDestroyImageView");
        auto pCreateBuffer = vk_load_dev_fn<PFN_vkCreateBuffer>(so, pGdpa, pGipa, instance, device, "vkCreateBuffer");
        pDestroyBuffer = vk_load_dev_fn<PFN_vkDestroyBuffer>(so, pGdpa, pGipa, instance, device, "vkDestroyBuffer");
        auto pGetBufMemReq = vk_load_dev_fn<PFN_vkGetBufferMemoryRequirements>(so, pGdpa, pGipa, instance, device, "vkGetBufferMemoryRequirements");
        auto pBindBufMem = vk_load_dev_fn<PFN_vkBindBufferMemory>(so, pGdpa, pGipa, instance, device, "vkBindBufferMemory");
        auto pAllocMem = vk_load_dev_fn<PFN_vkAllocateMemory>(so, pGdpa, pGipa, instance, device, "vkAllocateMemory");
        pFreeMemory = vk_load_dev_fn<PFN_vkFreeMemory>(so, pGdpa, pGipa, instance, device, "vkFreeMemory");
        auto pMapMem = vk_load_dev_fn<PFN_vkMapMemory>(so, pGdpa, pGipa, instance, device, "vkMapMemory");
        auto pUnmapMem = vk_load_dev_fn<PFN_vkUnmapMemory>(so, pGdpa, pGipa, instance, device, "vkUnmapMemory");
        auto pFlushMem = vk_load_dev_fn<PFN_vkFlushMappedMemoryRanges>(so, pGdpa, pGipa, instance, device, "vkFlushMappedMemoryRanges");
        auto pInvalidateMem = vk_load_dev_fn<PFN_vkInvalidateMappedMemoryRanges>(so, pGdpa, pGipa, instance, device, "vkInvalidateMappedMemoryRanges");
        auto pCreateRP = vk_load_dev_fn<PFN_vkCreateRenderPass>(so, pGdpa, pGipa, instance, device, "vkCreateRenderPass");
        pDestroyRenderPass = vk_load_dev_fn<PFN_vkDestroyRenderPass>(so, pGdpa, pGipa, instance, device, "vkDestroyRenderPass");
        auto pCreateFB = vk_load_dev_fn<PFN_vkCreateFramebuffer>(so, pGdpa, pGipa, instance, device, "vkCreateFramebuffer");
        pDestroyFramebuffer = vk_load_dev_fn<PFN_vkDestroyFramebuffer>(so, pGdpa, pGipa, instance, device, "vkDestroyFramebuffer");
        auto pCreateShaderMod = vk_load_dev_fn<PFN_vkCreateShaderModule>(so, pGdpa, pGipa, instance, device, "vkCreateShaderModule");
        pDestroyShaderModule = vk_load_dev_fn<PFN_vkDestroyShaderModule>(so, pGdpa, pGipa, instance, device, "vkDestroyShaderModule");
        auto pCreatePipeLayout = vk_load_dev_fn<PFN_vkCreatePipelineLayout>(so, pGdpa, pGipa, instance, device, "vkCreatePipelineLayout");
        pDestroyPipeLayout = vk_load_dev_fn<PFN_vkDestroyPipelineLayout>(so, pGdpa, pGipa, instance, device, "vkDestroyPipelineLayout");
        auto pCreateGraphicsPipes = vk_load_dev_fn<PFN_vkCreateGraphicsPipelines>(so, pGdpa, pGipa, instance, device, "vkCreateGraphicsPipelines");
        pDestroyPipeline = vk_load_dev_fn<PFN_vkDestroyPipeline>(so, pGdpa, pGipa, instance, device, "vkDestroyPipeline");
        auto pCreatePool = vk_load_dev_fn<PFN_vkCreateCommandPool>(so, pGdpa, pGipa, instance, device, "vkCreateCommandPool");
        pDestroyCommandPool = vk_load_dev_fn<PFN_vkDestroyCommandPool>(so, pGdpa, pGipa, instance, device, "vkDestroyCommandPool");
        auto pAllocCB = vk_load_dev_fn<PFN_vkAllocateCommandBuffers>(so, pGdpa, pGipa, instance, device, "vkAllocateCommandBuffers");
        pFreeCommandBuffers = vk_load_dev_fn<PFN_vkFreeCommandBuffers>(so, pGdpa, pGipa, instance, device, "vkFreeCommandBuffers");
        auto pBeginCB = vk_load_dev_fn<PFN_vkBeginCommandBuffer>(so, pGdpa, pGipa, instance, device, "vkBeginCommandBuffer");
        auto pEndCB = vk_load_dev_fn<PFN_vkEndCommandBuffer>(so, pGdpa, pGipa, instance, device, "vkEndCommandBuffer");
        auto pCmdBeginRP = vk_load_dev_fn<PFN_vkCmdBeginRenderPass>(so, pGdpa, pGipa, instance, device, "vkCmdBeginRenderPass");
        auto pCmdEndRP = vk_load_dev_fn<PFN_vkCmdEndRenderPass>(so, pGdpa, pGipa, instance, device, "vkCmdEndRenderPass");
        auto pCmdBindPipe = vk_load_dev_fn<PFN_vkCmdBindPipeline>(so, pGdpa, pGipa, instance, device, "vkCmdBindPipeline");
        auto pCmdBindVB = vk_load_dev_fn<PFN_vkCmdBindVertexBuffers>(so, pGdpa, pGipa, instance, device, "vkCmdBindVertexBuffers");
        auto pCmdDraw = vk_load_dev_fn<PFN_vkCmdDraw>(so, pGdpa, pGipa, instance, device, "vkCmdDraw");
        auto pCmdCopyImgToBuf = vk_load_dev_fn<PFN_vkCmdCopyImageToBuffer>(so, pGdpa, pGipa, instance, device, "vkCmdCopyImageToBuffer");
        auto pQueueSubmit = vk_load_dev_fn<PFN_vkQueueSubmit>(so, pGdpa, pGipa, instance, device, "vkQueueSubmit");
        auto pQueueWaitIdle = vk_load_dev_fn<PFN_vkQueueWaitIdle>(so, pGdpa, pGipa, instance, device, "vkQueueWaitIdle");

        if (!pDestroyDevice || !pGetDeviceQueue || !pCreateImage || !pDestroyImage ||
            !pGetImgMemReq || !pBindImgMem || !pCreateImgView || !pDestroyImageView ||
            !pCreateBuffer || !pDestroyBuffer || !pGetBufMemReq || !pBindBufMem ||
            !pAllocMem || !pFreeMemory || !pMapMem || !pUnmapMem ||
            !pCreateRP || !pDestroyRenderPass || !pCreateFB || !pDestroyFramebuffer ||
            !pCreateShaderMod || !pDestroyShaderModule || !pCreatePipeLayout || !pDestroyPipeLayout ||
            !pCreateGraphicsPipes || !pDestroyPipeline || !pCreatePool || !pDestroyCommandPool ||
            !pAllocCB || !pFreeCommandBuffers || !pBeginCB || !pEndCB ||
            !pCmdBeginRP || !pCmdEndRP || !pCmdBindPipe || !pCmdBindVB || !pCmdDraw ||
            !pCmdCopyImgToBuf || !pQueueSubmit || !pQueueWaitIdle) {
            break;
        }

        pGetDeviceQueue(device, graphics_qfam, 0u, &queue);
        if (!queue) break;

        // 1. 离屏 RGBA8 图像 + ImageView + RenderPass + Framebuffer
        VkImageCreateInfo img_ci{
            kVkSTypeImageCreateInfo, nullptr, 0u, kVkImageType2D, kVkFormatR8G8B8A8Unorm,
            VkExtent3D{w, h, 1u}, 1u, 1u, kVkSampleCount1Bit, kVkImageTilingOptimal,
            kVkImageUsageColorAttachmentBit | kVkImageUsageTransferSrcBit,
            kVkSharingModeExclusive, 0u, nullptr, kVkImageLayoutUndefined
        };
        if (pCreateImage(device, &img_ci, nullptr, &image) != kVkSuccess || image == kVkNullHandle) break;
        VkMemoryRequirements img_req{};
        pGetImgMemReq(device, image, &img_req);
        uint32_t img_mem_idx = 0u;
        if (!vk_find_memory_type(mem_props, img_req.memoryTypeBits, kVkMemoryPropertyDeviceLocalBit, img_mem_idx) &&
            !vk_find_memory_type(mem_props, img_req.memoryTypeBits, 0u, img_mem_idx)) break;
        VkMemoryAllocateInfo img_alloc{kVkSTypeMemoryAllocateInfo, nullptr, img_req.size, img_mem_idx};
        if (pAllocMem(device, &img_alloc, nullptr, &image_mem) != kVkSuccess || image_mem == kVkNullHandle) break;
        if (pBindImgMem(device, image, image_mem, 0ull) != kVkSuccess) break;

        VkImageViewCreateInfo view_ci{
            kVkSTypeImageViewCreateInfo, nullptr, 0u, image, kVkImageViewType2D, kVkFormatR8G8B8A8Unorm,
            VkComponentMapping{kVkComponentSwizzleIdentity, kVkComponentSwizzleIdentity,
                               kVkComponentSwizzleIdentity, kVkComponentSwizzleIdentity},
            VkImageSubresourceRange{kVkImageAspectColorBit, 0u, 1u, 0u, 1u}
        };
        if (pCreateImgView(device, &view_ci, nullptr, &image_view) != kVkSuccess || image_view == kVkNullHandle) break;

        VkAttachmentDescription color_att{
            0u, kVkFormatR8G8B8A8Unorm, kVkSampleCount1Bit,
            kVkAttachmentLoadOpClear, kVkAttachmentStoreOpStore,
            kVkAttachmentLoadOpDontCare, kVkAttachmentStoreOpDontCare,
            kVkImageLayoutUndefined, kVkImageLayoutTransferSrcOptimal
        };
        VkAttachmentReference color_ref{0u, kVkImageLayoutColorAttachmentOptimal};
        VkSubpassDescription subpass{
            0u, kVkPipelineBindPointGraphics, 0u, nullptr, 1u, &color_ref, nullptr, nullptr, 0u, nullptr
        };
        VkSubpassDependency dep{
            0u, kVkSubpassExternal,
            kVkPipelineStageColorAttachmentOutputBit, kVkPipelineStageTransferBit,
            kVkAccessColorAttachmentWriteBit, kVkAccessTransferReadBit, 0u
        };
        VkRenderPassCreateInfo rp_ci{kVkSTypeRenderPassCreateInfo, nullptr, 0u, 1u, &color_att, 1u, &subpass, 1u, &dep};
        if (pCreateRP(device, &rp_ci, nullptr, &render_pass) != kVkSuccess || render_pass == kVkNullHandle) break;

        VkFramebufferCreateInfo fb_ci{kVkSTypeFramebufferCreateInfo, nullptr, 0u, render_pass, 1u, &image_view, w, h, 1u};
        if (pCreateFB(device, &fb_ci, nullptr, &framebuffer) != kVkSuccess || framebuffer == kVkNullHandle) break;

        // 2. 从内嵌 SPIR-V 1.0 二进制创建 Vertex / Fragment VkShaderModule + VkPipeline
        VkShaderModuleCreateInfo vs_ci{kVkSTypeShaderModuleCreateInfo, nullptr, 0u, sizeof(kEmbeddedVertSpv), kEmbeddedVertSpv};
        VkShaderModuleCreateInfo fs_ci{kVkSTypeShaderModuleCreateInfo, nullptr, 0u, sizeof(kEmbeddedFragSpv), kEmbeddedFragSpv};
        if (pCreateShaderMod(device, &vs_ci, nullptr, &vert_mod) != kVkSuccess || vert_mod == kVkNullHandle) break;
        if (pCreateShaderMod(device, &fs_ci, nullptr, &frag_mod) != kVkSuccess || frag_mod == kVkNullHandle) break;

        VkPipelineLayoutCreateInfo pl_ci{kVkSTypePipelineLayoutCreateInfo, nullptr, 0u, 0u, nullptr, 0u, nullptr};
        if (pCreatePipeLayout(device, &pl_ci, nullptr, &pipe_layout) != kVkSuccess || pipe_layout == kVkNullHandle) break;

        VkPipelineShaderStageCreateInfo stages[2]{
            {kVkSTypePipelineShaderStageCreateInfo, nullptr, 0u, kVkShaderStageVertexBit, vert_mod, "main", nullptr},
            {kVkSTypePipelineShaderStageCreateInfo, nullptr, 0u, kVkShaderStageFragmentBit, frag_mod, "main", nullptr},
        };
        VkVertexInputBindingDescription vib{0u, static_cast<uint32_t>(sizeof(VkDrawVert)), kVkVertexInputRateVertex};
        VkVertexInputAttributeDescription vias[2]{
            {0u, 0u, kVkFormatR32G32Sfloat, 0u},
            {1u, 0u, kVkFormatR32G32B32A32Sfloat, static_cast<uint32_t>(2u * sizeof(float))},
        };
        VkPipelineVertexInputStateCreateInfo vi_ci{
            kVkSTypePipelineVertexInputStateCreateInfo, nullptr, 0u, 1u, &vib, 2u, vias
        };
        VkPipelineInputAssemblyStateCreateInfo ia_ci{
            kVkSTypePipelineInputAssemblyStateCreateInfo, nullptr, 0u, kVkPrimitiveTopologyTriangleList, 0u
        };
        VkViewport vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
        VkRect2D scissor{VkOffset2D{0, 0}, VkExtent2D{w, h}};
        VkPipelineViewportStateCreateInfo vp_ci{
            kVkSTypePipelineViewportStateCreateInfo, nullptr, 0u, 1u, &vp, 1u, &scissor
        };
        VkPipelineRasterizationStateCreateInfo rs_ci{
            kVkSTypePipelineRasterizationStateCreateInfo, nullptr, 0u,
            0u, 0u, kVkPolygonModeFill, kVkCullModeNone, kVkFrontFaceCounterClockwise,
            0u, 0.0f, 0.0f, 0.0f, 1.0f
        };
        VkPipelineMultisampleStateCreateInfo ms_ci{
            kVkSTypePipelineMultisampleStateCreateInfo, nullptr, 0u,
            kVkSampleCount1Bit, 0u, 1.0f, nullptr, 0u, 0u
        };
        VkPipelineColorBlendAttachmentState cb_att{
            alpha_blend ? 1u : 0u,
            kVkBlendFactorSrcAlpha, kVkBlendFactorOneMinusSrcAlpha, kVkBlendOpAdd,
            kVkBlendFactorOne, kVkBlendFactorOneMinusSrcAlpha, kVkBlendOpAdd,
            kVkColorComponentAllBits
        };
        VkPipelineColorBlendStateCreateInfo cb_state{
            kVkSTypePipelineColorBlendStateCreateInfo, nullptr, 0u, 0u, 0u, 1u, &cb_att, {0.f, 0.f, 0.f, 0.f}
        };
        VkGraphicsPipelineCreateInfo gp_ci{
            kVkSTypeGraphicsPipelineCreateInfo, nullptr, 0u,
            2u, stages, &vi_ci, &ia_ci, nullptr, &vp_ci, &rs_ci, &ms_ci, nullptr, &cb_state, nullptr,
            pipe_layout, render_pass, 0u, kVkNullHandle, -1
        };
        if (pCreateGraphicsPipes(device, kVkNullHandle, 1u, &gp_ci, nullptr, &graphics_pipe) != kVkSuccess ||
            graphics_pipe == kVkNullHandle) break;

        // 3. 创建顶点缓冲与 Staging 回读缓冲
        const VkDeviceSize vb_bytes = static_cast<VkDeviceSize>(verts.size()) * sizeof(VkDrawVert);
        VkBufferCreateInfo vb_ci{
            kVkSTypeBufferCreateInfo, nullptr, 0u, vb_bytes, kVkBufferUsageVertexBufferBit,
            kVkSharingModeExclusive, 0u, nullptr
        };
        if (pCreateBuffer(device, &vb_ci, nullptr, &vertex_buf) != kVkSuccess || vertex_buf == kVkNullHandle) break;
        VkMemoryRequirements vb_req{};
        pGetBufMemReq(device, vertex_buf, &vb_req);
        uint32_t vb_mem_idx = 0u;
        bool vb_coherent = true;
        if (!vk_find_memory_type(mem_props, vb_req.memoryTypeBits,
                                 kVkMemoryPropertyHostVisibleBit | kVkMemoryPropertyHostCoherentBit, vb_mem_idx)) {
            vb_coherent = false;
            if (!vk_find_memory_type(mem_props, vb_req.memoryTypeBits, kVkMemoryPropertyHostVisibleBit, vb_mem_idx)) break;
        }
        VkMemoryAllocateInfo vb_alloc{kVkSTypeMemoryAllocateInfo, nullptr, vb_req.size, vb_mem_idx};
        if (pAllocMem(device, &vb_alloc, nullptr, &vertex_mem) != kVkSuccess || vertex_mem == kVkNullHandle) break;
        if (pBindBufMem(device, vertex_buf, vertex_mem, 0ull) != kVkSuccess) break;
        {
            void* vb_map = nullptr;
            if (pMapMem(device, vertex_mem, 0ull, vb_bytes, 0u, &vb_map) != kVkSuccess || !vb_map) break;
            memcpy(vb_map, verts.data(), static_cast<size_t>(vb_bytes));
            if (!vb_coherent && pFlushMem) {
                VkMappedMemoryRange rng{kVkSTypeMappedMemoryRange, nullptr, vertex_mem, 0ull, kVkWholeSize};
                pFlushMem(device, 1u, &rng);
            }
            pUnmapMem(device, vertex_mem);
        }

        const VkDeviceSize byte_size = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4ull;
        VkBufferCreateInfo sb_ci{
            kVkSTypeBufferCreateInfo, nullptr, 0u, byte_size, kVkBufferUsageTransferDstBit,
            kVkSharingModeExclusive, 0u, nullptr
        };
        if (pCreateBuffer(device, &sb_ci, nullptr, &staging_buf) != kVkSuccess || staging_buf == kVkNullHandle) break;
        VkMemoryRequirements sb_req{};
        pGetBufMemReq(device, staging_buf, &sb_req);
        uint32_t sb_mem_idx = 0u;
        bool sb_coherent = true;
        if (!vk_find_memory_type(mem_props, sb_req.memoryTypeBits,
                                 kVkMemoryPropertyHostVisibleBit | kVkMemoryPropertyHostCoherentBit, sb_mem_idx)) {
            sb_coherent = false;
            if (!vk_find_memory_type(mem_props, sb_req.memoryTypeBits, kVkMemoryPropertyHostVisibleBit, sb_mem_idx)) break;
        }
        VkMemoryAllocateInfo sb_alloc{kVkSTypeMemoryAllocateInfo, nullptr, sb_req.size, sb_mem_idx};
        if (pAllocMem(device, &sb_alloc, nullptr, &staging_mem) != kVkSuccess || staging_mem == kVkNullHandle) break;
        if (pBindBufMem(device, staging_buf, staging_mem, 0ull) != kVkSuccess) break;

        // 4. CommandPool + CommandBuffer 录制 Clear -> BindPipeline -> BindVertexBuffers -> Draw -> CopyImageToBuffer
        VkCommandPoolCreateInfo pool_ci{kVkSTypeCommandPoolCreateInfo, nullptr, kVkCommandPoolCreateTransientBit, graphics_qfam};
        if (pCreatePool(device, &pool_ci, nullptr, &cmd_pool) != kVkSuccess || cmd_pool == kVkNullHandle) break;
        VkCommandBufferAllocateInfo cb_ai{kVkSTypeCommandBufferAllocateInfo, nullptr, cmd_pool, kVkCommandBufferLevelPrimary, 1u};
        if (pAllocCB(device, &cb_ai, &cmd_buf) != kVkSuccess || !cmd_buf) break;

        VkCommandBufferBeginInfo cb_bi{kVkSTypeCommandBufferBeginInfo, nullptr, kVkCommandBufferUsageOneTimeSubmitBit, nullptr};
        if (pBeginCB(cmd_buf, &cb_bi) != kVkSuccess) break;

        VkClearValue clear_val{};
        clear_val.color.float32[0] = clamp_unit_f32(r);
        clear_val.color.float32[1] = clamp_unit_f32(g);
        clear_val.color.float32[2] = clamp_unit_f32(b);
        clear_val.color.float32[3] = clamp_unit_f32(a);
        VkRenderPassBeginInfo rp_bi{
            kVkSTypeRenderPassBeginInfo, nullptr, render_pass, framebuffer,
            VkRect2D{VkOffset2D{0, 0}, VkExtent2D{w, h}}, 1u, &clear_val
        };
        pCmdBeginRP(cmd_buf, &rp_bi, kVkSubpassContentsInline);
        pCmdBindPipe(cmd_buf, kVkPipelineBindPointGraphics, graphics_pipe);
        const VkDeviceSize vb_off = 0ull;
        pCmdBindVB(cmd_buf, 0u, 1u, &vertex_buf, &vb_off);
        pCmdDraw(cmd_buf, static_cast<uint32_t>(verts.size()), 1u, 0u, 0u);
        pCmdEndRP(cmd_buf);

        VkBufferImageCopy copy_reg{
            0ull, 0u, 0u,
            VkImageSubresourceLayers{kVkImageAspectColorBit, 0u, 0u, 1u},
            VkOffset3D{0, 0, 0}, VkExtent3D{w, h, 1u}
        };
        pCmdCopyImgToBuf(cmd_buf, image, kVkImageLayoutTransferSrcOptimal, staging_buf, 1u, &copy_reg);
        if (pEndCB(cmd_buf) != kVkSuccess) break;

        VkSubmitInfo submit_info{kVkSTypeSubmitInfo, nullptr, 0u, nullptr, nullptr, 1u, &cmd_buf, 0u, nullptr};
        if (pQueueSubmit(queue, 1u, &submit_info, kVkNullHandle) != kVkSuccess) break;
        if (pQueueWaitIdle(queue) != kVkSuccess) break;

        void* mapped = nullptr;
        if (pMapMem(device, staging_mem, 0ull, byte_size, 0u, &mapped) != kVkSuccess || !mapped) break;
        if (!sb_coherent && pInvalidateMem) {
            VkMappedMemoryRange rng{kVkSTypeMappedMemoryRange, nullptr, staging_mem, 0ull, kVkWholeSize};
            pInvalidateMem(device, 1u, &rng);
        }
        out_rgba.resize(static_cast<size_t>(byte_size));
        memcpy(out_rgba.data(), mapped, static_cast<size_t>(byte_size));
        pUnmapMem(device, staging_mem);
        ok = true;
    } while (false);

    if (device) {
        if (cmd_buf && cmd_pool != kVkNullHandle && pFreeCommandBuffers) pFreeCommandBuffers(device, cmd_pool, 1u, &cmd_buf);
        if (cmd_pool != kVkNullHandle && pDestroyCommandPool) pDestroyCommandPool(device, cmd_pool, nullptr);
        if (graphics_pipe != kVkNullHandle && pDestroyPipeline) pDestroyPipeline(device, graphics_pipe, nullptr);
        if (pipe_layout != kVkNullHandle && pDestroyPipeLayout) pDestroyPipeLayout(device, pipe_layout, nullptr);
        if (frag_mod != kVkNullHandle && pDestroyShaderModule) pDestroyShaderModule(device, frag_mod, nullptr);
        if (vert_mod != kVkNullHandle && pDestroyShaderModule) pDestroyShaderModule(device, vert_mod, nullptr);
        if (framebuffer != kVkNullHandle && pDestroyFramebuffer) pDestroyFramebuffer(device, framebuffer, nullptr);
        if (render_pass != kVkNullHandle && pDestroyRenderPass) pDestroyRenderPass(device, render_pass, nullptr);
        if (image_view != kVkNullHandle && pDestroyImageView) pDestroyImageView(device, image_view, nullptr);
        if (image != kVkNullHandle && pDestroyImage) pDestroyImage(device, image, nullptr);
        if (image_mem != kVkNullHandle && pFreeMemory) pFreeMemory(device, image_mem, nullptr);
        if (vertex_buf != kVkNullHandle && pDestroyBuffer) pDestroyBuffer(device, vertex_buf, nullptr);
        if (vertex_mem != kVkNullHandle && pFreeMemory) pFreeMemory(device, vertex_mem, nullptr);
        if (staging_buf != kVkNullHandle && pDestroyBuffer) pDestroyBuffer(device, staging_buf, nullptr);
        if (staging_mem != kVkNullHandle && pFreeMemory) pFreeMemory(device, staging_mem, nullptr);
        if (pDestroyDevice) pDestroyDevice(device, nullptr);
    }
    if (instance && pDestroyInstance) pDestroyInstance(instance, nullptr);
    return ok;
}

namespace {

void* make_mtl_nsstring(const std::string& text) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSString")) : nullptr;
    auto* s = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (s) s->text = text;
    return s;
}

bool is_msl_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_msl_ident_char(char c) {
    return is_msl_ident_start(c) || (c >= '0' && c <= '9');
}

void parse_msl_functions(const std::string& src, std::vector<std::pair<std::string, uint64_t>>& out) {
    out.clear();
    const size_t n = src.size();
    size_t i = 0;
    auto skip_ws_and_comments = [&](size_t& pos) {
        while (pos < n) {
            char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else if (c == '/' && pos + 1 < n && src[pos + 1] == '/') {
                pos += 2;
                while (pos < n && src[pos] != '\n') ++pos;
            } else if (c == '/' && pos + 1 < n && src[pos + 1] == '*') {
                pos += 2;
                while (pos + 1 < n && !(src[pos] == '*' && src[pos + 1] == '/')) ++pos;
                if (pos + 1 < n) pos += 2;
            } else {
                break;
            }
        }
    };

    while (i < n) {
        skip_ws_and_comments(i);
        if (i >= n) break;
        if (src[i] == '"' || src[i] == '\'') {
            char q = src[i++];
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1 < n) ++i;
                ++i;
            }
            if (i < n) ++i;
            continue;
        }
        if (!is_msl_ident_start(src[i])) {
            ++i;
            continue;
        }
        const size_t tok_start = i;
        while (i < n && is_msl_ident_char(src[i])) ++i;
        const std::string tok = src.substr(tok_start, i - tok_start);
        uint64_t stage = 0u;
        if (tok == "vertex") stage = 1u;
        else if (tok == "fragment") stage = 2u;
        else if (tok == "kernel") stage = 3u;
        if (stage == 0u) continue;

        // Scan forward until '(' to grab the function identifier right before '('
        std::string last_ident;
        size_t j = i;
        int angle_depth = 0;
        while (j < n) {
            skip_ws_and_comments(j);
            if (j >= n) break;
            char c = src[j];
            if (c == ';') break;
            if (c == '{') break;
            if (c == '<') { ++angle_depth; ++j; continue; }
            if (c == '>') { if (angle_depth > 0) --angle_depth; ++j; continue; }
            if (c == '(' && angle_depth == 0) {
                if (!last_ident.empty()) {
                    bool dup = false;
                    for (const auto& kv : out) {
                        if (kv.first == last_ident) { dup = true; break; }
                    }
                    if (!dup) out.emplace_back(last_ident, stage);
                }
                break;
            }
            if (is_msl_ident_start(c)) {
                const size_t id_s = j;
                while (j < n && is_msl_ident_char(src[j])) ++j;
                if (angle_depth == 0) {
                    last_ident = src.substr(id_s, j - id_s);
                }
            } else {
                ++j;
            }
        }
    }
}

void* imp_MTLDevice_name(void*, const char*) {
    return make_mtl_nsstring(g_gpu_name);
}

int imp_MTLDevice_supportsVulkanHardware(void*, const char*) {
    probe_host_vulkan();
    return g_vk_hw_supported ? 1 : 0;
}

void* imp_MTLDevice_newLibraryWithSource(void*, const char*, void* ns_source, void*, void** out_error) {
    if (out_error) *out_error = nullptr;
    auto* lib = new BirMtlLibraryObj();
    lib->hdr.isa = g_mtl_lib_cls;
    lib->source = nsstring_to_cstr(ns_source);
    lib->is_default = false;
    parse_msl_functions(lib->source, lib->functions);
    return lib;
}

void* imp_MTLDevice_newDefaultLibrary(void* self, const char* sel) {
    (void)self; (void)sel;
    auto* lib = new BirMtlLibraryObj();
    lib->hdr.isa = g_mtl_lib_cls;
    lib->is_default = true;
    lib->source = "vertex float4 vertex_main() { return float4(0); }\n"
                  "fragment float4 fragment_main() { return float4(1); }\n";
    lib->functions.emplace_back("vertex_main", 1u);
    lib->functions.emplace_back("fragment_main", 2u);
    return lib;
}

void* imp_MTLDevice_newDefaultLibraryWithBundle(void* self, const char* sel, void* bundle, void** out_error) {
    if (out_error) *out_error = nullptr;
    void* r = imp_MTLDevice_newDefaultLibrary(self, sel);
    bir_diag_log(BIR_DIAG_WARN, "metal", "newDefaultLibraryWithBundle bundle=%p result=%p", bundle, r);
    return r;
}

void* imp_MTLDevice_newLibraryWithURL(void* self, const char* sel, void* url, void** out_error) {
    (void)url;
    if (out_error) *out_error = nullptr;
    return imp_MTLDevice_newDefaultLibrary(self, sel);
}

void* imp_MTLDevice_newRenderPipelineState(void*, const char*, void* desc_ptr, void** out_error) {
    if (out_error) *out_error = nullptr;
    auto* pso = new BirMtlPipelineStateObj();
    pso->hdr.isa = g_mtl_pipe_state_cls;
    if (desc_ptr) {
        auto* d = static_cast<BirMtlPipelineDescObj*>(desc_ptr);
        pso->vertex_fn = d->vertex_fn;
        pso->fragment_fn = d->fragment_fn;
        pso->label = d->label;
        if (d->color_attachments && d->color_attachments->slots[0]) {
            pso->color_pixel_format = d->color_attachments->slots[0]->pixel_format;
            pso->blending_enabled = d->color_attachments->slots[0]->blending_enabled;
        }
    }
    return pso;
}

void* imp_MTLDevice_newRenderPipelineStateNoErr(void* self, const char* sel, void* desc_ptr) {
    return imp_MTLDevice_newRenderPipelineState(self, sel, desc_ptr, nullptr);
}

void* imp_MTLLibrary_newFunctionWithName(void* self, const char*, void* ns_name) {
    if (!self || !ns_name) return nullptr;
    const char* cname = nsstring_to_cstr(ns_name);
    if (!cname || !cname[0]) return nullptr;
    auto* lib = static_cast<BirMtlLibraryObj*>(self);

    uint64_t found_stage = 0u;
    bool found = false;
    for (const auto& kv : lib->functions) {
        if (kv.first == cname) {
            found_stage = kv.second;
            found = true;
            break;
        }
    }
    if (!found) {
        if (lib->is_default) {
            found = true;
        } else if (!lib->source.empty()) {
            // Fallback: check whole-identifier match inside MSL source
            const std::string needle(cname);
            size_t pos = lib->source.find(needle);
            while (pos != std::string::npos) {
                const bool left_ok = (pos == 0) || !is_msl_ident_char(lib->source[pos - 1]);
                const size_t end = pos + needle.size();
                const bool right_ok = (end >= lib->source.size()) || !is_msl_ident_char(lib->source[end]);
                if (left_ok && right_ok) {
                    found = true;
                    break;
                }
                pos = lib->source.find(needle, pos + 1);
            }
        }
    }
    if (!found) return nullptr;

    auto* fn = new BirMtlFunctionObj();
    fn->hdr.isa = g_mtl_fn_cls;
    fn->name = cname;
    fn->function_type = found_stage;
    fn->source = lib->source;
    return fn;
}

void* imp_MTLLibrary_source(void* self, const char*) {
    return make_mtl_nsstring(self ? static_cast<BirMtlLibraryObj*>(self)->source : "");
}

void* imp_MTLFunction_name(void* self, const char*) {
    return make_mtl_nsstring(self ? static_cast<BirMtlFunctionObj*>(self)->name : "");
}

uint64_t imp_MTLFunction_type(void* self, const char*) {
    return self ? static_cast<BirMtlFunctionObj*>(self)->function_type : 0u;
}

void imp_MTLColorAttach_setPixelFormat(void* self, const char*, uint64_t fmt) {
    if (self) static_cast<BirMtlColorAttachDescObj*>(self)->pixel_format = fmt;
}
uint64_t imp_MTLColorAttach_pixelFormat(void* self, const char*) {
    return self ? static_cast<BirMtlColorAttachDescObj*>(self)->pixel_format : 0u;
}
void imp_MTLColorAttach_setBlendingEnabled(void* self, const char*, int enabled) {
    if (self) static_cast<BirMtlColorAttachDescObj*>(self)->blending_enabled = (enabled != 0);
}
int imp_MTLColorAttach_isBlendingEnabled(void* self, const char*) {
    return (self && static_cast<BirMtlColorAttachDescObj*>(self)->blending_enabled) ? 1 : 0;
}

void* imp_MTLColorAttachArr_atIndex(void* self, const char*, uint64_t idx) {
    if (!self || idx >= 8u) return nullptr;
    auto* arr = static_cast<BirMtlColorAttachArrayObj*>(self);
    if (!arr->slots[idx]) {
        auto* att = new BirMtlColorAttachDescObj();
        att->hdr.isa = g_mtl_color_att_cls;
        arr->slots[idx] = att;
    }
    return arr->slots[idx];
}

void* imp_MTLPipeDesc_alloc(void*, const char*) {
    auto* d = new BirMtlPipelineDescObj();
    d->hdr.isa = g_mtl_pipe_desc_cls;
    auto* arr = new BirMtlColorAttachArrayObj();
    arr->hdr.isa = g_mtl_color_att_arr_cls;
    auto* att0 = new BirMtlColorAttachDescObj();
    att0->hdr.isa = g_mtl_color_att_cls;
    arr->slots[0] = att0;
    d->color_attachments = arr;
    return d;
}
void* imp_MTLPipeDesc_init(void* self, const char*) { return self; }
void imp_MTLPipeDesc_setVertexFn(void* self, const char*, void* fn) {
    if (self) static_cast<BirMtlPipelineDescObj*>(self)->vertex_fn = static_cast<BirMtlFunctionObj*>(fn);
}
void* imp_MTLPipeDesc_vertexFn(void* self, const char*) {
    return self ? static_cast<BirMtlPipelineDescObj*>(self)->vertex_fn : nullptr;
}
void imp_MTLPipeDesc_setFragmentFn(void* self, const char*, void* fn) {
    if (self) static_cast<BirMtlPipelineDescObj*>(self)->fragment_fn = static_cast<BirMtlFunctionObj*>(fn);
}
void* imp_MTLPipeDesc_fragmentFn(void* self, const char*) {
    return self ? static_cast<BirMtlPipelineDescObj*>(self)->fragment_fn : nullptr;
}
void* imp_MTLPipeDesc_colorAttachments(void* self, const char*) {
    return self ? static_cast<BirMtlPipelineDescObj*>(self)->color_attachments : nullptr;
}
void imp_MTLPipeDesc_setColorFmt(void* self, const char*, uint64_t fmt) {
    if (!self) return;
    auto* d = static_cast<BirMtlPipelineDescObj*>(self);
    if (d->color_attachments && d->color_attachments->slots[0]) {
        d->color_attachments->slots[0]->pixel_format = fmt;
    }
}
uint64_t imp_MTLPipeDesc_colorFmt(void* self, const char*) {
    if (!self) return 0u;
    auto* d = static_cast<BirMtlPipelineDescObj*>(self);
    if (d->color_attachments && d->color_attachments->slots[0]) {
        return d->color_attachments->slots[0]->pixel_format;
    }
    return 0u;
}
void imp_MTLPipeDesc_setLabel(void* self, const char*, void* ns_lbl) {
    if (self) static_cast<BirMtlPipelineDescObj*>(self)->label = nsstring_to_cstr(ns_lbl);
}
void* imp_MTLPipeDesc_label(void* self, const char*) {
    return make_mtl_nsstring(self ? static_cast<BirMtlPipelineDescObj*>(self)->label : "");
}

void* imp_MTLPipeState_label(void* self, const char*) {
    return make_mtl_nsstring(self ? static_cast<BirMtlPipelineStateObj*>(self)->label : "");
}
void* imp_MTLPipeState_vertexFn(void* self, const char*) {
    return self ? static_cast<BirMtlPipelineStateObj*>(self)->vertex_fn : nullptr;
}
void* imp_MTLPipeState_fragmentFn(void* self, const char*) {
    return self ? static_cast<BirMtlPipelineStateObj*>(self)->fragment_fn : nullptr;
}

void* imp_MTLDevice_newQueue(void*, const char*) {
    void* r = objc_alloc_object(g_mtl_queue_cls);
    bir_diag_log(BIR_DIAG_WARN, "metal", "newQueue cls=%p result=%p", g_mtl_queue_cls, r);
    return r;
}

void* imp_MTLDevice_newBufLen(void*, const char*, uint64_t length, uint64_t) {
    auto* b = new BirMtlBufferObj(); b->hdr.isa = g_mtl_buf_cls; b->storage.resize((size_t)length, 0); return b;
}

void* imp_MTLDevice_newBufBytes(void*, const char*, const void* src, uint64_t length, uint64_t) {
    auto* b = new BirMtlBufferObj(); b->hdr.isa = g_mtl_buf_cls; b->storage.resize((size_t)length, 0);
    if (src && length) memcpy(b->storage.data(), src, (size_t)length);
    return b;
}

void* imp_MTLDevice_newTexture(void*, const char*, void* desc_ptr) {
    auto* tex = new BirMtlTextureObj();
    tex->hdr.isa = g_mtl_tex_cls;
    uint64_t w = 1, h = 1, fmt = 70;
    if (desc_ptr) {
        auto* d = static_cast<BirMtlTexDescObj*>(desc_ptr);
        w = d->width;
        h = d->height;
        fmt = d->pixel_format;
    }
    if (w > 16384u) w = 16384u;
    if (h > 16384u) h = 16384u;
    tex->width = static_cast<uint32_t>(w);
    tex->height = static_cast<uint32_t>(h);
    tex->pixel_format = fmt;
    tex->rgba.assign(static_cast<size_t>(tex->width) * static_cast<size_t>(tex->height) * 4u, 0u);
    return tex;
}

void* imp_MTLTexDesc_alloc(void*, const char*) {
    auto* d = new BirMtlTexDescObj();
    d->hdr.isa = g_mtl_tex_desc_cls;
    return d;
}
void* imp_MTLTexDesc_2d(void*, const char*, uint64_t pixelFormat, uint64_t width, uint64_t height, int mipmapped) {
    auto* d = new BirMtlTexDescObj();
    d->hdr.isa = g_mtl_tex_desc_cls;
    d->pixel_format = pixelFormat;
    d->width = width;
    d->height = height;
    d->mipmapped = (mipmapped != 0);
    return d;
}
uint64_t imp_MTLTexDesc_width(void* self, const char*)  { return self ? static_cast<BirMtlTexDescObj*>(self)->width : 0u; }
uint64_t imp_MTLTexDesc_height(void* self, const char*) { return self ? static_cast<BirMtlTexDescObj*>(self)->height : 0u; }
uint64_t imp_MTLTexDesc_fmt(void* self, const char*)    { return self ? static_cast<BirMtlTexDescObj*>(self)->pixel_format : 0u; }
void imp_MTLTexDesc_setWidth(void* self, const char*, uint64_t w)  { if (self) static_cast<BirMtlTexDescObj*>(self)->width = w; }
void imp_MTLTexDesc_setHeight(void* self, const char*, uint64_t h) { if (self) static_cast<BirMtlTexDescObj*>(self)->height = h; }
void imp_MTLTexDesc_setFmt(void* self, const char*, uint64_t fmt)  { if (self) static_cast<BirMtlTexDescObj*>(self)->pixel_format = fmt; }

uint64_t imp_MTLTex_width(void* self, const char*)  { return self ? static_cast<BirMtlTextureObj*>(self)->width : 0u; }
uint64_t imp_MTLTex_height(void* self, const char*) { return self ? static_cast<BirMtlTextureObj*>(self)->height : 0u; }
uint64_t imp_MTLTex_fmt(void* self, const char*)    { return self ? static_cast<BirMtlTextureObj*>(self)->pixel_format : 0u; }
uint8_t* imp_MTLTex_pixelData(void* self, const char*) {
    if (!self) return nullptr;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    return tex->rgba.empty() ? nullptr : tex->rgba.data();
}

void imp_MTLTex_replaceRegion(void* self, const char*, const BirMtlRegion* region,
                              uint64_t, const void* bytes, uint64_t bytesPerRow) {
    if (!self || !bytes) return;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    if (tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;

    uint64_t ox = 0, oy = 0, rw = tex->width, rh = tex->height;
    if (region) {
        ox = region->ox;
        oy = region->oy;
        rw = region->w;
        rh = region->h;
    }
    if (ox >= tex->width || oy >= tex->height || rw == 0 || rh == 0) return;
    if (rw > tex->width - ox) rw = tex->width - ox;
    if (rh > tex->height - oy) rh = tex->height - oy;

    const size_t tex_stride = static_cast<size_t>(tex->width) * 4u;
    const size_t src_stride = (bytesPerRow > 0u) ? static_cast<size_t>(bytesPerRow)
                                                 : static_cast<size_t>(rw) * 4u;
    const size_t row_bytes = std::min(static_cast<size_t>(rw) * 4u, src_stride);
    const auto* src = static_cast<const uint8_t*>(bytes);
    for (uint64_t y = 0; y < rh; ++y) {
        const size_t dst_off = static_cast<size_t>(oy + y) * tex_stride + static_cast<size_t>(ox) * 4u;
        memcpy(tex->rgba.data() + dst_off, src + static_cast<size_t>(y) * src_stride, row_bytes);
    }
}

void imp_MTLTex_getBytes(void* self, const char*, void* bytes, uint64_t bytesPerRow,
                         const BirMtlRegion* region, uint64_t) {
    if (!self || !bytes) return;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    if (tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;

    uint64_t ox = 0, oy = 0, rw = tex->width, rh = tex->height;
    if (region) {
        ox = region->ox;
        oy = region->oy;
        rw = region->w;
        rh = region->h;
    }
    if (ox >= tex->width || oy >= tex->height || rw == 0 || rh == 0) return;
    if (rw > tex->width - ox) rw = tex->width - ox;
    if (rh > tex->height - oy) rh = tex->height - oy;

    const size_t tex_stride = static_cast<size_t>(tex->width) * 4u;
    const size_t dst_stride = (bytesPerRow > 0u) ? static_cast<size_t>(bytesPerRow)
                                                 : static_cast<size_t>(rw) * 4u;
    const size_t row_bytes = std::min(static_cast<size_t>(rw) * 4u, dst_stride);
    auto* dst = static_cast<uint8_t*>(bytes);
    for (uint64_t y = 0; y < rh; ++y) {
        const size_t src_off = static_cast<size_t>(oy + y) * tex_stride + static_cast<size_t>(ox) * 4u;
        memcpy(dst + static_cast<size_t>(y) * dst_stride, tex->rgba.data() + src_off, row_bytes);
    }
}

void* imp_MTLRPD_create(void*, const char*) {
    auto* d = new BirMtlRenderPassDescObj();
    d->hdr.isa = g_mtl_rpd_cls;
    return d;
}
void imp_MTLRPD_setColorTex(void* self, const char*, void* tex) {
    if (self) static_cast<BirMtlRenderPassDescObj*>(self)->color_texture = static_cast<BirMtlTextureObj*>(tex);
}
void* imp_MTLRPD_colorTex(void* self, const char*) {
    return self ? static_cast<BirMtlRenderPassDescObj*>(self)->color_texture : nullptr;
}
void imp_MTLRPD_setClearColor(void* self, const char*, double r, double g, double b, double a) {
    if (!self) return;
    auto* d = static_cast<BirMtlRenderPassDescObj*>(self);
    d->clear_r = r;
    d->clear_g = g;
    d->clear_b = b;
    d->clear_a = a;
}

uint8_t norm_to_u8(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    return static_cast<uint8_t>(v * 255.0 + 0.5);
}

void clear_mtl_texture(BirMtlTextureObj* tex, double r, double g, double b, double a) {
    if (!tex || tex->rgba.empty()) return;
    const uint8_t cr = norm_to_u8(r);
    const uint8_t cg = norm_to_u8(g);
    const uint8_t cb = norm_to_u8(b);
    const uint8_t ca = norm_to_u8(a);
    uint8_t* p = tex->rgba.data();
    const size_t n = tex->rgba.size();
    for (size_t i = 0; i + 3u < n; i += 4u) {
        p[i + 0u] = cr;
        p[i + 1u] = cg;
        p[i + 2u] = cb;
        p[i + 3u] = ca;
    }
}

struct RasterVert {
    float x = 0.f, y = 0.f;
    float r = 1.f, g = 1.f, b = 1.f, a = 1.f;
};

float tri_edge(float ax, float ay, float bx, float by, float px, float py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

void rasterize_ndc_triangle(BirMtlTextureObj* tex, RasterVert v0, RasterVert v1, RasterVert v2,
                            bool alpha_blend = false) {
    if (!tex || tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;
    const int W = static_cast<int>(tex->width);
    const int H = static_cast<int>(tex->height);
    const float fw = static_cast<float>(W);
    const float fh = static_cast<float>(H);

    auto to_screen = [fw, fh](RasterVert& v) {
        v.x = (v.x * 0.5f + 0.5f) * fw;
        v.y = (0.5f - v.y * 0.5f) * fh;
    };
    to_screen(v0);
    to_screen(v1);
    to_screen(v2);

    float area = tri_edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (std::fabs(area) < 1e-6f) return;
    if (area < 0.0f) {
        std::swap(v1, v2);
        area = -area;
    }
    const float inv_area = 1.0f / area;

    const float fminx = std::min(v0.x, std::min(v1.x, v2.x));
    const float fminy = std::min(v0.y, std::min(v1.y, v2.y));
    const float fmaxx = std::max(v0.x, std::max(v1.x, v2.x));
    const float fmaxy = std::max(v0.y, std::max(v1.y, v2.y));
    const int minx = std::max(0, static_cast<int>(std::floor(fminx)));
    const int miny = std::max(0, static_cast<int>(std::floor(fminy)));
    const int maxx = std::min(W - 1, static_cast<int>(std::ceil(fmaxx)));
    const int maxy = std::min(H - 1, static_cast<int>(std::ceil(fmaxy)));
    if (minx > maxx || miny > maxy) return;

    uint8_t* px_buf = tex->rgba.data();
    for (int py = miny; py <= maxy; ++py) {
        const float sy = static_cast<float>(py) + 0.5f;
        for (int px = minx; px <= maxx; ++px) {
            const float sx = static_cast<float>(px) + 0.5f;
            const float w0 = tri_edge(v1.x, v1.y, v2.x, v2.y, sx, sy);
            const float w1 = tri_edge(v2.x, v2.y, v0.x, v0.y, sx, sy);
            const float w2 = tri_edge(v0.x, v0.y, v1.x, v1.y, sx, sy);
            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                const float b0 = w0 * inv_area;
                const float b1 = w1 * inv_area;
                const float b2 = w2 * inv_area;
                const float sr = b0 * v0.r + b1 * v1.r + b2 * v2.r;
                const float sg = b0 * v0.g + b1 * v1.g + b2 * v2.g;
                const float sb = b0 * v0.b + b1 * v1.b + b2 * v2.b;
                const float sa = clamp_unit_f32(b0 * v0.a + b1 * v1.a + b2 * v2.a);
                const size_t idx = (static_cast<size_t>(py) * static_cast<size_t>(W) + static_cast<size_t>(px)) * 4u;
                if (alpha_blend && sa < 1.0f) {
                    const float inv_a = 1.0f - sa;
                    const float dr = static_cast<float>(px_buf[idx + 0u]) / 255.0f;
                    const float dg = static_cast<float>(px_buf[idx + 1u]) / 255.0f;
                    const float db = static_cast<float>(px_buf[idx + 2u]) / 255.0f;
                    const float da = static_cast<float>(px_buf[idx + 3u]) / 255.0f;
                    px_buf[idx + 0u] = norm_to_u8(sr * sa + dr * inv_a);
                    px_buf[idx + 1u] = norm_to_u8(sg * sa + dg * inv_a);
                    px_buf[idx + 2u] = norm_to_u8(sb * sa + db * inv_a);
                    px_buf[idx + 3u] = norm_to_u8(sa + da * inv_a);
                } else {
                    px_buf[idx + 0u] = norm_to_u8(sr);
                    px_buf[idx + 1u] = norm_to_u8(sg);
                    px_buf[idx + 2u] = norm_to_u8(sb);
                    px_buf[idx + 3u] = norm_to_u8(sa);
                }
            }
        }
    }
}

bool read_ndc_vertex(const uint8_t* base, size_t avail_bytes, uint64_t index,
                     size_t stride_floats, uint32_t corner_idx, RasterVert& out) {
    const size_t v_off = static_cast<size_t>(index) * stride_floats * sizeof(float);
    const size_t v_bytes = stride_floats * sizeof(float);
    if (v_off + v_bytes > avail_bytes) return false;
    float f[8]{};
    memcpy(f, base + v_off, v_bytes);
    float x = f[0];
    float y = f[1];
    if (stride_floats == 4u || stride_floats == 8u) {
        const float w = f[3];
        if (std::isfinite(w) && std::fabs(w) > 1e-6f) {
            x /= w;
            y /= w;
        }
    }
    if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1e4f || std::fabs(y) > 1e4f) {
        return false;
    }
    out.x = x;
    out.y = y;
    if (stride_floats == 6u) {
        out.r = f[2]; out.g = f[3]; out.b = f[4]; out.a = f[5];
    } else if (stride_floats == 8u) {
        out.r = f[4]; out.g = f[5]; out.b = f[6]; out.a = f[7];
    } else {
        // Classic Gouraud RGB vertex shading
        const uint32_t c = corner_idx % 3u;
        out.r = (c == 0u) ? 1.0f : 0.0f;
        out.g = (c == 1u) ? 1.0f : 0.0f;
        out.b = (c == 2u) ? 1.0f : 0.0f;
        out.a = 1.0f;
    }
    return true;
}

size_t infer_vertex_stride_floats(const uint8_t* base, size_t avail_bytes,
                                  uint64_t vertexStart, uint64_t needed) {
    const size_t n = static_cast<size_t>(needed);
    if (avail_bytes == n * 2u * sizeof(float)) return 2u;
    if (avail_bytes == n * 3u * sizeof(float)) return 3u;
    if (avail_bytes == n * 4u * sizeof(float)) return 4u;
    if (avail_bytes == n * 6u * sizeof(float)) return 6u;
    if (avail_bytes == n * 8u * sizeof(float)) return 8u;
    if (avail_bytes >= n * 4u * sizeof(float)) {
        // Distinguish float4 (w > 0 for first 3 vertices) from float2 inside an oversized buffer
        bool looks_float4 = true;
        for (uint64_t k = 0; k < 3u; ++k) {
            const size_t off = static_cast<size_t>(vertexStart + k) * 4u * sizeof(float) + 3u * sizeof(float);
            float w = 0.0f;
            memcpy(&w, base + off, sizeof(float));
            if (!std::isfinite(w) || w <= 0.0f || w > 1e4f) {
                looks_float4 = false;
                break;
            }
        }
        if (looks_float4) return 4u;
    }
    if (avail_bytes >= n * 2u * sizeof(float)) return 2u;
    return 0u;
}

void*    imp_MTLBuffer_contents(void* self, const char*) { return self ? static_cast<BirMtlBufferObj*>(self)->storage.data() : nullptr; }
uint64_t imp_MTLBuffer_length(void* self, const char*)   { return self ? static_cast<BirMtlBufferObj*>(self)->storage.size() : 0; }

void* imp_MTLQueue_cmdBuf(void*, const char*) {
    auto* cb = new BirMtlCmdBufObj(); cb->hdr.isa = g_mtl_cmdbuf_cls; return cb;
}

void* imp_MTLCmdBuf_renderEncoder(void* self, const char*, void* desc_ptr) {
    auto* enc = new BirMtlEncoderObj();
    enc->hdr.isa = g_mtl_enc_cls;
    enc->parent = static_cast<BirMtlCmdBufObj*>(self);
    if (desc_ptr) {
        auto* rpd = static_cast<BirMtlRenderPassDescObj*>(desc_ptr);
        enc->clear_r = static_cast<float>(rpd->clear_r);
        enc->clear_g = static_cast<float>(rpd->clear_g);
        enc->clear_b = static_cast<float>(rpd->clear_b);
        enc->clear_a = static_cast<float>(rpd->clear_a);
        if (rpd->color_texture) {
            auto* tex = rpd->color_texture;
            bool vk_ok = false;
            if (tex->width > 0u && tex->height > 0u) {
                std::vector<uint8_t> vk_rgba;
                const size_t expected_bytes =
                    static_cast<size_t>(tex->width) * static_cast<size_t>(tex->height) * 4u;
                if (try_vulkan_clear_renderpass(
                        tex->width, tex->height,
                        static_cast<float>(rpd->clear_r),
                        static_cast<float>(rpd->clear_g),
                        static_cast<float>(rpd->clear_b),
                        static_cast<float>(rpd->clear_a),
                        vk_rgba) &&
                    vk_rgba.size() == expected_bytes) {
                    tex->rgba = std::move(vk_rgba);
                    vk_ok = true;
                }
            }
            if (!vk_ok) {
                clear_mtl_texture(tex, rpd->clear_r, rpd->clear_g, rpd->clear_b, rpd->clear_a);
            }
            if (enc->parent && vk_ok) {
                enc->parent->executed_on_vulkan = true;
            }
            enc->color_target = tex;
        }
    }
    return enc;
}
void imp_MTLCmdBuf_commit(void* self, const char*) { if (self) static_cast<BirMtlCmdBufObj*>(self)->committed = true; }
void imp_MTLCmdBuf_wait(void*, const char*) {}
int imp_MTLCmdBuf_executedOnVulkan(void* self, const char*) {
    return (self && static_cast<BirMtlCmdBufObj*>(self)->executed_on_vulkan) ? 1 : 0;
}
int imp_MTLCmdBuf_vulkanPipelineUsed(void* self, const char*) {
    return (self && static_cast<BirMtlCmdBufObj*>(self)->vulkan_pipeline_used) ? 1 : 0;
}
int imp_MTLEnc_vulkanPipelineUsed(void* self, const char*) {
    return (self && static_cast<BirMtlEncoderObj*>(self)->vulkan_pipeline_used) ? 1 : 0;
}

bool read_fragment_uniform_rgba(const BirMtlEncoderObj* enc, float out_rgba[4]) {
    if (!enc) return false;
    for (size_t i = 0; i < 8u; ++i) {
        const uint8_t* ptr = nullptr;
        size_t avail = 0u;
        if (!enc->fragment_inline_bytes[i].empty()) {
            ptr = enc->fragment_inline_bytes[i].data();
            avail = enc->fragment_inline_bytes[i].size();
        } else if (enc->fragment_bufs[i]) {
            auto* fb = static_cast<BirMtlBufferObj*>(enc->fragment_bufs[i]);
            const uint64_t off = enc->fragment_offsets[i];
            if (off < fb->storage.size()) {
                ptr = fb->storage.data() + static_cast<size_t>(off);
                avail = fb->storage.size() - static_cast<size_t>(off);
            }
        }
        if (ptr && avail >= 3u * sizeof(float)) {
            float u[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            const size_t copy_n = (avail >= 4u * sizeof(float)) ? 4u * sizeof(float) : 3u * sizeof(float);
            memcpy(u, ptr, copy_n);
            if (std::isfinite(u[0]) && std::isfinite(u[1]) && std::isfinite(u[2]) && std::isfinite(u[3])) {
                out_rgba[0] = clamp_unit_f32(u[0]);
                out_rgba[1] = clamp_unit_f32(u[1]);
                out_rgba[2] = clamp_unit_f32(u[2]);
                out_rgba[3] = clamp_unit_f32(u[3]);
                return true;
            }
        }
    }
    return false;
}

void apply_frag_uniform_to_vert(RasterVert& v, const float frag_rgba[4], bool has_vertex_color) {
    if (has_vertex_color) {
        v.r *= frag_rgba[0];
        v.g *= frag_rgba[1];
        v.b *= frag_rgba[2];
        v.a *= frag_rgba[3];
    } else {
        v.r = frag_rgba[0];
        v.g = frag_rgba[1];
        v.b = frag_rgba[2];
        v.a = frag_rgba[3];
    }
}

void imp_MTLEnc_setPipelineState(void* self, const char*, void* pso) {
    if (self) static_cast<BirMtlEncoderObj*>(self)->pipeline_state = static_cast<BirMtlPipelineStateObj*>(pso);
}

void imp_MTLEnc_setVBuf(void* self, const char*, void* buf, uint64_t offset, uint64_t idx) {
    if (self && idx < 8u) {
        auto* enc = static_cast<BirMtlEncoderObj*>(self);
        enc->vertex_bufs[idx] = buf;
        enc->vertex_offsets[idx] = offset;
        enc->vertex_inline_bytes[idx].clear();
    }
}

void imp_MTLEnc_setVBytes(void* self, const char*, const void* bytes, uint64_t length, uint64_t idx) {
    if (self && idx < 8u) {
        auto* enc = static_cast<BirMtlEncoderObj*>(self);
        enc->vertex_bufs[idx] = nullptr;
        enc->vertex_offsets[idx] = 0u;
        if (bytes && length > 0u && length <= (1ull << 20)) {
            const auto* src = static_cast<const uint8_t*>(bytes);
            enc->vertex_inline_bytes[idx].assign(src, src + static_cast<size_t>(length));
        } else {
            enc->vertex_inline_bytes[idx].clear();
        }
    }
}

void imp_MTLEnc_setFBuf(void* self, const char*, void* buf, uint64_t offset, uint64_t idx) {
    if (self && idx < 8u) {
        auto* enc = static_cast<BirMtlEncoderObj*>(self);
        enc->fragment_bufs[idx] = buf;
        enc->fragment_offsets[idx] = offset;
        enc->fragment_inline_bytes[idx].clear();
    }
}

void imp_MTLEnc_setFBytes(void* self, const char*, const void* bytes, uint64_t length, uint64_t idx) {
    if (self && idx < 8u) {
        auto* enc = static_cast<BirMtlEncoderObj*>(self);
        enc->fragment_bufs[idx] = nullptr;
        enc->fragment_offsets[idx] = 0u;
        if (bytes && length > 0u && length <= (1ull << 20)) {
            const auto* src = static_cast<const uint8_t*>(bytes);
            enc->fragment_inline_bytes[idx].assign(src, src + static_cast<size_t>(length));
        } else {
            enc->fragment_inline_bytes[idx].clear();
        }
    }
}

void imp_MTLEnc_draw(void* self, const char*, uint64_t primitiveType, uint64_t vertexStart, uint64_t vertexCount) {
    if (!self) return;
    auto* enc = static_cast<BirMtlEncoderObj*>(self);
    if (enc->parent) enc->parent->draw_calls++;
    if (!enc->color_target || enc->color_target->width == 0 || enc->color_target->height == 0) return;
    if (vertexCount == 0u) return;

    float frag_rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const bool has_frag_tint = read_fragment_uniform_rgba(enc, frag_rgba);
    const bool alpha_blend = (enc->pipeline_state != nullptr && enc->pipeline_state->blending_enabled);
    if (alpha_blend) enc->pending_alpha_blend = true;

    auto record_vk_tri = [&](const RasterVert& a, const RasterVert& b, const RasterVert& c) {
        enc->pending_vk_verts.push_back(VkDrawVert{a.x, -a.y, a.r, a.g, a.b, a.a});
        enc->pending_vk_verts.push_back(VkDrawVert{b.x, -b.y, b.r, b.g, b.b, b.a});
        enc->pending_vk_verts.push_back(VkDrawVert{c.x, -c.y, c.r, c.g, c.b, c.a});
    };

    const uint8_t* vbase = nullptr;
    size_t vavail = 0u;
    if (!enc->vertex_inline_bytes[0].empty()) {
        vbase = enc->vertex_inline_bytes[0].data();
        vavail = enc->vertex_inline_bytes[0].size();
    } else if (enc->vertex_bufs[0]) {
        auto* vb = static_cast<BirMtlBufferObj*>(enc->vertex_bufs[0]);
        const uint64_t off = enc->vertex_offsets[0];
        if (off < vb->storage.size()) {
            vbase = vb->storage.data() + static_cast<size_t>(off);
            vavail = vb->storage.size() - static_cast<size_t>(off);
        }
    }

    bool drew_from_vbuf = false;
    if (vbase && vavail > 0u && vertexCount >= 3u &&
        vertexStart <= (1ull << 24) && vertexCount <= (1ull << 24)) {
        const uint64_t needed = vertexStart + vertexCount;
        const size_t stride_floats = infer_vertex_stride_floats(vbase, vavail, vertexStart, needed);
        if (stride_floats >= 2u) {
            const bool has_vcolor = (stride_floats == 6u || stride_floats == 8u);
            const uint64_t step = (primitiveType == 4u) ? 1u : 3u; // TriangleStrip vs Triangle
            for (uint64_t i = 0; i + 2u < vertexCount; i += step) {
                RasterVert v0, v1, v2;
                if (read_ndc_vertex(vbase, vavail, vertexStart + i + 0u, stride_floats, 0u, v0) &&
                    read_ndc_vertex(vbase, vavail, vertexStart + i + 1u, stride_floats, 1u, v1) &&
                    read_ndc_vertex(vbase, vavail, vertexStart + i + 2u, stride_floats, 2u, v2)) {
                    if (has_frag_tint) {
                        apply_frag_uniform_to_vert(v0, frag_rgba, has_vcolor);
                        apply_frag_uniform_to_vert(v1, frag_rgba, has_vcolor);
                        apply_frag_uniform_to_vert(v2, frag_rgba, has_vcolor);
                    }
                    record_vk_tri(v0, v1, v2);
                    rasterize_ndc_triangle(enc->color_target, v0, v1, v2, alpha_blend);
                    drew_from_vbuf = true;
                }
            }
        }
    }

    if (!drew_from_vbuf) {
        // Fallback center triangle in NDC
        RasterVert v0{ 0.0f,  0.6f, 1.0f, 0.0f, 0.0f, 1.0f};
        RasterVert v1{-0.6f, -0.6f, 0.0f, 1.0f, 0.0f, 1.0f};
        RasterVert v2{ 0.6f, -0.6f, 0.0f, 0.0f, 1.0f, 1.0f};
        if (has_frag_tint) {
            apply_frag_uniform_to_vert(v0, frag_rgba, false);
            apply_frag_uniform_to_vert(v1, frag_rgba, false);
            apply_frag_uniform_to_vert(v2, frag_rgba, false);
        }
        record_vk_tri(v0, v1, v2);
        rasterize_ndc_triangle(enc->color_target, v0, v1, v2, alpha_blend);
    }
}
void imp_MTLEnc_end(void* self, const char*) {
    if (!self) return;
    auto* enc = static_cast<BirMtlEncoderObj*>(self);
    if (!enc->ended && enc->color_target && !enc->pending_vk_verts.empty() &&
        enc->color_target->width > 0u && enc->color_target->height > 0u) {
        std::vector<uint8_t> vk_rgba;
        const size_t expected_bytes =
            static_cast<size_t>(enc->color_target->width) *
            static_cast<size_t>(enc->color_target->height) * 4u;
        if (try_vulkan_draw_renderpass(
                enc->color_target->width, enc->color_target->height,
                enc->clear_r, enc->clear_g, enc->clear_b, enc->clear_a,
                enc->pending_vk_verts, enc->pending_alpha_blend, vk_rgba) &&
            vk_rgba.size() == expected_bytes) {
            enc->color_target->rgba = std::move(vk_rgba);
            enc->vulkan_pipeline_used = true;
            if (enc->parent) {
                enc->parent->executed_on_vulkan = true;
                enc->parent->vulkan_pipeline_used = true;
            }
        }
    }
    enc->ended = true;
}

void* darwin_MTLCreateSystemDefaultDevice() {
    probe_host_vulkan();
    void* r = g_mtl_dev_cls ? objc_alloc_object(g_mtl_dev_cls) : nullptr;
    bir_diag_log(BIR_DIAG_WARN, "metal", "MTLCreateSystemDefaultDevice cls=%p result=%p", g_mtl_dev_cls, r);
    return r;
}

} // namespace

void register_metal_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_mtl_dev_cls = objc_register_builtin_class("BIRMTLDevice", nsObj);
    objc_add_instance_method(g_mtl_dev_cls, "name", reinterpret_cast<void*>(imp_MTLDevice_name));
    objc_add_instance_method(g_mtl_dev_cls, "supportsVulkanHardware",
                             reinterpret_cast<void*>(imp_MTLDevice_supportsVulkanHardware));
    objc_add_instance_method(g_mtl_dev_cls, "newCommandQueue", reinterpret_cast<void*>(imp_MTLDevice_newQueue));
    objc_add_instance_method(g_mtl_dev_cls, "newBufferWithLength:options:", reinterpret_cast<void*>(imp_MTLDevice_newBufLen));
    objc_add_instance_method(g_mtl_dev_cls, "newBufferWithBytes:length:options:", reinterpret_cast<void*>(imp_MTLDevice_newBufBytes));
    objc_add_instance_method(g_mtl_dev_cls, "newTextureWithDescriptor:", reinterpret_cast<void*>(imp_MTLDevice_newTexture));
    objc_add_instance_method(g_mtl_dev_cls, "newLibraryWithSource:options:error:",
                             reinterpret_cast<void*>(imp_MTLDevice_newLibraryWithSource));
    objc_add_instance_method(g_mtl_dev_cls, "newDefaultLibrary",
                             reinterpret_cast<void*>(imp_MTLDevice_newDefaultLibrary));
    objc_add_instance_method(g_mtl_dev_cls, "newDefaultLibraryWithBundle:error:",
                             reinterpret_cast<void*>(imp_MTLDevice_newDefaultLibraryWithBundle));
    objc_add_instance_method(g_mtl_dev_cls, "newLibraryWithURL:error:",
                             reinterpret_cast<void*>(imp_MTLDevice_newLibraryWithURL));
    objc_add_instance_method(g_mtl_dev_cls, "newRenderPipelineStateWithDescriptor:error:",
                             reinterpret_cast<void*>(imp_MTLDevice_newRenderPipelineState));
    objc_add_instance_method(g_mtl_dev_cls, "newRenderPipelineStateWithDescriptor:",
                             reinterpret_cast<void*>(imp_MTLDevice_newRenderPipelineStateNoErr));

    g_mtl_lib_cls = objc_register_builtin_class("BIRMTLLibrary", nsObj);
    objc_add_instance_method(g_mtl_lib_cls, "newFunctionWithName:",
                             reinterpret_cast<void*>(imp_MTLLibrary_newFunctionWithName));
    objc_add_instance_method(g_mtl_lib_cls, "source", reinterpret_cast<void*>(imp_MTLLibrary_source));

    g_mtl_fn_cls = objc_register_builtin_class("BIRMTLFunction", nsObj);
    objc_add_instance_method(g_mtl_fn_cls, "name", reinterpret_cast<void*>(imp_MTLFunction_name));
    objc_add_instance_method(g_mtl_fn_cls, "functionType", reinterpret_cast<void*>(imp_MTLFunction_type));

    g_mtl_color_att_cls = objc_register_builtin_class("MTLRenderPipelineColorAttachmentDescriptor", nsObj);
    objc_add_instance_method(g_mtl_color_att_cls, "setPixelFormat:",
                             reinterpret_cast<void*>(imp_MTLColorAttach_setPixelFormat));
    objc_add_instance_method(g_mtl_color_att_cls, "pixelFormat",
                             reinterpret_cast<void*>(imp_MTLColorAttach_pixelFormat));
    objc_add_instance_method(g_mtl_color_att_cls, "setBlendingEnabled:",
                             reinterpret_cast<void*>(imp_MTLColorAttach_setBlendingEnabled));
    objc_add_instance_method(g_mtl_color_att_cls, "isBlendingEnabled",
                             reinterpret_cast<void*>(imp_MTLColorAttach_isBlendingEnabled));

    g_mtl_color_att_arr_cls = objc_register_builtin_class("MTLRenderPipelineColorAttachmentDescriptorArray", nsObj);
    objc_add_instance_method(g_mtl_color_att_arr_cls, "objectAtIndexedSubscript:",
                             reinterpret_cast<void*>(imp_MTLColorAttachArr_atIndex));

    g_mtl_pipe_desc_cls = objc_register_builtin_class("MTLRenderPipelineDescriptor", nsObj);
    objc_add_class_method(g_mtl_pipe_desc_cls, "alloc", reinterpret_cast<void*>(imp_MTLPipeDesc_alloc));
    objc_add_class_method(g_mtl_pipe_desc_cls, "new", reinterpret_cast<void*>(imp_MTLPipeDesc_alloc));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "init", reinterpret_cast<void*>(imp_MTLPipeDesc_init));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "setVertexFunction:",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_setVertexFn));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "vertexFunction",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_vertexFn));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "setFragmentFunction:",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_setFragmentFn));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "fragmentFunction",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_fragmentFn));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "colorAttachments",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_colorAttachments));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "setColorAttachmentPixelFormat:",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_setColorFmt));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "colorAttachmentPixelFormat",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_colorFmt));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "setLabel:",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_setLabel));
    objc_add_instance_method(g_mtl_pipe_desc_cls, "label",
                             reinterpret_cast<void*>(imp_MTLPipeDesc_label));

    g_mtl_pipe_state_cls = objc_register_builtin_class("BIRMTLRenderPipelineState", nsObj);
    objc_add_instance_method(g_mtl_pipe_state_cls, "label", reinterpret_cast<void*>(imp_MTLPipeState_label));
    objc_add_instance_method(g_mtl_pipe_state_cls, "vertexFunction",
                             reinterpret_cast<void*>(imp_MTLPipeState_vertexFn));
    objc_add_instance_method(g_mtl_pipe_state_cls, "fragmentFunction",
                             reinterpret_cast<void*>(imp_MTLPipeState_fragmentFn));

    g_mtl_buf_cls = objc_register_builtin_class("BIRMTLBuffer", nsObj);
    objc_add_instance_method(g_mtl_buf_cls, "contents", reinterpret_cast<void*>(imp_MTLBuffer_contents));
    objc_add_instance_method(g_mtl_buf_cls, "length", reinterpret_cast<void*>(imp_MTLBuffer_length));

    g_mtl_tex_desc_cls = objc_register_builtin_class("MTLTextureDescriptor", nsObj);
    objc_add_class_method(g_mtl_tex_desc_cls, "alloc", reinterpret_cast<void*>(imp_MTLTexDesc_alloc));
    objc_add_class_method(g_mtl_tex_desc_cls, "new", reinterpret_cast<void*>(imp_MTLTexDesc_alloc));
    objc_add_class_method(g_mtl_tex_desc_cls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
                          reinterpret_cast<void*>(imp_MTLTexDesc_2d));
    objc_add_instance_method(g_mtl_tex_desc_cls, "width", reinterpret_cast<void*>(imp_MTLTexDesc_width));
    objc_add_instance_method(g_mtl_tex_desc_cls, "height", reinterpret_cast<void*>(imp_MTLTexDesc_height));
    objc_add_instance_method(g_mtl_tex_desc_cls, "pixelFormat", reinterpret_cast<void*>(imp_MTLTexDesc_fmt));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setWidth:", reinterpret_cast<void*>(imp_MTLTexDesc_setWidth));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setHeight:", reinterpret_cast<void*>(imp_MTLTexDesc_setHeight));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setPixelFormat:", reinterpret_cast<void*>(imp_MTLTexDesc_setFmt));

    g_mtl_tex_cls = objc_register_builtin_class("BIRMTLTexture", nsObj);
    objc_add_instance_method(g_mtl_tex_cls, "width", reinterpret_cast<void*>(imp_MTLTex_width));
    objc_add_instance_method(g_mtl_tex_cls, "height", reinterpret_cast<void*>(imp_MTLTex_height));
    objc_add_instance_method(g_mtl_tex_cls, "pixelFormat", reinterpret_cast<void*>(imp_MTLTex_fmt));
    objc_add_instance_method(g_mtl_tex_cls, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:",
                             reinterpret_cast<void*>(imp_MTLTex_replaceRegion));
    objc_add_instance_method(g_mtl_tex_cls, "getBytes:bytesPerRow:fromRegion:mipmapLevel:",
                             reinterpret_cast<void*>(imp_MTLTex_getBytes));
    objc_add_instance_method(g_mtl_tex_cls, "pixelData", reinterpret_cast<void*>(imp_MTLTex_pixelData));

    g_mtl_rpd_cls = objc_register_builtin_class("MTLRenderPassDescriptor", nsObj);
    objc_add_class_method(g_mtl_rpd_cls, "alloc", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_class_method(g_mtl_rpd_cls, "new", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_class_method(g_mtl_rpd_cls, "renderPassDescriptor", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_instance_method(g_mtl_rpd_cls, "setColorAttachmentTexture:", reinterpret_cast<void*>(imp_MTLRPD_setColorTex));
    objc_add_instance_method(g_mtl_rpd_cls, "colorAttachmentTexture", reinterpret_cast<void*>(imp_MTLRPD_colorTex));
    objc_add_instance_method(g_mtl_rpd_cls, "setClearColorRed:green:blue:alpha:",
                             reinterpret_cast<void*>(imp_MTLRPD_setClearColor));

    g_mtl_queue_cls = objc_register_builtin_class("BIRMTLCommandQueue", nsObj);
    objc_add_instance_method(g_mtl_queue_cls, "commandBuffer", reinterpret_cast<void*>(imp_MTLQueue_cmdBuf));

    g_mtl_cmdbuf_cls = objc_register_builtin_class("BIRMTLCommandBuffer", nsObj);
    objc_add_instance_method(g_mtl_cmdbuf_cls, "renderCommandEncoderWithDescriptor:", reinterpret_cast<void*>(imp_MTLCmdBuf_renderEncoder));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "commit", reinterpret_cast<void*>(imp_MTLCmdBuf_commit));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "waitUntilCompleted", reinterpret_cast<void*>(imp_MTLCmdBuf_wait));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "executedOnVulkan",
                             reinterpret_cast<void*>(imp_MTLCmdBuf_executedOnVulkan));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "vulkanPipelineUsed",
                             reinterpret_cast<void*>(imp_MTLCmdBuf_vulkanPipelineUsed));

    g_mtl_enc_cls = objc_register_builtin_class("BIRMTLRenderCommandEncoder", nsObj);
    objc_add_instance_method(g_mtl_enc_cls, "setRenderPipelineState:",
                             reinterpret_cast<void*>(imp_MTLEnc_setPipelineState));
    objc_add_instance_method(g_mtl_enc_cls, "setVertexBuffer:offset:atIndex:", reinterpret_cast<void*>(imp_MTLEnc_setVBuf));
    objc_add_instance_method(g_mtl_enc_cls, "setVertexBytes:length:atIndex:",
                             reinterpret_cast<void*>(imp_MTLEnc_setVBytes));
    objc_add_instance_method(g_mtl_enc_cls, "setFragmentBuffer:offset:atIndex:",
                             reinterpret_cast<void*>(imp_MTLEnc_setFBuf));
    objc_add_instance_method(g_mtl_enc_cls, "setFragmentBytes:length:atIndex:",
                             reinterpret_cast<void*>(imp_MTLEnc_setFBytes));
    objc_add_instance_method(g_mtl_enc_cls, "drawPrimitives:vertexStart:vertexCount:", reinterpret_cast<void*>(imp_MTLEnc_draw));
    objc_add_instance_method(g_mtl_enc_cls, "endEncoding", reinterpret_cast<void*>(imp_MTLEnc_end));
    objc_add_instance_method(g_mtl_enc_cls, "vulkanPipelineUsed",
                             reinterpret_cast<void*>(imp_MTLEnc_vulkanPipelineUsed));
}

} // namespace bir

extern "C" void* bir_resolve_metal_symbol(const char* s) {
    if (strcmp(s, "MTLCreateSystemDefaultDevice") == 0) return reinterpret_cast<void*>(bir::darwin_MTLCreateSystemDefaultDevice);
    return nullptr;
}

extern "C" size_t bir_metal_embedded_spirv_words(uint32_t* out_magic) {
    if (out_magic) *out_magic = bir::kEmbeddedVertSpv[0];
    return (sizeof(bir::kEmbeddedVertSpv) / sizeof(uint32_t)) +
           (sizeof(bir::kEmbeddedFragSpv) / sizeof(uint32_t));
}
