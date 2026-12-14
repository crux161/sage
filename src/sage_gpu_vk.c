/*
 * Headerless C99 Vulkan 1.2+ backend (Grade 3 · Brush) for sage_gpu.
 *
 * Zero <vulkan/vulkan.h> or -lvulkan link dependency: all Vulkan symbols load
 * through the caller-supplied get_vk_proc_addr callback (SDL3 on desktop,
 * static vk_icdGetInstanceProcAddr on KUMO/panvk), with an optional desktop-
 * only dlopen fallback for headless CI tests when no host hook is supplied.
 */
#include "sage/sage_trace.h"
#include "sage_gpu_internal.h"
#include "sage_gpu_ext_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(__kumo__) && !defined(_WIN32)
#include <dlfcn.h>
#define SAGE_VK_HAVE_DLOPEN 1
#else
#define SAGE_VK_HAVE_DLOPEN 0
#endif

/* =========================================================================
 * Minimal Khronos Vulkan 1.2 + KHR Swapchain ABI (headerless)
 * =========================================================================*/
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t VkResult;

typedef void* VkInstance;
typedef void* VkPhysicalDevice;
typedef void* VkDevice;
typedef void* VkQueue;
typedef void* VkCommandBuffer;

typedef uint64_t VkSemaphore;
typedef uint64_t VkFence;
typedef uint64_t VkQueryPool;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkShaderModule;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkRenderPass;
typedef uint64_t VkPipeline;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkSampler;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkFramebuffer;
typedef uint64_t VkCommandPool;
typedef uint64_t VkSurfaceKHR;
typedef uint64_t VkSwapchainKHR;
typedef uint64_t VkAccelerationStructureKHR;
typedef uint64_t VkDeviceAddress;

#define VK_NULL_HANDLE 0
#define VK_TRUE 1u
#define VK_FALSE 0u
#define VK_SUCCESS 0
#define VK_INCOMPLETE 5
#define VK_SUBOPTIMAL_KHR 1000001003
#define VK_ERROR_OUT_OF_DATE_KHR (-1000001004)
#define VK_WHOLE_SIZE (~0ull)
#define VK_QUEUE_FAMILY_IGNORED (~0u)
#define VK_SUBPASS_EXTERNAL (~0u)
#define VK_MAKE_API_VERSION(v, maj, min, pat) \
    ((((uint32_t)(v)) << 29) | (((uint32_t)(maj)) << 22) | (((uint32_t)(min)) << 12) | ((uint32_t)(pat)))

enum {
    VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
    VK_STRUCTURE_TYPE_SUBMIT_INFO = 4,
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5,
    VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8,
    VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO = 9,
    VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12,
    VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14,
    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15,
    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16,
    VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18,
    VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19,
    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20,
    VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22,
    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23,
    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24,
    VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO = 25,
    VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26,
    VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO = 27,
    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO = 28,
    VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 29,
    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
    VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO = 31,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34,
    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 35,
    VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO = 37,
    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO = 38,
    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
    VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO = 43,
    VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER = 45,
    VK_STRUCTURE_TYPE_MEMORY_BARRIER = 46,
    VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000,
    VK_STRUCTURE_TYPE_PRESENT_INFO_KHR = 1000001001,
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO = 1000060000,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR = 1000150000,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR = 1000150002,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR = 1000150004,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR = 1000150005,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR = 1000150006,
    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR = 1000150007,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR = 1000150013,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR = 1000150017,
    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR = 1000150020,
    VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO = 1000244001,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES = 1000257000,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR = 1000348013
};

enum {
    VK_FORMAT_UNDEFINED = 0,
    VK_FORMAT_R8G8B8A8_UNORM = 37,
    VK_FORMAT_B8G8R8A8_UNORM = 44,
    VK_FORMAT_R16G16B16A16_SFLOAT = 97,
    VK_FORMAT_R32_SFLOAT = 100,
    VK_FORMAT_R32G32_SFLOAT = 103,
    VK_FORMAT_R32G32B32_SFLOAT = 106,
    VK_FORMAT_R32G32B32A32_SFLOAT = 109,
    VK_FORMAT_D32_SFLOAT = 126,
    VK_FORMAT_D24_UNORM_S8_UINT = 129,
    VK_FORMAT_ASTC_4x4_UNORM_BLOCK = 157,
    VK_FORMAT_ASTC_6x6_UNORM_BLOCK = 165,
    VK_FORMAT_ASTC_8x8_UNORM_BLOCK = 171
};

enum {
    VK_IMAGE_LAYOUT_UNDEFINED = 0,
    VK_IMAGE_LAYOUT_GENERAL = 1,
    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL = 2,
    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL = 3,
    VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL = 4,
    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL = 5,
    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL = 6,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL = 7,
    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR = 1000001002
};

enum {
    VK_IMAGE_TILING_OPTIMAL = 0,
    VK_IMAGE_TILING_LINEAR = 1
};

enum {
    VK_IMAGE_TYPE_2D = 1,
    VK_IMAGE_VIEW_TYPE_2D = 1,
    VK_SHARING_MODE_EXCLUSIVE = 0,
    VK_SAMPLE_COUNT_1_BIT = 1,
    VK_COMMAND_BUFFER_LEVEL_PRIMARY = 0,
    VK_SUBPASS_CONTENTS_INLINE = 0,
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_INDEX_TYPE_UINT16 = 0,
    VK_INDEX_TYPE_UINT32 = 1
};

enum {
    VK_QUEUE_GRAPHICS_BIT = 0x00000001,
    VK_QUEUE_COMPUTE_BIT = 0x00000002,
    VK_QUEUE_TRANSFER_BIT = 0x00000004,

    VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR = 0x00000001,

    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004,
    VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT = 0x00000010,

    VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x00000001,
    VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x00000002,
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 0x00000010,
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x00000020,
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 0x00000040,
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 0x00000080,
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 0x00020000,
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR = 0x00080000,
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR = 0x00100000,
    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT = 0x00000002,

    VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x00000001,
    VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x00000002,
    VK_IMAGE_USAGE_SAMPLED_BIT = 0x00000004,
    VK_IMAGE_USAGE_STORAGE_BIT = 0x00000008,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x00000010,
    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT = 0x00000020,
    VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT = 0x00000040,
    VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT = 0x00000080,

    VK_IMAGE_ASPECT_COLOR_BIT = 0x00000001,
    VK_IMAGE_ASPECT_DEPTH_BIT = 0x00000002,
    VK_IMAGE_ASPECT_STENCIL_BIT = 0x00000004,

    VK_SHADER_STAGE_VERTEX_BIT = 0x00000001,
    VK_SHADER_STAGE_FRAGMENT_BIT = 0x00000010,
    VK_SHADER_STAGE_COMPUTE_BIT = 0x00000020,
    VK_SHADER_STAGE_ALL = 0x7FFFFFFF,

    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER = 1,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER = 6,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7,
    VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR = 1000150000,

    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x00000002,
    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x00000001,
    VK_FENCE_CREATE_SIGNALED_BIT = 0x00000001,

    VK_DYNAMIC_STATE_VIEWPORT = 0,
    VK_DYNAMIC_STATE_SCISSOR = 1,

    VK_PRIMITIVE_TOPOLOGY_LINE_LIST = 1,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST = 3,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP = 4,

    VK_POLYGON_MODE_FILL = 0,
    VK_CULL_MODE_NONE = 0,
    VK_CULL_MODE_FRONT_BIT = 1,
    VK_CULL_MODE_BACK_BIT = 2,
    VK_FRONT_FACE_COUNTER_CLOCKWISE = 0,

    VK_COMPARE_OP_LESS = 1,
    VK_COMPARE_OP_EQUAL = 2,
    VK_COMPARE_OP_LESS_OR_EQUAL = 3,
    VK_COMPARE_OP_GREATER = 4,
    VK_COMPARE_OP_ALWAYS = 7,

    VK_BLEND_FACTOR_SRC_ALPHA = 6,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA = 7,
    VK_BLEND_FACTOR_ONE = 1,
    VK_BLEND_FACTOR_ZERO = 0,
    VK_BLEND_OP_ADD = 0,
    VK_COLOR_COMPONENT_RGBA = 0xF,

    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT = 0x00000001,
    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT = 0x00000400,
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT = 0x00000800,
    VK_PIPELINE_STAGE_TRANSFER_BIT = 0x00001000,
    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT = 0x00002000,
    VK_PIPELINE_STAGE_HOST_BIT = 0x00004000,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x00010000,
    VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR = 0x02000000,

    VK_ACCESS_SHADER_READ_BIT = 0x00000020,
    VK_ACCESS_SHADER_WRITE_BIT = 0x00000040,
    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT = 0x00000100,
    VK_ACCESS_TRANSFER_READ_BIT = 0x00000800,
    VK_ACCESS_TRANSFER_WRITE_BIT = 0x00001000,
    VK_ACCESS_HOST_READ_BIT = 0x00002000,
    VK_ACCESS_MEMORY_READ_BIT = 0x00008000,
    VK_ACCESS_MEMORY_WRITE_BIT = 0x00010000,
    VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR = 0x00200000,
    VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR = 0x00400000,

    VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR = 0,
    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR = 1,
    VK_GEOMETRY_TYPE_TRIANGLES_KHR = 0,
    VK_GEOMETRY_TYPE_INSTANCES_KHR = 2,
    VK_GEOMETRY_OPAQUE_BIT_KHR = 0x00000001,
    VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR = 0x00000004,
    VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR = 0,
    VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR = 1,
    VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR = 0x00000001,

    VK_PRESENT_MODE_IMMEDIATE_KHR = 0,
    VK_PRESENT_MODE_MAILBOX_KHR = 1,
    VK_PRESENT_MODE_FIFO_KHR = 2,
    VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 0x00000001
};

typedef struct VkExtent2D { uint32_t width; uint32_t height; } VkExtent2D;
typedef struct VkExtent3D { uint32_t width; uint32_t height; uint32_t depth; } VkExtent3D;
typedef struct VkOffset2D { int32_t x; int32_t y; } VkOffset2D;
typedef struct VkOffset3D { int32_t x; int32_t y; int32_t z; } VkOffset3D;
typedef struct VkRect2D { VkOffset2D offset; VkExtent2D extent; } VkRect2D;
typedef struct VkViewport { float x, y, width, height, minDepth, maxDepth; } VkViewport;

typedef struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkApplicationInfo {
    int32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkPhysicalDevicePropertiesRaw {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t rest[640]; /* Covers VkPhysicalDeviceLimits + SparseProperties (total > 824B) */
} VkPhysicalDevicePropertiesRaw;

typedef struct VkPhysicalDeviceFeaturesRaw {
    VkBool32 features[55]; /* Index 21 = textureCompressionASTC_LDR */
} VkPhysicalDeviceFeaturesRaw;

typedef struct VkQueueFamilyProperties {
    VkFlags queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    VkExtent3D minImageTransferGranularity;
} VkQueueFamilyProperties;

typedef struct VkMemoryType { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct VkMemoryHeap { VkDeviceSize size; VkFlags flags; } VkMemoryHeap;
typedef struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

typedef struct VkDeviceQueueCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct VkDeviceCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
} VkMemoryRequirements;

typedef struct VkMemoryAllocateInfo {
    int32_t sType;
    const void* pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct VkBufferCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    int32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct VkImageCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    int32_t imageType;
    int32_t format;
    VkExtent3D extent;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    int32_t samples;
    int32_t tiling;
    VkFlags usage;
    int32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    int32_t initialLayout;
} VkImageCreateInfo;

typedef struct VkComponentMapping { int32_t r, g, b, a; } VkComponentMapping;
typedef struct VkImageSubresourceRange {
    VkFlags aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange;

typedef struct VkImageViewCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkImage image;
    int32_t viewType;
    int32_t format;
    VkComponentMapping components;
    VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;

typedef struct VkSamplerCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    int32_t magFilter;
    int32_t minFilter;
    int32_t mipmapMode;
    int32_t addressModeU;
    int32_t addressModeV;
    int32_t addressModeW;
    float mipLodBias;
    VkBool32 anisotropyEnable;
    float maxAnisotropy;
    VkBool32 compareEnable;
    int32_t compareOp;
    float minLod;
    float maxLod;
    int32_t borderColor;
    VkBool32 unnormalizedCoordinates;
} VkSamplerCreateInfo;

typedef struct VkShaderModuleCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    size_t codeSize;
    const uint32_t* pCode;
} VkShaderModuleCreateInfo;

typedef struct VkAttachmentDescription {
    VkFlags flags;
    int32_t format;
    int32_t samples;
    int32_t loadOp;
    int32_t storeOp;
    int32_t stencilLoadOp;
    int32_t stencilStoreOp;
    int32_t initialLayout;
    int32_t finalLayout;
} VkAttachmentDescription;

typedef struct VkAttachmentReference {
    uint32_t attachment;
    int32_t layout;
} VkAttachmentReference;

typedef struct VkSubpassDescription {
    VkFlags flags;
    int32_t pipelineBindPoint;
    uint32_t inputAttachmentCount;
    const VkAttachmentReference* pInputAttachments;
    uint32_t colorAttachmentCount;
    const VkAttachmentReference* pColorAttachments;
    const VkAttachmentReference* pResolveAttachments;
    const VkAttachmentReference* pDepthStencilAttachment;
    uint32_t preserveAttachmentCount;
    const uint32_t* pPreserveAttachments;
} VkSubpassDescription;

typedef struct VkSubpassDependency {
    uint32_t srcSubpass;
    uint32_t dstSubpass;
    VkFlags srcStageMask;
    VkFlags dstStageMask;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    VkFlags dependencyFlags;
} VkSubpassDependency;

typedef struct VkRenderPassCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t attachmentCount;
    const VkAttachmentDescription* pAttachments;
    uint32_t subpassCount;
    const VkSubpassDescription* pSubpasses;
    uint32_t dependencyCount;
    const VkSubpassDependency* pDependencies;
} VkRenderPassCreateInfo;

typedef struct VkFramebufferCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkRenderPass renderPass;
    uint32_t attachmentCount;
    const VkImageView* pAttachments;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
} VkFramebufferCreateInfo;

typedef struct VkDescriptorSetLayoutBinding {
    uint32_t binding;
    int32_t descriptorType;
    uint32_t descriptorCount;
    VkFlags stageFlags;
    const VkSampler* pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct VkDescriptorSetLayoutCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t bindingCount;
    const VkDescriptorSetLayoutBinding* pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct VkDescriptorPoolSize {
    int32_t type;
    uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct VkDescriptorPoolCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t maxSets;
    uint32_t poolSizeCount;
    const VkDescriptorPoolSize* pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct VkDescriptorSetAllocateInfo {
    int32_t sType;
    const void* pNext;
    VkDescriptorPool descriptorPool;
    uint32_t descriptorSetCount;
    const VkDescriptorSetLayout* pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct VkDescriptorImageInfo {
    VkSampler sampler;
    VkImageView imageView;
    int32_t imageLayout;
} VkDescriptorImageInfo;

typedef struct VkDescriptorBufferInfo {
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct VkWriteDescriptorSet {
    int32_t sType;
    const void* pNext;
    VkDescriptorSet dstSet;
    uint32_t dstBinding;
    uint32_t dstArrayElement;
    uint32_t descriptorCount;
    int32_t descriptorType;
    const VkDescriptorImageInfo* pImageInfo;
    const VkDescriptorBufferInfo* pBufferInfo;
    const void* pTexelBufferView;
} VkWriteDescriptorSet;

typedef struct VkPushConstantRange {
    VkFlags stageFlags;
    uint32_t offset;
    uint32_t size;
} VkPushConstantRange;

typedef struct VkPipelineLayoutCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t setLayoutCount;
    const VkDescriptorSetLayout* pSetLayouts;
    uint32_t pushConstantRangeCount;
    const VkPushConstantRange* pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct VkPipelineShaderStageCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkFlags stage;
    VkShaderModule module;
    const char* pName;
    const void* pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct VkVertexInputBindingDescription {
    uint32_t binding;
    uint32_t stride;
    int32_t inputRate;
} VkVertexInputBindingDescription;

typedef struct VkVertexInputAttributeDescription {
    uint32_t location;
    uint32_t binding;
    int32_t format;
    uint32_t offset;
} VkVertexInputAttributeDescription;

typedef struct VkPipelineVertexInputStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription* pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;

typedef struct VkPipelineInputAssemblyStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    int32_t topology;
    VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;

typedef struct VkPipelineViewportStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t viewportCount;
    const VkViewport* pViewports;
    uint32_t scissorCount;
    const VkRect2D* pScissors;
} VkPipelineViewportStateCreateInfo;

typedef struct VkPipelineRasterizationStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkBool32 depthClampEnable;
    VkBool32 rasterizerDiscardEnable;
    int32_t polygonMode;
    VkFlags cullMode;
    int32_t frontFace;
    VkBool32 depthBiasEnable;
    float depthBiasConstantFactor;
    float depthBiasClamp;
    float depthBiasSlopeFactor;
    float lineWidth;
} VkPipelineRasterizationStateCreateInfo;

typedef struct VkPipelineMultisampleStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    int32_t rasterizationSamples;
    VkBool32 sampleShadingEnable;
    float minSampleShading;
    const uint32_t* pSampleMask;
    VkBool32 alphaToCoverageEnable;
    VkBool32 alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;

typedef struct VkStencilOpState {
    int32_t failOp, passOp, depthFailOp, compareOp;
    uint32_t compareMask, writeMask, reference;
} VkStencilOpState;

typedef struct VkPipelineDepthStencilStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkBool32 depthTestEnable;
    VkBool32 depthWriteEnable;
    int32_t depthCompareOp;
    VkBool32 depthBoundsTestEnable;
    VkBool32 stencilTestEnable;
    VkStencilOpState front;
    VkStencilOpState back;
    float minDepthBounds;
    float maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;

typedef struct VkPipelineColorBlendAttachmentState {
    VkBool32 blendEnable;
    int32_t srcColorBlendFactor;
    int32_t dstColorBlendFactor;
    int32_t colorBlendOp;
    int32_t srcAlphaBlendFactor;
    int32_t dstAlphaBlendFactor;
    int32_t alphaBlendOp;
    VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;

typedef struct VkPipelineColorBlendStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkBool32 logicOpEnable;
    int32_t logicOp;
    uint32_t attachmentCount;
    const VkPipelineColorBlendAttachmentState* pAttachments;
    float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;

typedef struct VkPipelineDynamicStateCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t dynamicStateCount;
    const int32_t* pDynamicStates;
} VkPipelineDynamicStateCreateInfo;

typedef struct VkGraphicsPipelineCreateInfo {
    int32_t sType;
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
    const VkPipelineDepthStencilStateCreateInfo* pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo* pColorBlendState;
    const VkPipelineDynamicStateCreateInfo* pDynamicState;
    VkPipelineLayout layout;
    VkRenderPass renderPass;
    uint32_t subpass;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

typedef struct VkComputePipelineCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkPipelineShaderStageCreateInfo stage;
    VkPipelineLayout layout;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

typedef struct VkCommandPoolCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct VkCommandBufferAllocateInfo {
    int32_t sType;
    const void* pNext;
    VkCommandPool commandPool;
    int32_t level;
    uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct VkCommandBufferBeginInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    const void* pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct VkFenceCreateInfo { int32_t sType; const void* pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct VkSemaphoreCreateInfo { int32_t sType; const void* pNext; VkFlags flags; } VkSemaphoreCreateInfo;

typedef union VkClearColorValue { float float32[4]; int32_t int32[4]; uint32_t uint32[4]; } VkClearColorValue;
typedef struct VkClearDepthStencilValue { float depth; uint32_t stencil; } VkClearDepthStencilValue;
typedef union VkClearValue { VkClearColorValue color; VkClearDepthStencilValue depthStencil; } VkClearValue;

typedef struct VkRenderPassBeginInfo {
    int32_t sType;
    const void* pNext;
    VkRenderPass renderPass;
    VkFramebuffer framebuffer;
    VkRect2D renderArea;
    uint32_t clearValueCount;
    const VkClearValue* pClearValues;
} VkRenderPassBeginInfo;

typedef struct VkSubmitInfo {
    int32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores;
    const VkFlags* pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer* pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore* pSignalSemaphores;
} VkSubmitInfo;

typedef struct VkMemoryBarrier {
    int32_t sType;
    const void* pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
} VkMemoryBarrier;

typedef struct VkImageMemoryBarrier {
    int32_t sType;
    const void* pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    int32_t oldLayout;
    int32_t newLayout;
    uint32_t srcQueueFamilyIndex;
    uint32_t dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef struct VkImageSubresourceLayers {
    VkFlags aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers;

typedef struct VkBufferImageCopy {
    VkDeviceSize bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct VkSurfaceCapabilitiesKHR {
    uint32_t minImageCount;
    uint32_t maxImageCount;
    VkExtent2D currentExtent;
    VkExtent2D minImageExtent;
    VkExtent2D maxImageExtent;
    uint32_t maxImageArrayLayers;
    VkFlags supportedTransforms;
    VkFlags currentTransform;
    VkFlags supportedCompositeAlpha;
    VkFlags supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;

typedef struct VkSurfaceFormatKHR { int32_t format; int32_t colorSpace; } VkSurfaceFormatKHR;

typedef struct VkSwapchainCreateInfoKHR {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    VkSurfaceKHR surface;
    uint32_t minImageCount;
    int32_t imageFormat;
    int32_t imageColorSpace;
    VkExtent2D imageExtent;
    uint32_t imageArrayLayers;
    VkFlags imageUsage;
    int32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    VkFlags preTransform;
    VkFlags compositeAlpha;
    int32_t presentMode;
    VkBool32 clipped;
    VkSwapchainKHR oldSwapchain;
} VkSwapchainCreateInfoKHR;

typedef struct VkPresentInfoKHR {
    int32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores;
    uint32_t swapchainCount;
    const VkSwapchainKHR* pSwapchains;
    const uint32_t* pImageIndices;
    VkResult* pResults;
} VkPresentInfoKHR;

/* Function pointer types */
typedef SageGpuProcAddress (*PFN_vkGetInstanceProcAddr)(VkInstance, const char*);
typedef SageGpuProcAddress (*PFN_vkGetDeviceProcAddr)(VkDevice, const char*);
typedef VkResult (*PFN_vkEnumerateInstanceExtensionProperties)(const char*, uint32_t*, VkExtensionProperties*);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo*, const void*, VkInstance*);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void*);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t*, VkPhysicalDevice*);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDevicePropertiesRaw*);
typedef void (*PFN_vkGetPhysicalDeviceFeatures)(VkPhysicalDevice, VkPhysicalDeviceFeaturesRaw*);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t*, VkQueueFamilyProperties*);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void*);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue*);
typedef VkResult (*PFN_vkDeviceWaitIdle)(VkDevice);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
typedef void (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void*);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
typedef VkResult (*PFN_vkResetCommandBuffer)(VkCommandBuffer, VkFlags);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
/* M21: GPU timestamp queries for real GPU frame time (dynamic resolution). */
#define SAGE_VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO 11
#define SAGE_VK_QUERY_TYPE_TIMESTAMP 2
#define SAGE_VK_QUERY_RESULT_64_BIT 0x00000001u
typedef struct VkQueryPoolCreateInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    int32_t queryType;
    uint32_t queryCount;
    VkFlags pipelineStatistics;
} VkQueryPoolCreateInfo;
typedef VkResult (*PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo*, const void*, VkQueryPool*);
typedef void (*PFN_vkDestroyQueryPool)(VkDevice, VkQueryPool, const void*);
typedef void (*PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
typedef void (*PFN_vkCmdWriteTimestamp)(VkCommandBuffer, VkFlags, VkQueryPool, uint32_t);
typedef VkResult (*PFN_vkGetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void*, VkDeviceSize, VkFlags);
typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo*, const void*, VkFence*);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void*);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence*);
typedef VkResult (*PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo*, const void*, VkSemaphore*);
typedef void (*PFN_vkDestroySemaphore)(VkDevice, VkSemaphore, const void*);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
typedef void (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void*);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements*);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void*);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements*);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo*, const void*, VkImageView*);
typedef void (*PFN_vkDestroyImageView)(VkDevice, VkImageView, const void*);
typedef VkResult (*PFN_vkCreateSampler)(VkDevice, const VkSamplerCreateInfo*, const void*, VkSampler*);
typedef void (*PFN_vkDestroySampler)(VkDevice, VkSampler, const void*);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void*);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void**);
typedef void (*PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);
typedef VkResult (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo*, const void*, VkShaderModule*);
typedef void (*PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void*);
typedef VkResult (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo*, const void*, VkRenderPass*);
typedef void (*PFN_vkDestroyRenderPass)(VkDevice, VkRenderPass, const void*);
typedef VkResult (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo*, const void*, VkFramebuffer*);
typedef void (*PFN_vkDestroyFramebuffer)(VkDevice, VkFramebuffer, const void*);
typedef VkResult (*PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const void*, VkDescriptorSetLayout*);
typedef void (*PFN_vkDestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void*);
typedef VkResult (*PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo*, const void*, VkDescriptorPool*);
typedef void (*PFN_vkDestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void*);
typedef VkResult (*PFN_vkResetDescriptorPool)(VkDevice, VkDescriptorPool, VkFlags);
typedef VkResult (*PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet*);
typedef void (*PFN_vkUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const void*);
typedef struct VkPipelineCacheCreateInfo {
    int32_t sType; /* 17 = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO */
    const void* pNext;
    VkFlags flags;
    size_t initialDataSize;
    const void* pInitialData;
} VkPipelineCacheCreateInfo;

typedef VkResult (*PFN_vkCreatePipelineCache)(VkDevice, const VkPipelineCacheCreateInfo*, const void*, uint64_t*);
typedef void (*PFN_vkDestroyPipelineCache)(VkDevice, uint64_t, const void*);
typedef VkResult (*PFN_vkGetPipelineCacheData)(VkDevice, uint64_t, size_t*, void*);
typedef VkResult (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo*, const void*, VkPipelineLayout*);
typedef void (*PFN_vkDestroyPipelineLayout)(VkDevice, VkPipelineLayout, const void*);
typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, uint64_t, uint32_t, const VkGraphicsPipelineCreateInfo*, const void*, VkPipeline*);
typedef VkResult (*PFN_vkCreateComputePipelines)(VkDevice, uint64_t, uint32_t, const VkComputePipelineCreateInfo*, const void*, VkPipeline*);
typedef void (*PFN_vkDestroyPipeline)(VkDevice, VkPipeline, const void*);
typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo*, int32_t);
typedef void (*PFN_vkCmdNextSubpass)(VkCommandBuffer, int32_t);
typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport*);
typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, int32_t, VkPipeline);
typedef void (*PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, int32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*);
typedef void (*PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void*);
typedef void (*PFN_vkCmdBindVertexBuffers)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*);
typedef void (*PFN_vkCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, int32_t);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndexed)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*PFN_vkCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const void*, uint32_t, const VkImageMemoryBarrier*);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, int32_t, uint32_t, const VkBufferImageCopy*);
typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, int32_t, VkBuffer, uint32_t, const VkBufferImageCopy*);
typedef struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
} VkImageBlit;
typedef void (*PFN_vkCmdBlitImage)(VkCommandBuffer, VkImage, int32_t, VkImage, int32_t, uint32_t, const VkImageBlit*, int32_t);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceSupportKHR)(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32*);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR*);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t*, VkSurfaceFormatKHR*);
typedef VkResult (*PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t*, int32_t*);
typedef VkResult (*PFN_vkCreateSwapchainKHR)(VkDevice, const VkSwapchainCreateInfoKHR*, const void*, VkSwapchainKHR*);
typedef void (*PFN_vkDestroySwapchainKHR)(VkDevice, VkSwapchainKHR, const void*);
typedef VkResult (*PFN_vkGetSwapchainImagesKHR)(VkDevice, VkSwapchainKHR, uint32_t*, VkImage*);
typedef VkResult (*PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*);
typedef VkResult (*PFN_vkQueuePresentKHR)(VkQueue, const VkPresentInfoKHR*);

/* VK_KHR_acceleration_structure + VK_KHR_buffer_device_address headerless ABI */
typedef struct VkMemoryAllocateFlagsInfo {
    int32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t deviceMask;
} VkMemoryAllocateFlagsInfo;

typedef struct VkBufferDeviceAddressInfo {
    int32_t sType;
    const void* pNext;
    VkBuffer buffer;
} VkBufferDeviceAddressInfo;

typedef struct VkPhysicalDeviceBufferDeviceAddressFeatures {
    int32_t sType;
    void* pNext;
    VkBool32 bufferDeviceAddress;
    VkBool32 bufferDeviceAddressCaptureReplay;
    VkBool32 bufferDeviceAddressMultiDevice;
} VkPhysicalDeviceBufferDeviceAddressFeatures;

typedef struct VkPhysicalDeviceAccelerationStructureFeaturesKHR {
    int32_t sType;
    void* pNext;
    VkBool32 accelerationStructure;
    VkBool32 accelerationStructureCaptureReplay;
    VkBool32 accelerationStructureIndirectBuild;
    VkBool32 accelerationStructureHostCommands;
    VkBool32 descriptorBindingAccelerationStructureUpdateAfterBind;
} VkPhysicalDeviceAccelerationStructureFeaturesKHR;

typedef struct VkPhysicalDeviceRayQueryFeaturesKHR {
    int32_t sType;
    void* pNext;
    VkBool32 rayQuery;
} VkPhysicalDeviceRayQueryFeaturesKHR;

typedef union VkDeviceOrHostAddressConstKHR {
    VkDeviceAddress deviceAddress;
    const void* hostAddress;
} VkDeviceOrHostAddressConstKHR;

typedef union VkDeviceOrHostAddressKHR {
    VkDeviceAddress deviceAddress;
    void* hostAddress;
} VkDeviceOrHostAddressKHR;

typedef struct VkAccelerationStructureGeometryTrianglesDataKHR {
    int32_t sType;
    const void* pNext;
    int32_t vertexFormat;
    VkDeviceOrHostAddressConstKHR vertexData;
    VkDeviceSize vertexStride;
    uint32_t maxVertex;
    int32_t indexType;
    VkDeviceOrHostAddressConstKHR indexData;
    VkDeviceOrHostAddressConstKHR transformData;
} VkAccelerationStructureGeometryTrianglesDataKHR;

typedef struct VkAccelerationStructureGeometryAabbsDataKHR {
    int32_t sType;
    const void* pNext;
    VkDeviceOrHostAddressConstKHR data;
    VkDeviceSize stride;
} VkAccelerationStructureGeometryAabbsDataKHR;

typedef struct VkAccelerationStructureGeometryInstancesDataKHR {
    int32_t sType;
    const void* pNext;
    VkBool32 arrayOfPointers;
    VkDeviceOrHostAddressConstKHR data;
} VkAccelerationStructureGeometryInstancesDataKHR;

typedef union VkAccelerationStructureGeometryDataKHR {
    VkAccelerationStructureGeometryTrianglesDataKHR triangles;
    VkAccelerationStructureGeometryAabbsDataKHR aabbs;
    VkAccelerationStructureGeometryInstancesDataKHR instances;
} VkAccelerationStructureGeometryDataKHR;

typedef struct VkAccelerationStructureGeometryKHR {
    int32_t sType;
    const void* pNext;
    int32_t geometryType;
    VkAccelerationStructureGeometryDataKHR geometry;
    VkFlags flags;
} VkAccelerationStructureGeometryKHR;

typedef struct VkAccelerationStructureBuildGeometryInfoKHR {
    int32_t sType;
    const void* pNext;
    int32_t type;
    VkFlags flags;
    int32_t mode;
    VkAccelerationStructureKHR srcAccelerationStructure;
    VkAccelerationStructureKHR dstAccelerationStructure;
    uint32_t geometryCount;
    const VkAccelerationStructureGeometryKHR* pGeometries;
    const VkAccelerationStructureGeometryKHR* const* ppGeometries;
    VkDeviceOrHostAddressKHR scratchData;
} VkAccelerationStructureBuildGeometryInfoKHR;

typedef struct VkAccelerationStructureBuildRangeInfoKHR {
    uint32_t primitiveCount;
    uint32_t primitiveOffset;
    uint32_t firstVertex;
    uint32_t transformOffset;
} VkAccelerationStructureBuildRangeInfoKHR;

typedef struct VkAccelerationStructureCreateInfoKHR {
    int32_t sType;
    const void* pNext;
    VkFlags createFlags;
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize size;
    int32_t type;
    VkDeviceAddress deviceAddress;
} VkAccelerationStructureCreateInfoKHR;

typedef struct VkAccelerationStructureBuildSizesInfoKHR {
    int32_t sType;
    const void* pNext;
    VkDeviceSize accelerationStructureSize;
    VkDeviceSize updateScratchSize;
    VkDeviceSize buildScratchSize;
} VkAccelerationStructureBuildSizesInfoKHR;

typedef struct VkAccelerationStructureDeviceAddressInfoKHR {
    int32_t sType;
    const void* pNext;
    VkAccelerationStructureKHR accelerationStructure;
} VkAccelerationStructureDeviceAddressInfoKHR;

typedef struct VkWriteDescriptorSetAccelerationStructureKHR {
    int32_t sType;
    const void* pNext;
    uint32_t accelerationStructureCount;
    const VkAccelerationStructureKHR* pAccelerationStructures;
} VkWriteDescriptorSetAccelerationStructureKHR;

typedef struct VkTransformMatrixKHR {
    float matrix[3][4];
} VkTransformMatrixKHR;

typedef struct VkAccelerationStructureInstanceKHR {
    VkTransformMatrixKHR transform;
    uint32_t instanceCustomIndex_mask;
    uint32_t sbtOffset_flags;
    uint64_t accelerationStructureReference;
} VkAccelerationStructureInstanceKHR;

typedef VkDeviceAddress (*PFN_vkGetBufferDeviceAddress)(VkDevice, const VkBufferDeviceAddressInfo*);
typedef VkResult (*PFN_vkCreateAccelerationStructureKHR)(VkDevice, const VkAccelerationStructureCreateInfoKHR*, const void*, VkAccelerationStructureKHR*);
typedef void (*PFN_vkDestroyAccelerationStructureKHR)(VkDevice, VkAccelerationStructureKHR, const void*);
typedef void (*PFN_vkGetAccelerationStructureBuildSizesKHR)(VkDevice, int32_t, const VkAccelerationStructureBuildGeometryInfoKHR*, const uint32_t*, VkAccelerationStructureBuildSizesInfoKHR*);
typedef void (*PFN_vkCmdBuildAccelerationStructuresKHR)(VkCommandBuffer, uint32_t, const VkAccelerationStructureBuildGeometryInfoKHR*, const VkAccelerationStructureBuildRangeInfoKHR* const*);
typedef VkDeviceAddress (*PFN_vkGetAccelerationStructureDeviceAddressKHR)(VkDevice, const VkAccelerationStructureDeviceAddressInfoKHR*);

#define VK_MAX_ACCEL_STRUCTS 16u

typedef struct VkAccelSlot {
    int occupied;
    uint32_t gen;
    VkAccelerationStructureKHR blas;
    VkBuffer blas_buf;
    VkDeviceMemory blas_mem;
    uint64_t blas_alloc;
    VkAccelerationStructureKHR tlas;
    VkBuffer tlas_buf;
    VkDeviceMemory tlas_mem;
    uint64_t tlas_alloc;
} VkAccelSlot;

/* =========================================================================
 * Resource slot tables (bounded, generational handles)
 * =========================================================================*/
#define VK_DEFAULT_MAX_BUFFERS 1536u
#define VK_DEFAULT_MAX_TEXTURES 768u
#define VK_DEFAULT_MAX_SHADERS 64u
#define VK_DEFAULT_MAX_PIPELINES 64u
#define VK_AUTHORING_MAX_BUFFERS 4096u
#define VK_AUTHORING_MAX_TEXTURES 2048u
#define VK_AUTHORING_MAX_SHADERS 256u
#define VK_AUTHORING_MAX_PIPELINES 256u
#define VK_MAX_SAMPLERS 64u
#define VK_MAX_RENDER_PASSES 64u
#define VK_MAX_SWAPCHAIN_IMAGES 8u
#define VK_MAX_EXTRA_SWAPCHAINS 8u
#define VK_MAX_FB_CACHE 64u

typedef struct VkBufSlot {
    int occupied;
    uint32_t gen;
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint64_t size;
    uint64_t alloc_size;
    uint32_t usage,pool_page; uint64_t pool_offset;
    void* mapped;
} VkBufSlot;

typedef struct VkTexSlot {
    int occupied;
    uint32_t gen;
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory;
    uint64_t alloc_size;
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;
    uint32_t shape_depth,layers,usage; SageGpuTextureType shape_type;
    SageGpuFormat format;
    int32_t vk_format;
    int32_t current_layout;
    int is_depth;
    int is_linear;
    void* mapped;
} VkTexSlot;

typedef struct VkSamplerSlot {
    int occupied;
    uint32_t gen;
    VkSampler sampler;
} VkSamplerSlot;

typedef struct VkShaderSlot {
    int occupied;
    uint32_t gen;
    VkShaderModule module;
    SageGpuShaderStage stage;
    char entry[64];
} VkShaderSlot;

typedef struct VkPassSlot {
    int occupied;
    uint32_t gen;
    VkRenderPass render_pass;
    uint32_t color_count;
    int has_depth;
    int is_swapchain_pass;
    int32_t color_final_layout;
    int32_t color_final_layouts[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    int32_t depth_final_layout;
    int color_load[SAGE_GPU_MAX_COLOR_ATTACHMENTS],depth_load;
} VkPassSlot;

typedef struct VkPipeSlot {
    int occupied;
    uint32_t gen;
    VkPipeline pipeline;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set_layout;
    int is_compute;
    uint32_t push_constant_size;
    uint32_t binding_count;
    int32_t binding_types[SAGE_GPU_MAX_BINDINGS];
} VkPipeSlot;

typedef struct VkFbCacheEntry {
    int occupied;
    VkRenderPass render_pass;
    uint32_t attachment_count;
    VkImageView views[SAGE_GPU_MAX_COLOR_ATTACHMENTS + 1u];
    int32_t width;
    int32_t height;
    VkFramebuffer framebuffer;
} VkFbCacheEntry;

typedef struct VkExtraSwapchainSlot {
    int occupied;
    uint32_t gen;
    SageGpuHostHooks host;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    int32_t format;
    int32_t w;
    int32_t h;
    int32_t vsync;
    uint32_t image_count;
    VkImage images[VK_MAX_SWAPCHAIN_IMAGES];
    VkImageView views[VK_MAX_SWAPCHAIN_IMAGES];
    VkSemaphore img_avail_sem;
    VkSemaphore render_done_sem;
    uint32_t acquired_image;
    int acquired_this_frame;
    int needs_recreate;
} VkExtraSwapchainSlot;

typedef struct VkExtPage { VkDeviceMemory memory; uint64_t size; uint32_t memory_type,refs; } VkExtPage;
typedef struct VkBackend {
    SageGpuHostHooks host;
    void* dl_handle;
    PFN_vkGetInstanceProcAddr dl_gipa;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    uint32_t api_version_packed;
    uint32_t trace_vendor_id,trace_device_id,trace_driver_version,trace_device_type;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkCommandBuffer util_cmd;
    VkDescriptorPool desc_pool;
    uint64_t pipeline_cache;
    VkFence fence;
    VkFence util_fence;

    /* Swapchain state (zero-copy desktop presentation). */
    SageGpuPresentMode present_mode;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    int32_t swapchain_format;
    int32_t swapchain_w;
    int32_t swapchain_h;
    int32_t vsync;
    uint32_t swapchain_image_count;
    VkImage swapchain_images[VK_MAX_SWAPCHAIN_IMAGES];
    VkImageView swapchain_views[VK_MAX_SWAPCHAIN_IMAGES];
    VkSemaphore img_avail_sem;
    VkSemaphore render_done_sem;
    uint32_t acquired_image;
    int frame_has_swapchain;
    int swapchain_needs_recreate;
    VkExtraSwapchainSlot extra_swapchains[VK_MAX_EXTRA_SWAPCHAINS];

    /* Persistent pooled readback/upload staging buffer (zero per-frame BO churn). */
    VkBuffer staging_buf;
    VkDeviceMemory staging_mem;
    uint64_t staging_size;
    void* staging_mapped;

    /* Budget & device info. */
    char device_name[128];
    char api_version[64];
    SageGpuBudgetProfile budget_profile;
    uint64_t memory_budget_bytes;
    uint64_t warning_budget_bytes;
    uint64_t memory_used_bytes;
    int has_compute;
    int has_astc;
    int has_anisotropy;
    int has_ray_query;
    uint64_t ext_peak,ext_allocations,ext_live_allocations;
    int ext_device_lost,ext_device_error; uint8_t ext_uuid[16];
    VkExtPage ext_pages[64];
    double last_gpu_time_ms;
    /* M21 timestamp queries: [0] = frame start, [1] = frame end */
    VkQueryPool ts_pool;
    int ts_pending;
    double ts_period_ns;
    uint64_t ts_mask;
    double ts_gpu_ms;
    int ts_valid;
    uint64_t trace_timestamp_serial;
    int ts_frame_presented;
    PFN_vkCreateQueryPool fpCreateQueryPool;
    PFN_vkDestroyQueryPool fpDestroyQueryPool;
    PFN_vkCmdResetQueryPool fpCmdResetQueryPool;
    PFN_vkCmdWriteTimestamp fpCmdWriteTimestamp;
    PFN_vkGetQueryPoolResults fpGetQueryPoolResults;

    /* Resource tables (dynamically sized for compact KUMO vs expanded desktop authoring). */
    uint32_t max_buffers;
    uint32_t max_textures;
    uint32_t max_shaders;
    uint32_t max_pipelines;
    VkBufSlot* buffers;
    VkTexSlot* textures;
    VkSamplerSlot samplers[VK_MAX_SAMPLERS];
    VkShaderSlot* shaders;
    VkPassSlot passes[VK_MAX_RENDER_PASSES];
    VkPipeSlot* pipelines;
    VkFbCacheEntry fb_cache[VK_MAX_FB_CACHE];
    VkAccelSlot accel_structs[VK_MAX_ACCEL_STRUCTS];

    /* Active frame recording state. */
    int in_frame;
    int in_render_pass;
    VkRenderPass active_render_pass;
    int32_t active_pass_w;
    int32_t active_pass_h;
    VkPipeSlot* bound_pipe;
    VkBufSlot* bound_ubos[SAGE_GPU_MAX_BINDINGS];
    VkBufSlot* bound_ssbos[SAGE_GPU_MAX_BINDINGS];
    VkTexSlot* bound_tex[SAGE_GPU_MAX_BINDINGS];
    VkSamplerSlot* bound_samp[SAGE_GPU_MAX_BINDINGS];
    VkAccelSlot* bound_accel[SAGE_GPU_MAX_BINDINGS];
    int descriptors_dirty;

    /* Loaded function pointers. */
    PFN_vkGetDeviceProcAddr fpGetDeviceProcAddr;
    PFN_vkEnumerateInstanceExtensionProperties fpEnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance fpCreateInstance;
    PFN_vkDestroyInstance fpDestroyInstance;
    PFN_vkEnumeratePhysicalDevices fpEnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties fpGetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceFeatures fpGetPhysicalDeviceFeatures;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties fpGetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties fpGetPhysicalDeviceMemoryProperties;
    PFN_vkEnumerateDeviceExtensionProperties fpEnumerateDeviceExtensionProperties;
    PFN_vkCreateDevice fpCreateDevice;
    PFN_vkDestroyDevice fpDestroyDevice;
    PFN_vkGetDeviceQueue fpGetDeviceQueue;
    PFN_vkDeviceWaitIdle fpDeviceWaitIdle;
    PFN_vkQueueSubmit fpQueueSubmit;
    PFN_vkQueueWaitIdle fpQueueWaitIdle;
    PFN_vkCreateCommandPool fpCreateCommandPool;
    PFN_vkDestroyCommandPool fpDestroyCommandPool;
    PFN_vkAllocateCommandBuffers fpAllocateCommandBuffers;
    PFN_vkResetCommandBuffer fpResetCommandBuffer;
    PFN_vkBeginCommandBuffer fpBeginCommandBuffer;
    PFN_vkEndCommandBuffer fpEndCommandBuffer;
    PFN_vkCreateFence fpCreateFence;
    PFN_vkDestroyFence fpDestroyFence;
    PFN_vkWaitForFences fpWaitForFences;
    PFN_vkResetFences fpResetFences;
    PFN_vkCreateSemaphore fpCreateSemaphore;
    PFN_vkDestroySemaphore fpDestroySemaphore;
    PFN_vkCreateBuffer fpCreateBuffer;
    PFN_vkDestroyBuffer fpDestroyBuffer;
    PFN_vkGetBufferMemoryRequirements fpGetBufferMemoryRequirements;
    PFN_vkBindBufferMemory fpBindBufferMemory;
    PFN_vkCreateImage fpCreateImage;
    PFN_vkDestroyImage fpDestroyImage;
    PFN_vkGetImageMemoryRequirements fpGetImageMemoryRequirements;
    PFN_vkBindImageMemory fpBindImageMemory;
    PFN_vkCreateImageView fpCreateImageView;
    PFN_vkDestroyImageView fpDestroyImageView;
    PFN_vkCreateSampler fpCreateSampler;
    PFN_vkDestroySampler fpDestroySampler;
    PFN_vkAllocateMemory fpAllocateMemory;
    PFN_vkFreeMemory fpFreeMemory;
    PFN_vkMapMemory fpMapMemory;
    PFN_vkUnmapMemory fpUnmapMemory;
    PFN_vkCreateShaderModule fpCreateShaderModule;
    PFN_vkDestroyShaderModule fpDestroyShaderModule;
    PFN_vkCreateRenderPass fpCreateRenderPass;
    PFN_vkDestroyRenderPass fpDestroyRenderPass;
    PFN_vkCreateFramebuffer fpCreateFramebuffer;
    PFN_vkDestroyFramebuffer fpDestroyFramebuffer;
    PFN_vkCreateDescriptorSetLayout fpCreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout fpDestroyDescriptorSetLayout;
    PFN_vkCreateDescriptorPool fpCreateDescriptorPool;
    PFN_vkDestroyDescriptorPool fpDestroyDescriptorPool;
    PFN_vkResetDescriptorPool fpResetDescriptorPool;
    PFN_vkAllocateDescriptorSets fpAllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets fpUpdateDescriptorSets;
    PFN_vkCreatePipelineCache fpCreatePipelineCache;
    PFN_vkDestroyPipelineCache fpDestroyPipelineCache;
    PFN_vkGetPipelineCacheData fpGetPipelineCacheData;
    PFN_vkCreatePipelineLayout fpCreatePipelineLayout;
    PFN_vkDestroyPipelineLayout fpDestroyPipelineLayout;
    PFN_vkCreateGraphicsPipelines fpCreateGraphicsPipelines;
    PFN_vkCreateComputePipelines fpCreateComputePipelines;
    PFN_vkDestroyPipeline fpDestroyPipeline;
    PFN_vkCmdBeginRenderPass fpCmdBeginRenderPass;
    PFN_vkCmdNextSubpass fpCmdNextSubpass;
    PFN_vkCmdEndRenderPass fpCmdEndRenderPass;
    PFN_vkCmdSetViewport fpCmdSetViewport;
    PFN_vkCmdSetScissor fpCmdSetScissor;
    PFN_vkCmdBindPipeline fpCmdBindPipeline;
    PFN_vkCmdBindDescriptorSets fpCmdBindDescriptorSets;
    PFN_vkCmdPushConstants fpCmdPushConstants;
    PFN_vkCmdBindVertexBuffers fpCmdBindVertexBuffers;
    PFN_vkCmdBindIndexBuffer fpCmdBindIndexBuffer;
    PFN_vkCmdDraw fpCmdDraw;
    PFN_vkCmdDrawIndexed fpCmdDrawIndexed;
    PFN_vkCmdDispatch fpCmdDispatch;
    PFN_vkCmdPipelineBarrier fpCmdPipelineBarrier;
    PFN_vkCmdCopyBufferToImage fpCmdCopyBufferToImage;
    PFN_vkCmdCopyImageToBuffer fpCmdCopyImageToBuffer;
    PFN_vkCmdBlitImage fpCmdBlitImage;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fpGetPhysicalDeviceSurfaceSupportKHR;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR fpGetPhysicalDeviceSurfaceCapabilitiesKHR;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fpGetPhysicalDeviceSurfaceFormatsKHR;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fpGetPhysicalDeviceSurfacePresentModesKHR;
    PFN_vkCreateSwapchainKHR fpCreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR fpDestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR fpGetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR fpAcquireNextImageKHR;
    PFN_vkQueuePresentKHR fpQueuePresentKHR;
    PFN_vkGetBufferDeviceAddress fpGetBufferDeviceAddress;
    PFN_vkCreateAccelerationStructureKHR fpCreateAccelerationStructureKHR;
    PFN_vkDestroyAccelerationStructureKHR fpDestroyAccelerationStructureKHR;
    PFN_vkGetAccelerationStructureBuildSizesKHR fpGetAccelerationStructureBuildSizesKHR;
    PFN_vkCmdBuildAccelerationStructuresKHR fpCmdBuildAccelerationStructuresKHR;
    PFN_vkGetAccelerationStructureDeviceAddressKHR fpGetAccelerationStructureDeviceAddressKHR;
} VkBackend;

static uint64_t vk_now_ns(void) {
#if defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
#endif
    return 0u;
}

static uint64_t vk_make_handle(uint32_t idx, uint32_t gen) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static uint32_t vk_handle_idx(uint64_t h) {
    uint32_t raw = (uint32_t)(h & 0xFFFFFFFFu);
    return raw ? raw - 1u : UINT32_MAX;
}

static uint32_t vk_handle_gen(uint64_t h) {
    return (uint32_t)(h >> 32);
}

static SageGpuProcAddress vk_resolve_inst(VkBackend* vk, VkInstance inst, const char* name) {
    if (vk->host.get_vk_proc_addr) {
        return vk->host.get_vk_proc_addr(vk->host.user_data, inst, name);
    }
    if (vk->dl_gipa) {
        return vk->dl_gipa(inst, name);
    }
    return NULL;
}

static SageGpuProcAddress vk_resolve_dev(VkBackend* vk, const char* name) {
    if (vk->fpGetDeviceProcAddr && vk->device) {
        SageGpuProcAddress p = vk->fpGetDeviceProcAddr(vk->device, name);
        if (p) return p;
    }
    return vk_resolve_inst(vk, vk->instance, name);
}

static int32_t map_vk_format(SageGpuFormat fmt) {
    switch (fmt) {
        case SAGE_GPU_FORMAT_RGBA8_UNORM:     return VK_FORMAT_R8G8B8A8_UNORM;
        case SAGE_GPU_FORMAT_BGRA8_UNORM:     return VK_FORMAT_B8G8R8A8_UNORM;
        case SAGE_GPU_FORMAT_RGBA16_FLOAT:    return VK_FORMAT_R16G16B16A16_SFLOAT;
        case SAGE_GPU_FORMAT_RGBA32_FLOAT:    return VK_FORMAT_R32G32B32A32_SFLOAT;
        case SAGE_GPU_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
        case SAGE_GPU_FORMAT_D32_FLOAT:       return VK_FORMAT_D32_SFLOAT;
        case SAGE_GPU_FORMAT_ASTC_4x4_UNORM:  return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        case SAGE_GPU_FORMAT_ASTC_6x6_UNORM:  return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
        case SAGE_GPU_FORMAT_ASTC_8x8_UNORM:  return VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
        default:                              return VK_FORMAT_UNDEFINED;
    }
}

static int is_depth_format(SageGpuFormat fmt) {
    return fmt == SAGE_GPU_FORMAT_D24_UNORM_S8_UINT || fmt == SAGE_GPU_FORMAT_D32_FLOAT;
}

static int32_t find_memory_type(const VkBackend* vk, uint32_t type_bits, VkFlags required) {
    uint32_t i;
    for (i = 0u; i < vk->mem_props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) &&
            (vk->mem_props.memoryTypes[i].propertyFlags & required) == required) {
            return (int32_t)i;
        }
    }
    return -1;
}

static SageResult vk_alloc_memory_flags(VkBackend* vk,
                                        const VkMemoryRequirements* req,
                                        VkFlags preferred,
                                        VkFlags fallback,
                                        VkFlags alloc_flags,
                                        VkDeviceMemory* out_mem) {
    int32_t mem_idx;
    VkMemoryAllocateInfo ai;
    VkMemoryAllocateFlagsInfo afi;
    if (vk->memory_budget_bytes != SAGE_GPU_MEMORY_BUDGET_UNLIMITED &&
        (req->size > vk->memory_budget_bytes ||
         vk->memory_used_bytes > vk->memory_budget_bytes - req->size)) {
        return SAGE_ERR_LIMIT;
    }
    mem_idx = find_memory_type(vk, req->memoryTypeBits, preferred);
    if (mem_idx < 0 && fallback) mem_idx = find_memory_type(vk, req->memoryTypeBits, fallback);
    if (mem_idx < 0) mem_idx = find_memory_type(vk, req->memoryTypeBits, 0u);
    if (mem_idx < 0) return SAGE_ERR_RENDER;

    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req->size;
    ai.memoryTypeIndex = (uint32_t)mem_idx;
    if (alloc_flags) {
        memset(&afi, 0, sizeof(afi));
        afi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        afi.flags = alloc_flags;
        ai.pNext = &afi;
    }
    if (vk->fpAllocateMemory(vk->device, &ai, NULL, out_mem) != VK_SUCCESS) {
        return SAGE_ERR_NOMEM;
    }
    vk->memory_used_bytes += req->size;
    ++vk->ext_allocations; ++vk->ext_live_allocations;
    if(vk->memory_used_bytes>vk->ext_peak)vk->ext_peak=vk->memory_used_bytes;
    return SAGE_OK;
}

static SageResult vk_alloc_memory(VkBackend* vk,
                                  const VkMemoryRequirements* req,
                                  VkFlags preferred,
                                  VkFlags fallback,
                                  VkDeviceMemory* out_mem) {
    return vk_alloc_memory_flags(vk, req, preferred, fallback, 0u, out_mem);
}

static void vk_free_memory(VkBackend* vk, VkDeviceMemory mem, uint64_t alloc_size) {
    if (mem != VK_NULL_HANDLE) {
        vk->fpFreeMemory(vk->device, mem, NULL);
        if(vk->ext_live_allocations)--vk->ext_live_allocations;
        if (vk->memory_used_bytes >= alloc_size) vk->memory_used_bytes -= alloc_size;
        else vk->memory_used_bytes = 0u;
    }
}

static void vk_clear_fb_cache(VkBackend* vk) {
    uint32_t i;
    for (i = 0u; i < VK_MAX_FB_CACHE; ++i) {
        if (vk->fb_cache[i].occupied && vk->fb_cache[i].framebuffer != VK_NULL_HANDLE) {
            vk->fpDestroyFramebuffer(vk->device, vk->fb_cache[i].framebuffer, NULL);
        }
        memset(&vk->fb_cache[i], 0, sizeof(vk->fb_cache[i]));
    }
}

static SageResult vk_ensure_staging(VkBackend* vk, uint64_t needed) {
    VkBufferCreateInfo bci;
    VkMemoryRequirements req;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* mapped = NULL;
    SageResult res;

    if (needed <= vk->staging_size && vk->staging_buf != VK_NULL_HANDLE) return SAGE_OK;
    if (needed < 65536u) needed = 65536u;

    if (vk->staging_buf != VK_NULL_HANDLE) {
        vk->fpDeviceWaitIdle(vk->device);
        if (vk->staging_mapped) vk->fpUnmapMemory(vk->device, vk->staging_mem);
        vk->fpDestroyBuffer(vk->device, vk->staging_buf, NULL);
        vk_free_memory(vk, vk->staging_mem, vk->staging_size);
        vk->staging_buf = VK_NULL_HANDLE;
        vk->staging_mem = VK_NULL_HANDLE;
        vk->staging_mapped = NULL;
        vk->staging_size = 0u;
    }

    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = needed;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->fpCreateBuffer(vk->device, &bci, NULL, &buf) != VK_SUCCESS) return SAGE_ERR_RENDER;

    vk->fpGetBufferMemoryRequirements(vk->device, buf, &req);
    res = vk_alloc_memory(vk, &req,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                          &mem);
    if (res != SAGE_OK) {
        vk->fpDestroyBuffer(vk->device, buf, NULL);
        return res;
    }
    if (vk->fpBindBufferMemory(vk->device, buf, mem, 0u) != VK_SUCCESS ||
        vk->fpMapMemory(vk->device, mem, 0u, req.size, 0u, &mapped) != VK_SUCCESS) {
        vk->fpDestroyBuffer(vk->device, buf, NULL);
        vk_free_memory(vk, mem, req.size);
        return SAGE_ERR_RENDER;
    }
    vk->staging_buf = buf;
    vk->staging_mem = mem;
    vk->staging_size = req.size;
    vk->staging_mapped = mapped;
    return SAGE_OK;
}

static SageResult vk_begin_util_cmd(VkBackend* vk) {
    VkCommandBufferBeginInfo bi;
    vk->fpResetCommandBuffer(vk->util_cmd, 0u);
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vk->fpBeginCommandBuffer(vk->util_cmd, &bi) == VK_SUCCESS ? SAGE_OK : SAGE_ERR_RENDER;
}

static SageResult vk_end_util_cmd(VkBackend* vk) {
    VkSubmitInfo si;
    if (vk->fpEndCommandBuffer(vk->util_cmd) != VK_SUCCESS) return SAGE_ERR_RENDER;
    vk->fpResetFences(vk->device, 1u, &vk->util_fence);
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &vk->util_cmd;
    if (vk->fpQueueSubmit(vk->queue, 1u, &si, vk->util_fence) != VK_SUCCESS) return SAGE_ERR_RENDER;
    return vk->fpWaitForFences(vk->device, 1u, &vk->util_fence, VK_TRUE, ~0ull) == VK_SUCCESS
               ? SAGE_OK
               : SAGE_ERR_RENDER;
}

static void vk_transition_image_mips(VkBackend* vk,
                                     VkCommandBuffer cmd,
                                     VkImage image,
                                     VkFlags aspect,
                                     uint32_t base_mip,
                                     uint32_t mip_count,
                                     int32_t old_layout,
                                     int32_t new_layout) {
    VkImageMemoryBarrier bar;
    if (old_layout == new_layout) return;
    memset(&bar, 0, sizeof(bar));
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    bar.oldLayout = old_layout;
    bar.newLayout = new_layout;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = image;
    bar.subresourceRange.aspectMask = aspect;
    bar.subresourceRange.baseMipLevel = base_mip;
    bar.subresourceRange.levelCount = mip_count;
    bar.subresourceRange.baseArrayLayer = 0u;
    bar.subresourceRange.layerCount = 1u;
    { uint32_t ti; for(ti=0;ti<vk->max_textures;++ti)if(vk->textures[ti].occupied && vk->textures[ti].image==image) { bar.subresourceRange.layerCount=vk->textures[ti].layers; break; } }
    vk->fpCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0u, 0u, NULL, 0u, NULL, 1u, &bar);
}

static void vk_transition_image(VkBackend* vk,
                                VkCommandBuffer cmd,
                                VkImage image,
                                VkFlags aspect,
                                int32_t old_layout,
                                int32_t new_layout) {
    vk_transition_image_mips(vk, cmd, image, aspect, 0u, 1u, old_layout, new_layout);
}

static void vk_destroy_swapchain_objects(VkBackend* vk) {
    uint32_t i;
    vk_clear_fb_cache(vk);
    for (i = 0u; i < vk->swapchain_image_count; ++i) {
        if (vk->swapchain_views[i] != VK_NULL_HANDLE) {
            vk->fpDestroyImageView(vk->device, vk->swapchain_views[i], NULL);
            vk->swapchain_views[i] = VK_NULL_HANDLE;
        }
    }
    vk->swapchain_image_count = 0u;
    if (vk->swapchain != VK_NULL_HANDLE && vk->fpDestroySwapchainKHR) {
        vk->fpDestroySwapchainKHR(vk->device, vk->swapchain, NULL);
        vk->swapchain = VK_NULL_HANDLE;
    }
}

static SageResult vk_create_swapchain_objects(VkBackend* vk,
                                              int32_t req_w,
                                              int32_t req_h,
                                              int32_t vsync) {
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR formats[32];
    uint32_t format_count = 32u;
    int32_t modes[8];
    uint32_t mode_count = 8u;
    VkSurfaceFormatKHR chosen_fmt;
    int32_t chosen_mode = VK_PRESENT_MODE_FIFO_KHR;
    VkExtent2D extent;
    uint32_t img_count;
    VkSwapchainCreateInfoKHR sci;
    uint32_t i;

    if (vk->surface == VK_NULL_HANDLE || !vk->fpCreateSwapchainKHR) return SAGE_ERR_RENDER;
    if (vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->phys, vk->surface, &caps) != VK_SUCCESS)
        return SAGE_ERR_RENDER;

    VkResult r_fmt = vk->fpGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, vk->surface, &format_count, formats);
    if ((r_fmt != VK_SUCCESS && r_fmt != VK_INCOMPLETE) || format_count == 0u) {
        return SAGE_ERR_RENDER;
    }
    chosen_fmt = formats[0];
    for (i = 0u; i < format_count; ++i) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosen_fmt = formats[i];
            break;
        }
    }

    {
        VkResult r_pm = vk->fpGetPhysicalDeviceSurfacePresentModesKHR(vk->phys, vk->surface, &mode_count, modes);
        if (r_pm == VK_SUCCESS || r_pm == VK_INCOMPLETE) {
            if (!vsync) {
                for (i = 0u; i < mode_count; ++i) {
                    if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                        chosen_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                        break;
                    }
                    if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
                        chosen_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                    }
                }
            }
        }
    }

    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0u) {
        extent = caps.currentExtent;
    } else {
        uint32_t w = (uint32_t)(req_w > 1 ? req_w : 1);
        uint32_t h = (uint32_t)(req_h > 1 ? req_h : 1);
        if (w < caps.minImageExtent.width) w = caps.minImageExtent.width;
        if (w > caps.maxImageExtent.width) w = caps.maxImageExtent.width;
        if (h < caps.minImageExtent.height) h = caps.minImageExtent.height;
        if (h > caps.maxImageExtent.height) h = caps.maxImageExtent.height;
        extent.width = w;
        extent.height = h;
    }
    if (extent.width == 0u || extent.height == 0u) return SAGE_ERR_RENDER;

    img_count = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0u && img_count > caps.maxImageCount) img_count = caps.maxImageCount;
    if (img_count > VK_MAX_SWAPCHAIN_IMAGES) img_count = VK_MAX_SWAPCHAIN_IMAGES;

    vk_destroy_swapchain_objects(vk);

    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = vk->surface;
    sci.minImageCount = img_count;
    sci.imageFormat = chosen_fmt.format;
    sci.imageColorSpace = chosen_fmt.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1u;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
        sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = chosen_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = VK_NULL_HANDLE;

    if (vk->fpCreateSwapchainKHR(vk->device, &sci, NULL, &vk->swapchain) != VK_SUCCESS) {
        return SAGE_ERR_RENDER;
    }

    img_count = VK_MAX_SWAPCHAIN_IMAGES;
    if (vk->fpGetSwapchainImagesKHR(vk->device, vk->swapchain, &img_count, vk->swapchain_images) != VK_SUCCESS ||
        img_count == 0u) {
        vk_destroy_swapchain_objects(vk);
        return SAGE_ERR_RENDER;
    }
    vk->swapchain_image_count = img_count;
    vk->swapchain_format = chosen_fmt.format;
    vk->swapchain_w = (int32_t)extent.width;
    vk->swapchain_h = (int32_t)extent.height;
    vk->vsync = vsync ? 1 : 0;

    for (i = 0u; i < img_count; ++i) {
        VkImageViewCreateInfo ivci;
        memset(&ivci, 0, sizeof(ivci));
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = vk->swapchain_images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = chosen_fmt.format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1u;
        ivci.subresourceRange.layerCount = 1u;
        if (vk->fpCreateImageView(vk->device, &ivci, NULL, &vk->swapchain_views[i]) != VK_SUCCESS) {
            vk_destroy_swapchain_objects(vk);
            return SAGE_ERR_RENDER;
        }
    }
    vk->swapchain_needs_recreate = 0;
    return SAGE_OK;
}

/* =========================================================================
 * Backend Operations
 * =========================================================================*/
static void vk_get_info(const void* impl, SageGpuInfo* out_info) {
    const VkBackend* vk = (const VkBackend*)impl;
    memset(out_info, 0, sizeof(*out_info));
    out_info->backend = SAGE_GPU_BACKEND_VULKAN;
    out_info->present_mode = vk->present_mode;
    memcpy(out_info->device_name, vk->device_name, sizeof(out_info->device_name));
    memcpy(out_info->api_version, vk->api_version, sizeof(out_info->api_version));
    out_info->memory_budget_bytes = vk->memory_budget_bytes;
    out_info->memory_used_bytes = vk->memory_used_bytes;
    out_info->swapchain_width = vk->swapchain_w;
    out_info->swapchain_height = vk->swapchain_h;
    out_info->is_gles = 0;
    out_info->has_compute = vk->has_compute;
    out_info->has_astc = vk->has_astc;
    out_info->has_fp16 = 1;
    out_info->has_ray_query = vk->has_ray_query;
    out_info->last_gpu_time_ms = vk->last_gpu_time_ms;
    out_info->budget_profile = vk->budget_profile;
    out_info->warning_budget_bytes = vk->warning_budget_bytes;
    out_info->warning_budget_exceeded =
        (vk->warning_budget_bytes > 0u && vk->memory_used_bytes > vk->warning_budget_bytes) ? 1 : 0;
}

static SageResult vk_wait_idle(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    return vk->fpDeviceWaitIdle(vk->device) == VK_SUCCESS ? SAGE_OK : SAGE_ERR_RENDER;
}

static SageResult vk_swapchain_resize(void* impl, int32_t width, int32_t height, int32_t vsync) {
    VkBackend* vk = (VkBackend*)impl;
    if (vk->present_mode != SAGE_GPU_PRESENT_SWAPCHAIN || vk->surface == VK_NULL_HANDLE) {
        vk->swapchain_w = width;
        vk->swapchain_h = height;
        vk->vsync = vsync ? 1 : 0;
        return SAGE_OK;
    }
    vk->fpDeviceWaitIdle(vk->device);
    return vk_create_swapchain_objects(vk, width, height, vsync);
}

static VkBufSlot* vk_get_buf(VkBackend* vk, SageGpuBuffer h) {
    uint32_t idx = vk_handle_idx(h);
    if (!vk->buffers || idx >= vk->max_buffers || !vk->buffers[idx].occupied ||
        vk->buffers[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->buffers[idx];
}

static VkTexSlot* vk_get_tex(VkBackend* vk, SageGpuTexture h) {
    uint32_t idx = vk_handle_idx(h);
    if (!vk->textures || idx >= vk->max_textures || !vk->textures[idx].occupied ||
        vk->textures[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->textures[idx];
}

static VkSamplerSlot* vk_get_sampler(VkBackend* vk, SageGpuSampler h) {
    uint32_t idx = vk_handle_idx(h);
    if (idx >= VK_MAX_SAMPLERS || !vk->samplers[idx].occupied ||
        vk->samplers[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->samplers[idx];
}

static VkShaderSlot* vk_get_shader(VkBackend* vk, SageGpuShader h) {
    uint32_t idx = vk_handle_idx(h);
    if (!vk->shaders || idx >= vk->max_shaders || !vk->shaders[idx].occupied ||
        vk->shaders[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->shaders[idx];
}

static VkPassSlot* vk_get_pass(VkBackend* vk, SageGpuRenderPass h) {
    uint32_t idx = vk_handle_idx(h);
    if (idx >= VK_MAX_RENDER_PASSES || !vk->passes[idx].occupied ||
        vk->passes[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->passes[idx];
}

static VkPipeSlot* vk_get_pipe(VkBackend* vk, SageGpuPipeline h) {
    uint32_t idx = vk_handle_idx(h);
    if (!vk->pipelines || idx >= vk->max_pipelines || !vk->pipelines[idx].occupied ||
        vk->pipelines[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->pipelines[idx];
}

static VkExtraSwapchainSlot* vk_get_extra_swapchain(VkBackend* vk, SageGpuSwapchain h) {
    uint32_t idx = vk_handle_idx(h);
    if (idx >= VK_MAX_EXTRA_SWAPCHAINS || !vk->extra_swapchains[idx].occupied ||
        vk->extra_swapchains[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->extra_swapchains[idx];
}

static SageResult vk_buffer_create(void* impl, const SageGpuBufferDesc* desc, SageGpuBuffer* out_buf) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = vk->max_buffers;
    uint32_t i;
    VkFlags usage = 0u;
    VkBufferCreateInfo bci;
    VkMemoryRequirements req;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* mapped = NULL;
    SageResult res;

    if (!desc || desc->size_bytes == 0u || !out_buf) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < vk->max_buffers; ++i) {
        if (!vk->buffers[i].occupied) { slot = i; break; }
    }
    if (slot == vk->max_buffers) return SAGE_ERR_LIMIT;

    if (desc->usage & SAGE_GPU_BUFFER_INDIRECT) usage |= 0x00000100u;
    if (desc->usage & SAGE_GPU_BUFFER_VERTEX) usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_INDEX) usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_UNIFORM) usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_STORAGE) usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_TRANSFER_SRC) usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_TRANSFER_DST) usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if ((desc->usage & SAGE_GPU_BUFFER_ACCEL_INPUT) && vk->has_ray_query) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = desc->size_bytes;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->fpCreateBuffer(vk->device, &bci, NULL, &buf) != VK_SUCCESS) return SAGE_ERR_RENDER;

    vk->fpGetBufferMemoryRequirements(vk->device, buf, &req);
    /* Use host-visible coherent memory (unified on Apple Silicon & RK3588 Mali) so upload/readback stay zero-copy. */
    res = vk_alloc_memory_flags(
        vk, &req,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        ((desc->usage & SAGE_GPU_BUFFER_ACCEL_INPUT) && vk->has_ray_query)
            ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
        &mem);
    if (res != SAGE_OK) {
        vk->fpDestroyBuffer(vk->device, buf, NULL);
        return res;
    }
    if (vk->fpBindBufferMemory(vk->device, buf, mem, 0u) != VK_SUCCESS ||
        vk->fpMapMemory(vk->device, mem, 0u, req.size, 0u, &mapped) != VK_SUCCESS) {
        vk->fpDestroyBuffer(vk->device, buf, NULL);
        vk_free_memory(vk, mem, req.size);
        return SAGE_ERR_RENDER;
    }
    if (desc->initial_data) {
        memcpy(mapped, desc->initial_data, (size_t)desc->size_bytes);
    }

    vk->buffers[slot].occupied = 1;
    vk->buffers[slot].gen++;
    if (vk->buffers[slot].gen == 0u) vk->buffers[slot].gen = 1u;
    vk->buffers[slot].usage=desc->usage; vk->buffers[slot].pool_page=0;
    vk->buffers[slot].buffer = buf;
    vk->buffers[slot].memory = mem;
    vk->buffers[slot].size = desc->size_bytes;
    vk->buffers[slot].alloc_size = req.size;
    vk->buffers[slot].mapped = mapped;
    *out_buf = vk_make_handle(slot, vk->buffers[slot].gen);
    return SAGE_OK;
}

static void vk_buffer_destroy(void* impl, SageGpuBuffer handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!b) return;
    vk->fpDeviceWaitIdle(vk->device);
    if (b->mapped) vk->fpUnmapMemory(vk->device, b->memory);
    vk->fpDestroyBuffer(vk->device, b->buffer, NULL);
    if(b->pool_page) {
        VkExtPage *page=&vk->ext_pages[b->pool_page-1];
        if(--page->refs==0) { vk_free_memory(vk,page->memory,page->size); memset(page,0,sizeof(*page)); }
    } else vk_free_memory(vk, b->memory, b->alloc_size);
    b->occupied = 0;
    b->buffer = VK_NULL_HANDLE;
    b->memory = VK_NULL_HANDLE;
    b->mapped = NULL;
}

static SageResult vk_buffer_upload(void* impl, SageGpuBuffer handle, uint64_t offset, const void* data, uint64_t size) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!b || !data || offset > b->size || size > b->size - offset) return SAGE_ERR_ARGUMENT;
    if(!b->mapped)return SAGE_ERR_UNSUPPORTED;
    memcpy((uint8_t*)b->mapped + offset, data, (size_t)size);
    return SAGE_OK;
}

static SageResult vk_buffer_readback(void* impl, SageGpuBuffer handle, uint64_t offset, void* out_data, uint64_t size) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!b || !out_data || offset > b->size || size > b->size - offset) return SAGE_ERR_ARGUMENT;
    if(!b->mapped)return SAGE_ERR_UNSUPPORTED;
    vk->fpDeviceWaitIdle(vk->device);
    memcpy(out_data, (const uint8_t*)b->mapped + offset, (size_t)size);
    return SAGE_OK;
}

static SageResult vk_texture_create_shape(void* impl, const SageGpuTextureDesc* desc, uint32_t shape_depth,uint32_t layers,SageGpuTextureType shape_type,SageGpuTexture* out_tex) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = vk->max_textures;
    uint32_t i;
    int32_t vk_fmt;
    int depth;
    int is_transient;
    int is_linear;
    VkFlags usage = 0u;
    VkImageCreateInfo ici;
    VkMemoryRequirements req;
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivci;
    VkFlags pref_mem;
    VkFlags fb_mem;
    SageResult res;

    if (!desc || desc->width == 0u || desc->height == 0u || !out_tex) return SAGE_ERR_ARGUMENT;
    vk_fmt = map_vk_format(desc->format);
    if (vk_fmt == VK_FORMAT_UNDEFINED) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < vk->max_textures; ++i) {
        if (!vk->textures[i].occupied) { slot = i; break; }
    }
    if (slot == vk->max_textures) return SAGE_ERR_LIMIT;

    depth = is_depth_format(desc->format);
    is_transient = (desc->usage & SAGE_GPU_TEXTURE_TRANSIENT) != 0u;
    is_linear = (desc->usage & SAGE_GPU_TEXTURE_LINEAR_HOST) != 0u && !depth && !is_transient;

    if (desc->usage & SAGE_GPU_TEXTURE_SAMPLED) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (desc->usage & SAGE_GPU_TEXTURE_COLOR_ATTACHMENT) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (desc->usage & SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (desc->usage & SAGE_GPU_TEXTURE_STORAGE) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (is_transient) {
        usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        if (!depth && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
            usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        }
    } else {
        if (desc->usage & SAGE_GPU_TEXTURE_TRANSFER_SRC) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (desc->usage & SAGE_GPU_TEXTURE_TRANSFER_DST) usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!depth) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    /* Stored legacy render passes end in a shader-readable layout. Their native
     * images therefore need SAMPLED even when the public caller only reads back. */
    if(!is_transient && (usage&(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))usage|=VK_IMAGE_USAGE_SAMPLED_BIT;
    if (usage == 0u) usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = shape_type==SAGE_GPU_TEXTURE_3D?2:VK_IMAGE_TYPE_2D;
    ici.format = vk_fmt;
    ici.extent.width = desc->width;
    ici.extent.height = desc->height;
    ici.extent.depth = shape_depth;
    ici.mipLevels = desc->mip_levels ? desc->mip_levels : 1u;
    ici.arrayLayers = layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = is_linear ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vk->fpCreateImage(vk->device, &ici, NULL, &img) != VK_SUCCESS) {
        /* Fallback to optimal tiling if driver rejects linear color attachment. */
        if (is_linear) {
            is_linear = 0;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            if (vk->fpCreateImage(vk->device, &ici, NULL, &img) != VK_SUCCESS) {
                return SAGE_ERR_RENDER;
            }
        } else {
            return SAGE_ERR_RENDER;
        }
    }

    vk->fpGetImageMemoryRequirements(vk->device, img, &req);
    if (is_transient) {
        pref_mem = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
        fb_mem = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    } else if (is_linear) {
        pref_mem = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        fb_mem = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    } else {
        pref_mem = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        fb_mem = 0u;
    }

    res = vk_alloc_memory(vk, &req, pref_mem, fb_mem, &mem);
    if (res != SAGE_OK) {
        vk->fpDestroyImage(vk->device, img, NULL);
        return res;
    }
    if (vk->fpBindImageMemory(vk->device, img, mem, 0u) != VK_SUCCESS) {
        vk->fpDestroyImage(vk->device, img, NULL);
        vk_free_memory(vk, mem, req.size);
        return SAGE_ERR_RENDER;
    }

    memset(&ivci, 0, sizeof(ivci));
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = img;
    ivci.viewType = shape_type==SAGE_GPU_TEXTURE_3D?2:(shape_type==SAGE_GPU_TEXTURE_2D_ARRAY?5:VK_IMAGE_VIEW_TYPE_2D);
    ivci.format = vk_fmt;
    ivci.subresourceRange.aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = ici.mipLevels;
    ivci.subresourceRange.layerCount = layers;
    if (vk->fpCreateImageView(vk->device, &ivci, NULL, &view) != VK_SUCCESS) {
        vk->fpDestroyImage(vk->device, img, NULL);
        vk_free_memory(vk, mem, req.size);
        return SAGE_ERR_RENDER;
    }

    vk->textures[slot].occupied = 1;
    vk->textures[slot].gen++;
    if (vk->textures[slot].gen == 0u) vk->textures[slot].gen = 1u;
    vk->textures[slot].image = img;
    vk->textures[slot].view = view;
    vk->textures[slot].memory = mem;
    vk->textures[slot].alloc_size = req.size;
    vk->textures[slot].width = desc->width;
    vk->textures[slot].height = desc->height;
    vk->textures[slot].mip_levels = ici.mipLevels;
    vk->textures[slot].shape_type=shape_type;vk->textures[slot].shape_depth=shape_depth; vk->textures[slot].layers=layers; vk->textures[slot].usage=desc->usage;
    vk->textures[slot].format = desc->format;
    vk->textures[slot].vk_format = vk_fmt;
    vk->textures[slot].current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    vk->textures[slot].is_depth = depth;
    vk->textures[slot].is_linear = is_linear;
    vk->textures[slot].mapped = NULL;
    *out_tex = vk_make_handle(slot, vk->textures[slot].gen);
    return SAGE_OK;
}

static SageResult vk_texture_create(void *impl,const SageGpuTextureDesc *desc,SageGpuTexture *out) {
    return vk_texture_create_shape(impl,desc,1,1,0,out);
}
static void vk_texture_destroy(void* impl, SageGpuTexture handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, handle);
    if (!t) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk_clear_fb_cache(vk);
    if (t->mapped) vk->fpUnmapMemory(vk->device, t->memory);
    vk->fpDestroyImageView(vk->device, t->view, NULL);
    vk->fpDestroyImage(vk->device, t->image, NULL);
    vk_free_memory(vk, t->memory, t->alloc_size);
    t->occupied = 0;
    t->image = VK_NULL_HANDLE;
    t->view = VK_NULL_HANDLE;
    t->memory = VK_NULL_HANDLE;
    t->mapped = NULL;
}

static SageResult vk_texture_upload(void* impl, SageGpuTexture handle, const void* data, size_t size) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, handle);
    VkBufferImageCopy region;
    SageResult res;
    if (!t || !data || size == 0u || t->is_depth) return SAGE_ERR_ARGUMENT;

    if((t->shape_type!=SAGE_GPU_TEXTURE_2D) && t->mip_levels>1)return SAGE_ERR_UNSUPPORTED;
    { uint64_t required=sage_gpu_estimate_texture_bytes(t->format,t->width,t->height,1)*t->shape_depth*t->layers;
      if(required && size<required)return SAGE_ERR_ARGUMENT; }
    res = vk_ensure_staging(vk, (uint64_t)size);
    if (res != SAGE_OK) return res;
    memcpy(vk->staging_mapped, data, size);

    res = vk_begin_util_cmd(vk);
    if (res != SAGE_OK) return res;
    vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             0u, t->mip_levels, t->current_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&region, 0, sizeof(region));
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = t->layers;
    region.imageExtent.width = t->width;
    region.imageExtent.height = t->height;
    region.imageExtent.depth = t->shape_depth;
    vk->fpCmdCopyBufferToImage(vk->util_cmd, vk->staging_buf, t->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
    if (t->mip_levels > 1u && vk->fpCmdBlitImage) {
        int32_t mw = (int32_t)t->width;
        int32_t mh = (int32_t)t->height;
        uint32_t m;
        for (m = 1u; m < t->mip_levels; ++m) {
            int32_t nw = mw > 1 ? mw / 2 : 1;
            int32_t nh = mh > 1 ? mh / 2 : 1;
            VkImageBlit blit;
            vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     m - 1u, 1u,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            memset(&blit, 0, sizeof(blit));
            blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.srcSubresource.mipLevel = m - 1u;
            blit.srcSubresource.layerCount = 1u;
            blit.srcOffsets[1].x = mw; blit.srcOffsets[1].y = mh; blit.srcOffsets[1].z = 1;
            blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.dstSubresource.mipLevel = m;
            blit.dstSubresource.layerCount = 1u;
            blit.dstOffsets[1].x = nw; blit.dstOffsets[1].y = nh; blit.dstOffsets[1].z = 1;
            vk->fpCmdBlitImage(vk->util_cmd,
                               t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               1u, &blit, 1 /* VK_FILTER_LINEAR */);
            vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                     m - 1u, 1u,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            mw = nw;
            mh = nh;
        }
        vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 t->mip_levels - 1u, 1u,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 0u, t->mip_levels,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    t->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return vk_end_util_cmd(vk);
}

static SageResult vk_texture_upload_mip(void* impl,
                                        SageGpuTexture handle,
                                        uint32_t mip_level,
                                        const void* data,
                                        size_t size) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, handle);
    VkBufferImageCopy region;
    uint32_t mw, mh, m;
    SageResult res;
    if(t && (t->shape_type!=SAGE_GPU_TEXTURE_2D))return SAGE_ERR_UNSUPPORTED;
    if (!t || !data || size == 0u || t->is_depth || mip_level >= t->mip_levels) {
        return SAGE_ERR_ARGUMENT;
    }

    mw = t->width;
    mh = t->height;
    for (m = 0u; m < mip_level; ++m) {
        mw = mw > 1u ? mw / 2u : 1u;
        mh = mh > 1u ? mh / 2u : 1u;
    }

    res = vk_ensure_staging(vk, (uint64_t)size);
    if (res != SAGE_OK) return res;
    memcpy(vk->staging_mapped, data, size);

    res = vk_begin_util_cmd(vk);
    if (res != SAGE_OK) return res;
    vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             mip_level, 1u,
                             t->current_layout,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&region, 0, sizeof(region));
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mip_level;
    region.imageSubresource.layerCount = 1u;
    region.imageExtent.width = mw;
    region.imageExtent.height = mh;
    region.imageExtent.depth = 1u;
    vk->fpCmdCopyBufferToImage(vk->util_cmd, vk->staging_buf, t->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
    vk_transition_image_mips(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                             mip_level, 1u,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (mip_level + 1u == t->mip_levels) {
        t->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return vk_end_util_cmd(vk);
}

static SageResult vk_texture_readback_rgba8(void* impl, SageGpuTexture handle, uint8_t* out_rgba, int32_t stride_bytes) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, handle);
    uint64_t tight_size;
    VkBufferImageCopy region;
    SageResult res;
    uint32_t y;

    if(t && (t->shape_type!=SAGE_GPU_TEXTURE_2D))return SAGE_ERR_UNSUPPORTED;
    if (!t || !out_rgba || t->is_depth ||
        (t->format != SAGE_GPU_FORMAT_RGBA8_UNORM && t->format != SAGE_GPU_FORMAT_BGRA8_UNORM) ||
        stride_bytes < (int32_t)(t->width * 4u)) {
        return SAGE_ERR_ARGUMENT;
    }

    tight_size = (uint64_t)t->width * (uint64_t)t->height * 4u;
    res = vk_ensure_staging(vk, tight_size);
    if (res != SAGE_OK) return res;

    vk->fpDeviceWaitIdle(vk->device);
    res = vk_begin_util_cmd(vk);
    if (res != SAGE_OK) return res;
    vk_transition_image(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                        t->current_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&region, 0, sizeof(region));
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1u;
    region.imageExtent.width = t->width;
    region.imageExtent.height = t->height;
    region.imageExtent.depth = 1u;
    vk->fpCmdCopyImageToBuffer(vk->util_cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               vk->staging_buf, 1u, &region);
    vk_transition_image(vk, vk->util_cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    t->current_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    res = vk_end_util_cmd(vk);
    if (res != SAGE_OK) return res;

    for (y = 0u; y < t->height; ++y) {
        const uint8_t* src_row = (const uint8_t*)vk->staging_mapped + (size_t)y * t->width * 4u;
        uint8_t* dst_row = out_rgba + (size_t)y * (size_t)stride_bytes;
        if (t->format == SAGE_GPU_FORMAT_BGRA8_UNORM) {
            uint32_t x;
            for (x = 0u; x < t->width; ++x) {
                dst_row[x * 4u + 0u] = src_row[x * 4u + 2u];
                dst_row[x * 4u + 1u] = src_row[x * 4u + 1u];
                dst_row[x * 4u + 2u] = src_row[x * 4u + 0u];
                dst_row[x * 4u + 3u] = src_row[x * 4u + 3u];
            }
        } else {
            memcpy(dst_row, src_row, (size_t)t->width * 4u);
        }
    }
    return SAGE_OK;
}

static int32_t map_address_mode(SageGpuAddressMode m) {
    switch (m) {
        case SAGE_GPU_ADDRESS_REPEAT:          return 0;
        case SAGE_GPU_ADDRESS_MIRRORED_REPEAT: return 1;
        default:                               return 2; /* CLAMP_TO_EDGE */
    }
}

static SageResult vk_sampler_create(void* impl, const SageGpuSamplerDesc* desc, SageGpuSampler* out_sampler) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = VK_MAX_SAMPLERS;
    uint32_t i;
    VkSamplerCreateInfo sci;
    VkSampler s = VK_NULL_HANDLE;
    if (!desc || !out_sampler) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < VK_MAX_SAMPLERS; ++i) {
        if (!vk->samplers[i].occupied) { slot = i; break; }
    }
    if (slot == VK_MAX_SAMPLERS) return SAGE_ERR_LIMIT;

    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = (desc->mag_filter == SAGE_GPU_FILTER_LINEAR) ? 1 : 0;
    sci.minFilter = (desc->min_filter == SAGE_GPU_FILTER_LINEAR) ? 1 : 0;
    sci.mipmapMode = (desc->mip_filter == SAGE_GPU_FILTER_LINEAR) ? 1 : 0;
    sci.addressModeU = map_address_mode(desc->address_u);
    sci.addressModeV = map_address_mode(desc->address_v);
    sci.addressModeW = map_address_mode(desc->address_w);
    if (vk->has_anisotropy &&
        desc->min_filter == SAGE_GPU_FILTER_LINEAR &&
        desc->mip_filter == SAGE_GPU_FILTER_LINEAR) {
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = 8.0f;
    }
    sci.maxLod = 16.0f;
    if (vk->fpCreateSampler(vk->device, &sci, NULL, &s) != VK_SUCCESS) return SAGE_ERR_RENDER;

    vk->samplers[slot].occupied = 1;
    vk->samplers[slot].gen++;
    if (vk->samplers[slot].gen == 0u) vk->samplers[slot].gen = 1u;
    vk->samplers[slot].sampler = s;
    *out_sampler = vk_make_handle(slot, vk->samplers[slot].gen);
    return SAGE_OK;
}

static void vk_sampler_destroy(void* impl, SageGpuSampler handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkSamplerSlot* s = vk_get_sampler(vk, handle);
    if (!s) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk->fpDestroySampler(vk->device, s->sampler, NULL);
    s->occupied = 0;
    s->sampler = VK_NULL_HANDLE;
}

static SageResult vk_shader_create(void* impl, const SageGpuShaderDesc* desc, SageGpuShader* out_shader) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = vk->max_shaders;
    uint32_t i;
    VkShaderModuleCreateInfo smci;
    VkShaderModule mod = VK_NULL_HANDLE;
    const char* entry;
    if (!desc || !desc->spirv_words || desc->spirv_word_count == 0u || !out_shader)
        return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < vk->max_shaders; ++i) {
        if (!vk->shaders[i].occupied) { slot = i; break; }
    }
    if (slot == vk->max_shaders) return SAGE_ERR_LIMIT;

    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = desc->spirv_word_count * sizeof(uint32_t);
    smci.pCode = desc->spirv_words;
    if (vk->fpCreateShaderModule(vk->device, &smci, NULL, &mod) != VK_SUCCESS)
        return SAGE_ERR_RENDER;

    vk->shaders[slot].occupied = 1;
    vk->shaders[slot].gen++;
    if (vk->shaders[slot].gen == 0u) vk->shaders[slot].gen = 1u;
    vk->shaders[slot].module = mod;
    vk->shaders[slot].stage = desc->stage;
    entry = desc->entry_point ? desc->entry_point : "main";
    snprintf(vk->shaders[slot].entry, sizeof(vk->shaders[slot].entry), "%s", entry);
    *out_shader = vk_make_handle(slot, vk->shaders[slot].gen);
    return SAGE_OK;
}

static void vk_shader_destroy(void* impl, SageGpuShader handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkShaderSlot* s = vk_get_shader(vk, handle);
    if (!s) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk->fpDestroyShaderModule(vk->device, s->module, NULL);
    s->occupied = 0;
    s->module = VK_NULL_HANDLE;
}

static int32_t map_load_op(SageGpuLoadOp op) {
    switch (op) {
        case SAGE_GPU_LOAD_OP_LOAD:      return 0;
        case SAGE_GPU_LOAD_OP_CLEAR:     return 1;
        default:                         return 2; /* DONT_CARE */
    }
}

static int32_t map_store_op(SageGpuStoreOp op) {
    return (op == SAGE_GPU_STORE_OP_DONT_CARE) ? 1 : 0;
}

static SageResult vk_render_pass_create(void* impl, const SageGpuRenderPassDesc* desc, SageGpuRenderPass* out_pass) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = VK_MAX_RENDER_PASSES;
    uint32_t i;
    uint32_t att_count = 0u;
    VkAttachmentDescription atts[SAGE_GPU_MAX_COLOR_ATTACHMENTS + 1u];
    VkAttachmentReference color_refs[SAGE_GPU_MAX_SUBPASSES][SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    VkAttachmentReference input_refs[SAGE_GPU_MAX_SUBPASSES][SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    VkAttachmentReference depth_ref;
    VkSubpassDescription subpasses[SAGE_GPU_MAX_SUBPASSES];
    VkSubpassDependency deps[SAGE_GPU_MAX_SUBPASSES + 2u];
    uint32_t subpass_count;
    uint32_t dep_count = 0u;
    VkRenderPassCreateInfo rpci;
    VkRenderPass rp = VK_NULL_HANDLE;
    int is_swapchain_pass = 0;
    int32_t color_final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    int32_t depth_final_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    int needs_external_dep = 0;
    int needs_load_dep = 0;

    if (!desc || desc->color_attachment_count > SAGE_GPU_MAX_COLOR_ATTACHMENTS || !out_pass)
        return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < VK_MAX_RENDER_PASSES; ++i) {
        if (!vk->passes[i].occupied) { slot = i; break; }
    }
    if (slot == VK_MAX_RENDER_PASSES) return SAGE_ERR_LIMIT;

    memset(atts, 0, sizeof(atts));
    for (i = 0u; i < desc->color_attachment_count; ++i) {
        const SageGpuAttachmentDesc* a = &desc->color_attachments[i];
        int32_t fmt = a->is_swapchain && vk->swapchain_format != VK_FORMAT_UNDEFINED
                          ? vk->swapchain_format
                          : map_vk_format(a->format);
        if (fmt == VK_FORMAT_UNDEFINED) return SAGE_ERR_ARGUMENT;
        if (a->is_swapchain) is_swapchain_pass = 1;
        atts[att_count].format = fmt;
        atts[att_count].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[att_count].loadOp = map_load_op(a->load_op);
        atts[att_count].storeOp = map_store_op(a->store_op);
        atts[att_count].stencilLoadOp = 2; /* DONT_CARE */
        atts[att_count].stencilStoreOp = 1; /* DONT_CARE */
        atts[att_count].initialLayout =
            (a->load_op == SAGE_GPU_LOAD_OP_LOAD && !a->is_swapchain)
                ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                : VK_IMAGE_LAYOUT_UNDEFINED;
        atts[att_count].finalLayout =
            a->is_swapchain
                ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                : (a->store_op == SAGE_GPU_STORE_OP_STORE
                       ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                       : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (!a->is_swapchain) {
            color_final_layout = atts[att_count].finalLayout;
            if (a->store_op == SAGE_GPU_STORE_OP_STORE) needs_external_dep = 1;
            if (a->load_op == SAGE_GPU_LOAD_OP_LOAD) needs_load_dep = 1;
        }
        att_count++;
    }

    if (desc->has_depth_attachment) {
        int32_t dfmt = map_vk_format(desc->depth_attachment.format);
        int is_trans = desc->depth_attachment.is_transient ? 1 : 0;
        SageGpuStoreOp eff_store = is_trans ? SAGE_GPU_STORE_OP_DONT_CARE : desc->depth_attachment.store_op;
        if (dfmt == VK_FORMAT_UNDEFINED) return SAGE_ERR_ARGUMENT;
        atts[att_count].format = dfmt;
        atts[att_count].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[att_count].loadOp = map_load_op(desc->depth_attachment.load_op);
        atts[att_count].storeOp = map_store_op(eff_store);
        atts[att_count].stencilLoadOp = 2;
        atts[att_count].stencilStoreOp = 1;
        atts[att_count].initialLayout =
            (desc->depth_attachment.load_op == SAGE_GPU_LOAD_OP_LOAD)
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                : VK_IMAGE_LAYOUT_UNDEFINED;
        depth_final_layout = (eff_store == SAGE_GPU_STORE_OP_STORE)
                                 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        if (eff_store == SAGE_GPU_STORE_OP_STORE) needs_external_dep = 1;
        if (desc->depth_attachment.load_op == SAGE_GPU_LOAD_OP_LOAD) needs_load_dep = 1;
        atts[att_count].finalLayout = depth_final_layout;
        depth_ref.attachment = att_count;
        depth_ref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        att_count++;
    }

    memset(subpasses, 0, sizeof(subpasses));
    memset(deps, 0, sizeof(deps));

    if (desc->subpass_count == 0u) {
        subpass_count = 1u;
        for (i = 0u; i < desc->color_attachment_count; ++i) {
            color_refs[0][i].attachment = i;
            color_refs[0][i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpasses[0].colorAttachmentCount = desc->color_attachment_count;
        subpasses[0].pColorAttachments = desc->color_attachment_count ? color_refs[0] : NULL;
        subpasses[0].pDepthStencilAttachment = desc->has_depth_attachment ? &depth_ref : NULL;
    } else {
        uint32_t s;
        if (desc->subpass_count > SAGE_GPU_MAX_SUBPASSES) return SAGE_ERR_ARGUMENT;
        subpass_count = desc->subpass_count;
        for (s = 0u; s < subpass_count; ++s) {
            const SageGpuSubpassDesc* sd = &desc->subpasses[s];
            uint32_t k;
            if (sd->color_attachment_count > SAGE_GPU_MAX_COLOR_ATTACHMENTS ||
                sd->input_attachment_count > SAGE_GPU_MAX_COLOR_ATTACHMENTS) {
                return SAGE_ERR_ARGUMENT;
            }
            for (k = 0u; k < sd->color_attachment_count; ++k) {
                color_refs[s][k].attachment = sd->color_attachments[k];
                color_refs[s][k].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
            for (k = 0u; k < sd->input_attachment_count; ++k) {
                input_refs[s][k].attachment = sd->input_attachments[k];
                input_refs[s][k].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            subpasses[s].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpasses[s].colorAttachmentCount = sd->color_attachment_count;
            subpasses[s].pColorAttachments = sd->color_attachment_count ? color_refs[s] : NULL;
            subpasses[s].inputAttachmentCount = sd->input_attachment_count;
            subpasses[s].pInputAttachments = sd->input_attachment_count ? input_refs[s] : NULL;
            subpasses[s].pDepthStencilAttachment =
                (sd->has_depth_attachment && desc->has_depth_attachment) ? &depth_ref : NULL;

            if (s > 0u) {
                deps[dep_count].srcSubpass = s - 1u;
                deps[dep_count].dstSubpass = s;
                deps[dep_count].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                deps[dep_count].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                deps[dep_count].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                deps[dep_count].dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                deps[dep_count].dependencyFlags = 1u; /* VK_DEPENDENCY_BY_REGION_BIT (on-tile Mali!) */
                dep_count++;
            }
        }
    }

    if (needs_load_dep && dep_count < SAGE_GPU_MAX_SUBPASSES + 2u) {
        deps[dep_count].srcSubpass = 0xFFFFFFFFu; /* VK_SUBPASS_EXTERNAL */
        deps[dep_count].dstSubpass = 0u;
        deps[dep_count].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       0x00000200u | /* VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT */
                                       0x00000080u;  /* VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT */
        deps[dep_count].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       0x00000100u | /* VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT */
                                       0x00000200u;  /* VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT */
        deps[dep_count].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        0x00000400u | /* VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT */
                                        VK_ACCESS_SHADER_READ_BIT;
        deps[dep_count].dstAccessMask = 0x00000080u | /* VK_ACCESS_COLOR_ATTACHMENT_READ_BIT */
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        0x00000200u | /* VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT */
                                        0x00000400u;  /* VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT */
        deps[dep_count].dependencyFlags = 1u; /* VK_DEPENDENCY_BY_REGION_BIT */
        dep_count++;
    }

    if (needs_external_dep && dep_count < SAGE_GPU_MAX_SUBPASSES + 2u) {
        /* TBDR-friendly narrow stage masks (no ALL_COMMANDS_BIT pipeline drain on MoltenVK / Mali panvk) */
        deps[dep_count].srcSubpass = subpass_count - 1u;
        deps[dep_count].dstSubpass = 0xFFFFFFFFu; /* VK_SUBPASS_EXTERNAL */
        deps[dep_count].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       0x00000200u; /* VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT */
        deps[dep_count].dstStageMask = 0x00000080u | /* VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT */
                                       0x00001000u;  /* VK_PIPELINE_STAGE_TRANSFER_BIT */
        deps[dep_count].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        0x00000400u; /* VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT */
        deps[dep_count].dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                        VK_ACCESS_TRANSFER_READ_BIT;
        deps[dep_count].dependencyFlags = 1u; /* VK_DEPENDENCY_BY_REGION_BIT */
        dep_count++;
    }

    memset(&rpci, 0, sizeof(rpci));
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = att_count;
    rpci.pAttachments = atts;
    rpci.subpassCount = subpass_count;
    rpci.pSubpasses = subpasses;
    rpci.dependencyCount = dep_count;
    rpci.pDependencies = dep_count ? deps : NULL;

    if (vk->fpCreateRenderPass(vk->device, &rpci, NULL, &rp) != VK_SUCCESS)
        return SAGE_ERR_RENDER;

    vk->passes[slot].occupied = 1;
    vk->passes[slot].gen++;
    if (vk->passes[slot].gen == 0u) vk->passes[slot].gen = 1u;
    vk->passes[slot].render_pass = rp;
    vk->passes[slot].color_count = desc->color_attachment_count;
    vk->passes[slot].has_depth = desc->has_depth_attachment ? 1 : 0;
    vk->passes[slot].is_swapchain_pass = is_swapchain_pass;
    vk->passes[slot].color_final_layout = color_final_layout;
    vk->passes[slot].depth_final_layout = depth_final_layout;
    for(i=0;i<desc->color_attachment_count;++i) {
        vk->passes[slot].color_load[i]=desc->color_attachments[i].load_op==SAGE_GPU_LOAD_OP_LOAD;
        vk->passes[slot].color_final_layouts[i]=atts[i].finalLayout;
    }
    vk->passes[slot].depth_load=desc->has_depth_attachment && desc->depth_attachment.load_op==SAGE_GPU_LOAD_OP_LOAD;
    *out_pass = vk_make_handle(slot, vk->passes[slot].gen);
    return SAGE_OK;
}

static void vk_render_pass_destroy(void* impl, SageGpuRenderPass handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkPassSlot* p = vk_get_pass(vk, handle);
    if (!p) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk_clear_fb_cache(vk);
    vk->fpDestroyRenderPass(vk->device, p->render_pass, NULL);
    p->occupied = 0;
    p->render_pass = VK_NULL_HANDLE;
}

static int32_t map_attrib_format(uint32_t comps) {
    switch (comps) {
        case 1u: return VK_FORMAT_R32_SFLOAT;
        case 2u: return VK_FORMAT_R32G32_SFLOAT;
        case 3u: return VK_FORMAT_R32G32B32_SFLOAT;
        case 4u: return VK_FORMAT_R32G32B32A32_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}

static int32_t map_compare_op(SageGpuCompareOp op) {
    switch (op) {
        case SAGE_GPU_COMPARE_LESS:          return VK_COMPARE_OP_LESS;
        case SAGE_GPU_COMPARE_LESS_OR_EQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case SAGE_GPU_COMPARE_GREATER:       return VK_COMPARE_OP_GREATER;
        case SAGE_GPU_COMPARE_EQUAL:         return VK_COMPARE_OP_EQUAL;
        default:                             return VK_COMPARE_OP_ALWAYS;
    }
}

static SageResult vk_graphics_pipeline_create(void* impl,
                                              const SageGpuGraphicsPipelineDesc* desc,
                                              SageGpuPipeline* out_pipe) {
    VkBackend* vk = (VkBackend*)impl;
    VkShaderSlot* vs;
    VkShaderSlot* fs;
    VkPassSlot* rp;
    uint32_t slot = vk->max_pipelines;
    uint32_t i;
    VkDescriptorSetLayoutBinding bindings[SAGE_GPU_MAX_BINDINGS];
    uint32_t bcount = 0u;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPushConstantRange pcr;
    VkPipelineLayoutCreateInfo plci;
    VkPipelineShaderStageCreateInfo stages[2];
    VkVertexInputBindingDescription vbind;
    VkVertexInputAttributeDescription vattrs[SAGE_GPU_MAX_VERTEX_ATTRIBUTES];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cb_atts[SAGE_GPU_MAX_COLOR_ATTACHMENTS];
    VkPipelineColorBlendStateCreateInfo cb;
    int32_t dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn;
    VkGraphicsPipelineCreateInfo gpci;

    if (!desc || !out_pipe || desc->push_constant_size > SAGE_GPU_MAX_PUSH_CONSTANT_BYTES ||
        desc->vertex_attribute_count > SAGE_GPU_MAX_VERTEX_ATTRIBUTES) {
        return SAGE_ERR_ARGUMENT;
    }
    vs = vk_get_shader(vk, desc->vertex_shader);
    fs = vk_get_shader(vk, desc->fragment_shader);
    rp = vk_get_pass(vk, desc->render_pass);
    if (!vs || !fs || !rp) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < vk->max_pipelines; ++i) {
        if (!vk->pipelines[i].occupied) { slot = i; break; }
    }
    if (slot == vk->max_pipelines) return SAGE_ERR_LIMIT;

    memset(bindings, 0, sizeof(bindings));
    for (i = 0u; i < desc->uniform_buffer_count && bcount < SAGE_GPU_MAX_BINDINGS; ++i) {
        bindings[bcount].binding = bcount;
        bindings[bcount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        bindings[bcount].descriptorCount = 1u;
        bindings[bcount].stageFlags = VK_SHADER_STAGE_ALL;
        bcount++;
    }
    for (i = 0u; i < desc->sampled_texture_count && bcount < SAGE_GPU_MAX_BINDINGS; ++i) {
        bindings[bcount].binding = bcount;
        bindings[bcount].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[bcount].descriptorCount = 1u;
        bindings[bcount].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        bcount++;
    }
    for (i = 0u; i < desc->storage_buffer_count && bcount < SAGE_GPU_MAX_BINDINGS; ++i) {
        bindings[bcount].binding = bcount;
        bindings[bcount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[bcount].descriptorCount = 1u;
        bindings[bcount].stageFlags = VK_SHADER_STAGE_ALL;
        bcount++;
    }

    if (bcount > 0u) {
        VkDescriptorSetLayoutCreateInfo dslci;
        memset(&dslci, 0, sizeof(dslci));
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = bcount;
        dslci.pBindings = bindings;
        if (vk->fpCreateDescriptorSetLayout(vk->device, &dslci, NULL, &set_layout) != VK_SUCCESS) {
            return SAGE_ERR_RENDER;
        }
    }

    memset(&plci, 0, sizeof(plci));
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (set_layout != VK_NULL_HANDLE) {
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &set_layout;
    }
    if (desc->push_constant_size > 0u) {
        memset(&pcr, 0, sizeof(pcr));
        pcr.stageFlags = VK_SHADER_STAGE_ALL;
        pcr.offset = 0u;
        pcr.size = desc->push_constant_size;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
    }
    if (vk->fpCreatePipelineLayout(vk->device, &plci, NULL, &pipe_layout) != VK_SUCCESS) {
        if (set_layout != VK_NULL_HANDLE) vk->fpDestroyDescriptorSetLayout(vk->device, set_layout, NULL);
        return SAGE_ERR_RENDER;
    }

    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs->module;
    stages[0].pName = vs->entry;
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs->module;
    stages[1].pName = fs->entry;

    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    if (desc->vertex_attribute_count > 0u && desc->vertex_stride_bytes > 0u) {
        vbind.binding = 0u;
        vbind.stride = desc->vertex_stride_bytes;
        vbind.inputRate = 0; /* VERTEX */
        for (i = 0u; i < desc->vertex_attribute_count; ++i) {
            vattrs[i].location = desc->vertex_attributes[i].location;
            vattrs[i].binding = 0u;
            vattrs[i].format = map_attrib_format(desc->vertex_attributes[i].component_count);
            vattrs[i].offset = desc->vertex_attributes[i].offset_bytes;
        }
        vi.vertexBindingDescriptionCount = 1u;
        vi.pVertexBindingDescriptions = &vbind;
        vi.vertexAttributeDescriptionCount = desc->vertex_attribute_count;
        vi.pVertexAttributeDescriptions = vattrs;
    }

    memset(&ia, 0, sizeof(ia));
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = (desc->topology == SAGE_GPU_TOPOLOGY_TRIANGLE_STRIP)
                      ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                      : (desc->topology == SAGE_GPU_TOPOLOGY_LINE_LIST
                             ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                             : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

    memset(&vp, 0, sizeof(vp));
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1u;
    vp.scissorCount = 1u;

    memset(&rs, 0, sizeof(rs));
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = (desc->cull_mode == SAGE_GPU_CULL_BACK)
                      ? VK_CULL_MODE_BACK_BIT
                      : (desc->cull_mode == SAGE_GPU_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE);
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;

    memset(&ms, 0, sizeof(ms));
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    memset(&ds, 0, sizeof(ds));
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = desc->depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = desc->depth_write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = map_compare_op(desc->depth_compare);

    memset(cb_atts, 0, sizeof(cb_atts));
    for (i = 0u; i < rp->color_count; ++i) {
        cb_atts[i].blendEnable = desc->blend_enable ? VK_TRUE : VK_FALSE;
        if (desc->blend_enable == 2) {
            /* Additive HDR blend (e.g., M17 SSSS specular recombine) */
            cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cb_atts[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            cb_atts[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        } else {
            cb_atts[i].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            cb_atts[i].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cb_atts[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cb_atts[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
        cb_atts[i].colorBlendOp = VK_BLEND_OP_ADD;
        cb_atts[i].alphaBlendOp = VK_BLEND_OP_ADD;
        cb_atts[i].colorWriteMask = desc->color_write_disable ? 0u : VK_COLOR_COMPONENT_RGBA;
    }
    memset(&cb, 0, sizeof(cb));
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = rp->color_count;
    cb.pAttachments = rp->color_count ? cb_atts : NULL;

    memset(&dyn, 0, sizeof(dyn));
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2u;
    dyn.pDynamicStates = dyn_states;

    memset(&gpci, 0, sizeof(gpci));
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2u;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = pipe_layout;
    gpci.renderPass = rp->render_pass;
    gpci.subpass = desc->subpass_index;
    gpci.basePipelineIndex = -1;

    if (vk->fpCreateGraphicsPipelines(vk->device, vk->pipeline_cache, 1u, &gpci, NULL, &pipeline) != VK_SUCCESS) {
        vk->fpDestroyPipelineLayout(vk->device, pipe_layout, NULL);
        if (set_layout != VK_NULL_HANDLE) vk->fpDestroyDescriptorSetLayout(vk->device, set_layout, NULL);
        return SAGE_ERR_RENDER;
    }

    vk->pipelines[slot].occupied = 1;
    vk->pipelines[slot].gen++;
    if (vk->pipelines[slot].gen == 0u) vk->pipelines[slot].gen = 1u;
    vk->pipelines[slot].pipeline = pipeline;
    vk->pipelines[slot].layout = pipe_layout;
    vk->pipelines[slot].set_layout = set_layout;
    vk->pipelines[slot].is_compute = 0;
    vk->pipelines[slot].push_constant_size = desc->push_constant_size;
    vk->pipelines[slot].binding_count = bcount;
    for (i = 0u; i < bcount; ++i) {
        vk->pipelines[slot].binding_types[i] = bindings[i].descriptorType;
    }
    *out_pipe = vk_make_handle(slot, vk->pipelines[slot].gen);
    return SAGE_OK;
}

static SageResult vk_compute_pipeline_create_sampled(void* impl,
                                             const SageGpuComputePipelineDesc* desc, uint32_t sampled,
                                             SageGpuPipeline* out_pipe) {
    VkBackend* vk = (VkBackend*)impl;
    VkShaderSlot* cs;
    uint32_t slot = vk->max_pipelines;
    uint32_t i;
    VkDescriptorSetLayoutBinding bindings[SAGE_GPU_MAX_BINDINGS];
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPushConstantRange pcr;
    VkPipelineLayoutCreateInfo plci;
    VkComputePipelineCreateInfo cpci;

    uint32_t total_bindings = desc?desc->storage_buffer_count + sampled + (desc->accel_struct_count ? 1u : 0u):0;
    if (!desc || !out_pipe || desc->push_constant_size > SAGE_GPU_MAX_PUSH_CONSTANT_BYTES ||
        total_bindings > SAGE_GPU_MAX_BINDINGS ||
        (desc->accel_struct_count > 0u && !vk->has_ray_query)) {
        return SAGE_ERR_ARGUMENT;
    }
    cs = vk_get_shader(vk, desc->compute_shader);
    if (!cs) return SAGE_ERR_ARGUMENT;

    for (i = 0u; i < vk->max_pipelines; ++i) {
        if (!vk->pipelines[i].occupied) { slot = i; break; }
    }
    if (slot == vk->max_pipelines) return SAGE_ERR_LIMIT;

    memset(bindings, 0, sizeof(bindings));
    {
        uint32_t bi = 0u;
        if (desc->accel_struct_count > 0u) {
            bindings[bi].binding = bi;
            bindings[bi].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            bindings[bi].descriptorCount = 1u;
            bindings[bi].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            bi++;
        }
        for(i=0;i<sampled;++i) {
            bindings[bi].binding=bi; bindings[bi].descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[bi].descriptorCount=1; bindings[bi].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT; ++bi;
        }
        for (i = 0u; i < desc->storage_buffer_count; ++i) {
            bindings[bi].binding = bi;
            bindings[bi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[bi].descriptorCount = 1u;
            bindings[bi].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            bi++;
        }
    }
    if (total_bindings > 0u) {
        VkDescriptorSetLayoutCreateInfo dslci;
        memset(&dslci, 0, sizeof(dslci));
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = total_bindings;
        dslci.pBindings = bindings;
        if (vk->fpCreateDescriptorSetLayout(vk->device, &dslci, NULL, &set_layout) != VK_SUCCESS) {
            return SAGE_ERR_RENDER;
        }
    }

    memset(&plci, 0, sizeof(plci));
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (set_layout != VK_NULL_HANDLE) {
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &set_layout;
    }
    if (desc->push_constant_size > 0u) {
        memset(&pcr, 0, sizeof(pcr));
        pcr.stageFlags = VK_SHADER_STAGE_ALL;
        pcr.offset = 0u;
        pcr.size = desc->push_constant_size;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
    }
    if (vk->fpCreatePipelineLayout(vk->device, &plci, NULL, &pipe_layout) != VK_SUCCESS) {
        if (set_layout != VK_NULL_HANDLE) vk->fpDestroyDescriptorSetLayout(vk->device, set_layout, NULL);
        return SAGE_ERR_RENDER;
    }

    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = cs->module;
    cpci.stage.pName = cs->entry;
    cpci.layout = pipe_layout;
    cpci.basePipelineIndex = -1;

    if (vk->fpCreateComputePipelines(vk->device, vk->pipeline_cache, 1u, &cpci, NULL, &pipeline) != VK_SUCCESS) {
        vk->fpDestroyPipelineLayout(vk->device, pipe_layout, NULL);
        if (set_layout != VK_NULL_HANDLE) vk->fpDestroyDescriptorSetLayout(vk->device, set_layout, NULL);
        return SAGE_ERR_RENDER;
    }

    vk->pipelines[slot].occupied = 1;
    vk->pipelines[slot].gen++;
    if (vk->pipelines[slot].gen == 0u) vk->pipelines[slot].gen = 1u;
    vk->pipelines[slot].pipeline = pipeline;
    vk->pipelines[slot].layout = pipe_layout;
    vk->pipelines[slot].set_layout = set_layout;
    vk->pipelines[slot].is_compute = 1;
    vk->pipelines[slot].push_constant_size = desc->push_constant_size;
    vk->pipelines[slot].binding_count = total_bindings;
    for (i = 0u; i < total_bindings; ++i) {
        vk->pipelines[slot].binding_types[i] = bindings[i].descriptorType;
    }
    *out_pipe = vk_make_handle(slot, vk->pipelines[slot].gen);
    return SAGE_OK;
}

static SageResult vk_compute_pipeline_create(void *impl,const SageGpuComputePipelineDesc *desc,SageGpuPipeline *out) {
    return vk_compute_pipeline_create_sampled(impl,desc,0,out);
}
static void vk_pipeline_destroy(void* impl, SageGpuPipeline handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkPipeSlot* p = vk_get_pipe(vk, handle);
    if (!p) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk->fpDestroyPipeline(vk->device, p->pipeline, NULL);
    vk->fpDestroyPipelineLayout(vk->device, p->layout, NULL);
    if (p->set_layout != VK_NULL_HANDLE) {
        vk->fpDestroyDescriptorSetLayout(vk->device, p->set_layout, NULL);
    }
    p->occupied = 0;
    p->pipeline = VK_NULL_HANDLE;
    p->layout = VK_NULL_HANDLE;
    p->set_layout = VK_NULL_HANDLE;
}

static VkFramebuffer vk_get_or_create_fb(VkBackend* vk,
                                         VkRenderPass rp,
                                         const VkImageView* views,
                                         uint32_t count,
                                         int32_t w,
                                         int32_t h) {
    uint32_t i;
    uint32_t free_idx = VK_MAX_FB_CACHE;
    VkFramebufferCreateInfo fbci;
    VkFramebuffer fb = VK_NULL_HANDLE;

    for (i = 0u; i < VK_MAX_FB_CACHE; ++i) {
        if (!vk->fb_cache[i].occupied) {
            if (free_idx == VK_MAX_FB_CACHE) free_idx = i;
            continue;
        }
        if (vk->fb_cache[i].render_pass == rp &&
            vk->fb_cache[i].attachment_count == count &&
            vk->fb_cache[i].width == w &&
            vk->fb_cache[i].height == h &&
            memcmp(vk->fb_cache[i].views, views, count * sizeof(VkImageView)) == 0) {
            return vk->fb_cache[i].framebuffer;
        }
    }

    if (free_idx == VK_MAX_FB_CACHE) {
        vk_clear_fb_cache(vk);
        free_idx = 0u;
    }

    memset(&fbci, 0, sizeof(fbci));
    fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbci.renderPass = rp;
    fbci.attachmentCount = count;
    fbci.pAttachments = views;
    fbci.width = (uint32_t)w;
    fbci.height = (uint32_t)h;
    fbci.layers = 1u;
    if (vk->fpCreateFramebuffer(vk->device, &fbci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;

    vk->fb_cache[free_idx].occupied = 1;
    vk->fb_cache[free_idx].render_pass = rp;
    vk->fb_cache[free_idx].attachment_count = count;
    memcpy(vk->fb_cache[free_idx].views, views, count * sizeof(VkImageView));
    vk->fb_cache[free_idx].width = w;
    vk->fb_cache[free_idx].height = h;
    vk->fb_cache[free_idx].framebuffer = fb;
    return fb;
}

static SageResult vk_flush_descriptors(VkBackend* vk) {
    VkPipeSlot* p = vk->bound_pipe;
    VkDescriptorSetAllocateInfo dsai;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkWriteDescriptorSet writes[SAGE_GPU_MAX_BINDINGS];
    VkDescriptorBufferInfo binfo[SAGE_GPU_MAX_BINDINGS];
    VkDescriptorImageInfo iinfo[SAGE_GPU_MAX_BINDINGS];
    VkWriteDescriptorSetAccelerationStructureKHR asinfo[SAGE_GPU_MAX_BINDINGS];
    uint32_t wcount = 0u;
    uint32_t i;

    if (!p || p->set_layout == VK_NULL_HANDLE || !vk->descriptors_dirty) return SAGE_OK;

    memset(&dsai, 0, sizeof(dsai));
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = vk->desc_pool;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &p->set_layout;
    if (vk->fpAllocateDescriptorSets(vk->device, &dsai, &dset) != VK_SUCCESS) return SAGE_ERR_RENDER;

    memset(writes, 0, sizeof(writes));
    memset(asinfo, 0, sizeof(asinfo));
    for (i = 0u; i < p->binding_count; ++i) {
        int32_t dtype = p->binding_types[i];
        writes[wcount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[wcount].dstSet = dset;
        writes[wcount].dstBinding = i;
        writes[wcount].descriptorCount = 1u;
        writes[wcount].descriptorType = dtype;
        if (dtype == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && vk->bound_ubos[i]) {
            binfo[wcount].buffer = vk->bound_ubos[i]->buffer;
            binfo[wcount].offset = 0u;
            binfo[wcount].range = VK_WHOLE_SIZE;
            writes[wcount].pBufferInfo = &binfo[wcount];
            wcount++;
        } else if (dtype == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && vk->bound_ssbos[i]) {
            binfo[wcount].buffer = vk->bound_ssbos[i]->buffer;
            binfo[wcount].offset = 0u;
            binfo[wcount].range = VK_WHOLE_SIZE;
            writes[wcount].pBufferInfo = &binfo[wcount];
            wcount++;
        } else if (dtype == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
                   vk->bound_tex[i] && vk->bound_samp[i]) {
            iinfo[wcount].sampler = vk->bound_samp[i]->sampler;
            iinfo[wcount].imageView = vk->bound_tex[i]->view;
            iinfo[wcount].imageLayout = vk->bound_tex[i]->is_depth
                                            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            writes[wcount].pImageInfo = &iinfo[wcount];
            wcount++;
        } else if (dtype == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR && vk->bound_accel[i]) {
            asinfo[wcount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
            asinfo[wcount].accelerationStructureCount = 1u;
            asinfo[wcount].pAccelerationStructures = &vk->bound_accel[i]->tlas;
            writes[wcount].pNext = &asinfo[wcount];
            wcount++;
        }
    }
    if (wcount > 0u) {
        vk->fpUpdateDescriptorSets(vk->device, wcount, writes, 0u, NULL);
    }
    vk->fpCmdBindDescriptorSets(vk->cmd,
                                p->is_compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
                                p->layout, 0u, 1u, &dset, 0u, NULL);
    vk->descriptors_dirty = 0;
    return SAGE_OK;
}

/* Reads the completed frame's timestamps (call only after its fence signalled). */
static void vk_collect_timestamps(VkBackend* vk) {
    uint64_t ts[2] = { 0u, 0u };
    if (!vk->ts_pending || vk->ts_pool == VK_NULL_HANDLE) return;
    vk->ts_pending = 0;
    if (vk->fpGetQueryPoolResults(vk->device, vk->ts_pool, 0u, 2u, sizeof(ts), ts, sizeof(uint64_t),
                                  SAGE_VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
        return;
    }
    {
        uint64_t d = (ts[1] - ts[0]) & vk->ts_mask;
        double ms = (double)d * vk->ts_period_ns / 1000000.0;
        if (ms >= 0.0 && ms < 10000.0 && ts[1] != 0u) {
            vk->ts_gpu_ms = ms;
            vk->ts_valid = 1;
            ++vk->trace_timestamp_serial;
        }
    }
}

static SageResult vk_frame_begin(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    VkCommandBufferBeginInfo bi;
    if (vk->in_frame) return SAGE_ERR_BUSY;
    if (vk->ext_device_lost || vk->ext_device_error) return SAGE_ERR_RENDER;

    { VkResult wr=vk->fpWaitForFences(vk->device,1u,&vk->fence,VK_TRUE,~0ull);
      if(wr!=VK_SUCCESS) { if(wr==-4)vk->ext_device_lost=1; return SAGE_ERR_RENDER; } }
    vk_collect_timestamps(vk);
    if (vk->ts_valid) vk->last_gpu_time_ms = vk->ts_gpu_ms;
    vk->fpResetDescriptorPool(vk->device, vk->desc_pool, 0u);

    vk->frame_has_swapchain = 0;
    if (vk->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN && vk->swapchain != VK_NULL_HANDLE) {
        VkResult acq;
        if (vk->swapchain_needs_recreate) {
            int32_t w = vk->swapchain_w;
            int32_t h = vk->swapchain_h;
            if (vk->host.get_drawable_size) vk->host.get_drawable_size(vk->host.user_data, &w, &h);
            if (vk_swapchain_resize(vk, w, h, vk->vsync) != SAGE_OK) return SAGE_ERR_RENDER;
        }
        acq = vk->fpAcquireNextImageKHR(vk->device, vk->swapchain, ~0ull,
                                        vk->img_avail_sem, VK_NULL_HANDLE, &vk->acquired_image);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            int32_t w = vk->swapchain_w;
            int32_t h = vk->swapchain_h;
            if (vk->host.get_drawable_size) vk->host.get_drawable_size(vk->host.user_data, &w, &h);
            if (vk_swapchain_resize(vk, w, h, vk->vsync) != SAGE_OK) return SAGE_ERR_RENDER;
            acq = vk->fpAcquireNextImageKHR(vk->device, vk->swapchain, ~0ull,
                                            vk->img_avail_sem, VK_NULL_HANDLE, &vk->acquired_image);
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) return SAGE_ERR_RENDER;
        vk->frame_has_swapchain = 1;
    }

    vk->fpResetCommandBuffer(vk->cmd, 0u);
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk->fpBeginCommandBuffer(vk->cmd, &bi) != VK_SUCCESS) return SAGE_ERR_RENDER;
    if (vk->ts_pool != VK_NULL_HANDLE) {
        vk->fpCmdResetQueryPool(vk->cmd, vk->ts_pool, 0u, 2u);
        vk->fpCmdWriteTimestamp(vk->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk->ts_pool, 0u);
    }

    vk->in_frame = 1;
    vk->in_render_pass = 0;
    vk->active_render_pass = VK_NULL_HANDLE;
    vk->active_pass_w = 0;
    vk->active_pass_h = 0;
    {
        uint32_t si_idx;
        for (si_idx = 0u; si_idx < VK_MAX_EXTRA_SWAPCHAINS; ++si_idx) {
            vk->extra_swapchains[si_idx].acquired_this_frame = 0;
        }
    }
    vk->bound_pipe = NULL;
    vk->descriptors_dirty = 0;
    memset(vk->bound_ubos, 0, sizeof(vk->bound_ubos));
    memset(vk->bound_ssbos, 0, sizeof(vk->bound_ssbos));
    memset(vk->bound_tex, 0, sizeof(vk->bound_tex));
    memset(vk->bound_samp, 0, sizeof(vk->bound_samp));
    return SAGE_OK;
}

static SageResult vk_swapchain_resize_handle(void* impl,
                                             SageGpuSwapchain sc_handle,
                                             int32_t width,
                                             int32_t height,
                                             int32_t vsync);

static SageResult vk_cmd_begin_render_pass(void* impl, const SageGpuRenderPassBegin* info) {
    VkBackend* vk = (VkBackend*)impl;
    VkPassSlot* rp;
    VkImageView views[SAGE_GPU_MAX_COLOR_ATTACHMENTS + 1u];
    VkClearValue clears[SAGE_GPU_MAX_COLOR_ATTACHMENTS + 1u];
    uint32_t vcount = 0u;
    int32_t w;
    int32_t h;
    int32_t fb_w = 0;
    int32_t fb_h = 0;
    int swapchain_fb = info ? (info->use_swapchain != 0) : 0;
    VkFramebuffer fb;
    VkRenderPassBeginInfo rpbi;
    uint32_t i;

    if (!vk->in_frame || vk->in_render_pass || !info) return SAGE_ERR_ARGUMENT;
    rp = vk_get_pass(vk, info->render_pass);
    if (!rp) return SAGE_ERR_ARGUMENT;

    memset(clears, 0, sizeof(clears));
    if (info->use_swapchain) {
        if (info->swapchain != SAGE_GPU_INVALID_HANDLE) {
            VkExtraSwapchainSlot* esc = vk_get_extra_swapchain(vk, info->swapchain);
            if (!esc) return SAGE_ERR_ARGUMENT;
            if (esc->swapchain != VK_NULL_HANDLE) {
                if (!esc->acquired_this_frame) {
                    VkResult acq;
                    if (esc->needs_recreate) {
                        int32_t rw = esc->w;
                        int32_t rh = esc->h;
                        if (esc->host.get_drawable_size)
                            esc->host.get_drawable_size(esc->host.user_data, &rw, &rh);
                        if (vk_swapchain_resize_handle(vk, info->swapchain, rw, rh, esc->vsync) != SAGE_OK)
                            return SAGE_ERR_RENDER;
                    }
                    acq = vk->fpAcquireNextImageKHR(vk->device, esc->swapchain, ~0ull,
                                                    esc->img_avail_sem, VK_NULL_HANDLE,
                                                    &esc->acquired_image);
                    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) return SAGE_ERR_RENDER;
                    esc->acquired_this_frame = 1;
                }
                views[vcount] = esc->views[esc->acquired_image];
                memcpy(clears[vcount].color.float32, info->color_clears[0].color, 16u);
                vcount++;
                w = esc->w;
                h = esc->h;
            } else {
                return SAGE_ERR_RENDER;
            }
        } else {
            if (!vk->frame_has_swapchain || vk->acquired_image >= vk->swapchain_image_count)
                return SAGE_ERR_RENDER;
            views[vcount] = vk->swapchain_views[vk->acquired_image];
            memcpy(clears[vcount].color.float32, info->color_clears[0].color, 16u);
            vcount++;
            w = vk->swapchain_w;
            h = vk->swapchain_h;
        }
    } else {
        if (info->color_texture_count > SAGE_GPU_MAX_COLOR_ATTACHMENTS ||
            (info->color_texture_count == 0u && (!rp->has_depth || info->depth_texture == SAGE_GPU_INVALID_HANDLE))) {
            return SAGE_ERR_ARGUMENT;
        }
        w = info->width;
        h = info->height;
        for (i = 0u; i < info->color_texture_count; ++i) {
            VkTexSlot* t = vk_get_tex(vk, info->color_textures[i]);
            if (!t) return SAGE_ERR_ARGUMENT;
            views[vcount] = t->view;
            memcpy(clears[vcount].color.float32, info->color_clears[i].color, 16u);
            if (w <= 0) w = (int32_t)t->width;
            if (h <= 0) h = (int32_t)t->height;
            if (fb_w <= 0 || (int32_t)t->width < fb_w) fb_w = (int32_t)t->width;
            if (fb_h <= 0 || (int32_t)t->height < fb_h) fb_h = (int32_t)t->height;
            if(t->shape_type!=SAGE_GPU_TEXTURE_2D)return SAGE_ERR_UNSUPPORTED;
            if(rp->color_load[i] && t->current_layout!=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
                vk_transition_image_mips(vk,vk->cmd,t->image,VK_IMAGE_ASPECT_COLOR_BIT,0,t->mip_levels,t->current_layout,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            t->current_layout = rp->color_final_layouts[i];
            vcount++;
        }
    }

    if (rp->has_depth && info->depth_texture != SAGE_GPU_INVALID_HANDLE) {
        VkTexSlot* dt = vk_get_tex(vk, info->depth_texture);
        if (!dt) return SAGE_ERR_ARGUMENT;
        views[vcount] = dt->view;
        clears[vcount].depthStencil.depth = info->depth_clear.depth;
        clears[vcount].depthStencil.stencil = info->depth_clear.stencil;
        if (w <= 0) w = (int32_t)dt->width;
        if (h <= 0) h = (int32_t)dt->height;
        if (!swapchain_fb) {
            if (fb_w <= 0 || (int32_t)dt->width < fb_w) fb_w = (int32_t)dt->width;
            if (fb_h <= 0 || (int32_t)dt->height < fb_h) fb_h = (int32_t)dt->height;
        }
        if(rp->depth_load && dt->current_layout!=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
            vk_transition_image_mips(vk,vk->cmd,dt->image,VK_IMAGE_ASPECT_DEPTH_BIT,0,dt->mip_levels,dt->current_layout,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        dt->current_layout = rp->depth_final_layout;
        vcount++;
    }

    /* M21: offscreen framebuffers are created at the attachments' allocated size
     * and keyed on it, so rendering a smaller sub-rectangle (dynamic resolution,
     * reduced shadow tiers) only changes renderArea/viewport/scissor and never
     * creates framebuffers or evicts the cache. */
    if (swapchain_fb || fb_w <= 0 || fb_h <= 0) {
        fb_w = w;
        fb_h = h;
    }
    if (w > fb_w) w = fb_w;
    if (h > fb_h) h = fb_h;
    if (w <= 0 || h <= 0) return SAGE_ERR_ARGUMENT;
    fb = vk_get_or_create_fb(vk, rp->render_pass, views, vcount, fb_w, fb_h);
    if (fb == VK_NULL_HANDLE) return SAGE_ERR_RENDER;

    memset(&rpbi, 0, sizeof(rpbi));
    rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass = rp->render_pass;
    rpbi.framebuffer = fb;
    rpbi.renderArea.extent.width = (uint32_t)w;
    rpbi.renderArea.extent.height = (uint32_t)h;
    rpbi.clearValueCount = vcount;
    rpbi.pClearValues = clears;

    vk->fpCmdBeginRenderPass(vk->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vk->in_render_pass = 1;
    vk->active_render_pass = rp->render_pass;
    vk->active_pass_w = w;
    vk->active_pass_h = h;

    /* Set default full-area viewport & scissor. */
    {
        VkViewport vp_st = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } };
        vk->fpCmdSetViewport(vk->cmd, 0u, 1u, &vp_st);
        vk->fpCmdSetScissor(vk->cmd, 0u, 1u, &sc);
    }
    return SAGE_OK;
}

static SageResult vk_cmd_next_subpass(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    if (!vk->in_render_pass) return SAGE_ERR_ARGUMENT;
    vk->fpCmdNextSubpass(vk->cmd, VK_SUBPASS_CONTENTS_INLINE);
    return SAGE_OK;
}

static SageResult vk_cmd_end_render_pass(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    if (!vk->in_render_pass) return SAGE_ERR_ARGUMENT;
    vk->fpCmdEndRenderPass(vk->cmd);
    vk->in_render_pass = 0;
    vk->active_render_pass = VK_NULL_HANDLE;
    vk->active_pass_w = 0;
    vk->active_pass_h = 0;
    return SAGE_OK;
}

static SageResult vk_cmd_set_viewport(void* impl, float x, float y, float w, float h) {
    VkBackend* vk = (VkBackend*)impl;
    VkViewport vp_st;
    if (!vk->in_frame) return SAGE_ERR_ARGUMENT;
    vp_st.x = x; vp_st.y = y; vp_st.width = w; vp_st.height = h;
    vp_st.minDepth = 0.0f; vp_st.maxDepth = 1.0f;
    vk->fpCmdSetViewport(vk->cmd, 0u, 1u, &vp_st);
    return SAGE_OK;
}

static SageResult vk_cmd_set_scissor(void* impl, int32_t x, int32_t y, int32_t w, int32_t h) {
    VkBackend* vk = (VkBackend*)impl;
    VkRect2D sc;
    if (!vk->in_frame || w < 0 || h < 0) return SAGE_ERR_ARGUMENT;
    sc.offset.x = x; sc.offset.y = y;
    sc.extent.width = (uint32_t)w; sc.extent.height = (uint32_t)h;
    vk->fpCmdSetScissor(vk->cmd, 0u, 1u, &sc);
    return SAGE_OK;
}

static SageResult vk_cmd_bind_pipeline(void* impl, SageGpuPipeline handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkPipeSlot* p = vk_get_pipe(vk, handle);
    if (!vk->in_frame || !p) return SAGE_ERR_ARGUMENT;
    vk->fpCmdBindPipeline(vk->cmd,
                          p->is_compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
                          p->pipeline);
    vk->bound_pipe = p;
    vk->descriptors_dirty = (p->set_layout != VK_NULL_HANDLE);
    return SAGE_OK;
}

static SageResult vk_cmd_push_constants(void* impl, const void* data, uint32_t size) {
    VkBackend* vk = (VkBackend*)impl;
    if (!vk->in_frame || !vk->bound_pipe || !data || size == 0u ||
        size > vk->bound_pipe->push_constant_size) return SAGE_ERR_ARGUMENT;
    vk->fpCmdPushConstants(vk->cmd, vk->bound_pipe->layout, VK_SHADER_STAGE_ALL, 0u, size, data);
    return SAGE_OK;
}

static SageResult vk_cmd_bind_vertex_buffer(void* impl, SageGpuBuffer handle, uint64_t offset) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    VkDeviceSize off = offset;
    if (!vk->in_frame || !b) return SAGE_ERR_ARGUMENT;
    vk->fpCmdBindVertexBuffers(vk->cmd, 0u, 1u, &b->buffer, &off);
    return SAGE_OK;
}

static SageResult vk_cmd_bind_index_buffer(void* impl, SageGpuBuffer handle, uint64_t offset, SageGpuIndexType type) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!vk->in_frame || !b) return SAGE_ERR_ARGUMENT;
    vk->fpCmdBindIndexBuffer(vk->cmd, b->buffer, offset,
                             type == SAGE_GPU_INDEX_UINT16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    return SAGE_OK;
}

static SageResult vk_cmd_bind_storage_buffer(void* impl, uint32_t binding, SageGpuBuffer handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!vk->in_frame || !b || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    vk->bound_ssbos[binding] = b;
    vk->descriptors_dirty = 1;
    return SAGE_OK;
}

static SageResult vk_cmd_bind_uniform_buffer(void* impl, uint32_t binding, SageGpuBuffer handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* b = vk_get_buf(vk, handle);
    if (!vk->in_frame || !b || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    if (vk->bound_ubos[binding] != b) {
        vk->bound_ubos[binding] = b;
        vk->descriptors_dirty = 1;
    }
    return SAGE_OK;
}

static SageResult vk_cmd_bind_texture(void* impl, uint32_t binding, SageGpuTexture tex, SageGpuSampler samp) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, tex);
    VkSamplerSlot* s = vk_get_sampler(vk, samp);
    if (!vk->in_frame || !t || !s || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    if (vk->bound_tex[binding] != t || vk->bound_samp[binding] != s) {
        vk->bound_tex[binding] = t;
        vk->bound_samp[binding] = s;
        vk->descriptors_dirty = 1;
    }
    return SAGE_OK;
}

static SageResult vk_cmd_draw(void* impl, uint32_t vcount, uint32_t icount, uint32_t first_v, uint32_t first_i) {
    VkBackend* vk = (VkBackend*)impl;
    SageResult res;
    if (!vk->in_render_pass || !vk->bound_pipe || vk->bound_pipe->is_compute) return SAGE_ERR_ARGUMENT;
    res = vk_flush_descriptors(vk);
    if (res != SAGE_OK) return res;
    vk->fpCmdDraw(vk->cmd, vcount, icount, first_v, first_i);
    return SAGE_OK;
}

static SageResult vk_cmd_draw_indexed(void* impl, uint32_t idx_count, uint32_t inst_count, uint32_t first_idx, int32_t v_off, uint32_t first_inst) {
    VkBackend* vk = (VkBackend*)impl;
    SageResult res;
    if (!vk->in_render_pass || !vk->bound_pipe || vk->bound_pipe->is_compute) return SAGE_ERR_ARGUMENT;
    res = vk_flush_descriptors(vk);
    if (res != SAGE_OK) return res;
    vk->fpCmdDrawIndexed(vk->cmd, idx_count, inst_count, first_idx, v_off, first_inst);
    return SAGE_OK;
}

static SageResult vk_cmd_dispatch(void* impl, uint32_t gx, uint32_t gy, uint32_t gz) {
    VkBackend* vk = (VkBackend*)impl;
    VkMemoryBarrier mb;
    SageResult res;
    if (!vk->in_frame || vk->in_render_pass || !vk->bound_pipe || !vk->bound_pipe->is_compute)
        return SAGE_ERR_ARGUMENT;
    res = vk_flush_descriptors(vk);
    if (res != SAGE_OK) return res;
    vk->fpCmdDispatch(vk->cmd, gx, gy, gz);
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vk->fpCmdPipelineBarrier(vk->cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0u, 1u, &mb, 0u, NULL, 0u, NULL);
    return SAGE_OK;
}

static SageResult vk_cmd_memory_barrier(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    VkMemoryBarrier mb;
    if (!vk->in_frame || vk->in_render_pass) return SAGE_ERR_ARGUMENT;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
    vk->fpCmdPipelineBarrier(vk->cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                             0u, 1u, &mb, 0u, NULL, 0u, NULL);
    return SAGE_OK;
}

static SageResult vk_frame_end(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    VkSubmitInfo si;
    VkFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    uint64_t t0;
    uint64_t t1;

    if (!vk->in_frame) return SAGE_ERR_ARGUMENT;
    if (vk->in_render_pass) {
        vk->fpCmdEndRenderPass(vk->cmd);
        vk->in_render_pass = 0;
        vk->active_render_pass = VK_NULL_HANDLE;
    }
    if (vk->ts_pool != VK_NULL_HANDLE) {
        vk->fpCmdWriteTimestamp(vk->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk->ts_pool, 1u);
    }
    if (vk->fpEndCommandBuffer(vk->cmd) != VK_SUCCESS) {
        vk->in_frame = 0;
        return SAGE_ERR_RENDER;
    }
    if (vk->ts_pool != VK_NULL_HANDLE) vk->ts_pending = 1;

    t0 = vk_now_ns();
    {
        VkSemaphore wait_sems[1u + VK_MAX_EXTRA_SWAPCHAINS];
        VkFlags wait_stages[1u + VK_MAX_EXTRA_SWAPCHAINS];
        VkSemaphore sig_sems[1u + VK_MAX_EXTRA_SWAPCHAINS];
        uint32_t wait_count = 0u;
        uint32_t sig_count = 0u;
        uint32_t ei;
        int any_present = 0;

        if (vk->frame_has_swapchain) {
            wait_sems[wait_count] = vk->img_avail_sem;
            wait_stages[wait_count] = wait_stage;
            wait_count++;
            sig_sems[sig_count++] = vk->render_done_sem;
            any_present = 1;
        }
        for (ei = 0u; ei < VK_MAX_EXTRA_SWAPCHAINS; ++ei) {
            if (vk->extra_swapchains[ei].occupied && vk->extra_swapchains[ei].acquired_this_frame) {
                wait_sems[wait_count] = vk->extra_swapchains[ei].img_avail_sem;
                wait_stages[wait_count] = wait_stage;
                wait_count++;
                sig_sems[sig_count++] = vk->extra_swapchains[ei].render_done_sem;
                any_present = 1;
            }
        }

        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &vk->cmd;
        if (wait_count > 0u) {
            si.waitSemaphoreCount = wait_count;
            si.pWaitSemaphores = wait_sems;
            si.pWaitDstStageMask = wait_stages;
            si.signalSemaphoreCount = sig_count;
            si.pSignalSemaphores = sig_sems;
        }
        VkResult reset_result=vk->fpResetFences(vk->device,1u,&vk->fence);
        if(reset_result!=VK_SUCCESS) { vk->ext_device_error=1;if(reset_result==-4)vk->ext_device_lost=1;vk->in_frame=0;return SAGE_ERR_RENDER; }
        VkResult submit_result=vk->fpQueueSubmit(vk->queue,1u,&si,vk->fence);
        if (submit_result != VK_SUCCESS) {
            vk->ext_device_error=1;if(submit_result==-4)vk->ext_device_lost=1;
            vk->in_frame = 0;
            return SAGE_ERR_RENDER;
        }

        vk->ts_frame_presented = (any_present && vk->fpQueuePresentKHR) ? 1 : 0;
        if (any_present && vk->fpQueuePresentKHR) {
            if (vk->frame_has_swapchain) {
                VkPresentInfoKHR pi;
                VkResult pres;
                memset(&pi, 0, sizeof(pi));
                pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                pi.waitSemaphoreCount = 1u;
                pi.pWaitSemaphores = &vk->render_done_sem;
                pi.swapchainCount = 1u;
                pi.pSwapchains = &vk->swapchain;
                pi.pImageIndices = &vk->acquired_image;
                pres = vk->fpQueuePresentKHR(vk->queue, &pi);
                if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
                    vk->swapchain_needs_recreate = 1;
                }
            }
            for (ei = 0u; ei < VK_MAX_EXTRA_SWAPCHAINS; ++ei) {
                VkExtraSwapchainSlot* esc = &vk->extra_swapchains[ei];
                if (esc->occupied && esc->acquired_this_frame) {
                    VkPresentInfoKHR pi;
                    VkResult pres;
                    memset(&pi, 0, sizeof(pi));
                    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                    pi.waitSemaphoreCount = 1u;
                    pi.pWaitSemaphores = &esc->render_done_sem;
                    pi.swapchainCount = 1u;
                    pi.pSwapchains = &esc->swapchain;
                    pi.pImageIndices = &esc->acquired_image;
                    pres = vk->fpQueuePresentKHR(vk->queue, &pi);
                    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
                        esc->needs_recreate = 1;
                    }
                    esc->acquired_this_frame = 0;
                }
            }
        } else {
            /* Offscreen readback lane waits synchronously so caller can read pixels right after frame_end. */
            VkResult waited=vk->fpWaitForFences(vk->device,1u,&vk->fence,VK_TRUE,~0ull);
            if(waited!=VK_SUCCESS) { if(waited==-4)vk->ext_device_lost=1;vk->in_frame=0;return SAGE_ERR_RENDER; }
        }
    }
    t1 = vk_now_ns();
    if (t1 >= t0) vk->last_gpu_time_ms = (double)(t1 - t0) / 1000000.0;
    if (!vk->ts_frame_presented) {
        /* Offscreen frames were waited on above: their timestamps are ready now. */
        vk_collect_timestamps(vk);
    }
    /* Swapchain frames report the last completed frame's GPU timestamps
     * (collected at the next frame_begin); the submit-time fallback stays
     * only when the device has no timestamp support. */
    if (vk->ts_valid) vk->last_gpu_time_ms = vk->ts_gpu_ms;

    vk->in_frame = 0;
    return SAGE_OK;
}

static void vk_destroy(void* impl) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t i;
    if (!vk) return;

    if (vk->device) {
        if (vk->fpDeviceWaitIdle) vk->fpDeviceWaitIdle(vk->device);
        for (i = 0u; i < VK_MAX_EXTRA_SWAPCHAINS; ++i) {
            if (vk->extra_swapchains[i].occupied) {
                VkExtraSwapchainSlot* esc = &vk->extra_swapchains[i];
                uint32_t vi;
                for (vi = 0u; vi < esc->image_count; ++vi) {
                    if (esc->views[vi] != VK_NULL_HANDLE)
                        vk->fpDestroyImageView(vk->device, esc->views[vi], NULL);
                }
                if (esc->swapchain != VK_NULL_HANDLE && vk->fpDestroySwapchainKHR)
                    vk->fpDestroySwapchainKHR(vk->device, esc->swapchain, NULL);
                if (esc->img_avail_sem != VK_NULL_HANDLE)
                    vk->fpDestroySemaphore(vk->device, esc->img_avail_sem, NULL);
                if (esc->render_done_sem != VK_NULL_HANDLE)
                    vk->fpDestroySemaphore(vk->device, esc->render_done_sem, NULL);
                if (esc->surface != VK_NULL_HANDLE && esc->host.destroy_vk_surface)
                    esc->host.destroy_vk_surface(esc->host.user_data, vk->instance, esc->surface);
                memset(esc, 0, sizeof(*esc));
            }
        }
        vk_destroy_swapchain_objects(vk);

        if (vk->pipelines) {
            for (i = 0u; i < vk->max_pipelines; ++i) {
                if (vk->pipelines[i].occupied)
                    vk_pipeline_destroy(vk, vk_make_handle(i, vk->pipelines[i].gen));
            }
        }
        for (i = 0u; i < VK_MAX_RENDER_PASSES; ++i) {
            if (vk->passes[i].occupied)
                vk_render_pass_destroy(vk, vk_make_handle(i, vk->passes[i].gen));
        }
        if (vk->shaders) {
            for (i = 0u; i < vk->max_shaders; ++i) {
                if (vk->shaders[i].occupied)
                    vk_shader_destroy(vk, vk_make_handle(i, vk->shaders[i].gen));
            }
        }
        for (i = 0u; i < VK_MAX_SAMPLERS; ++i) {
            if (vk->samplers[i].occupied)
                vk_sampler_destroy(vk, vk_make_handle(i, vk->samplers[i].gen));
        }
        if (vk->textures) {
            for (i = 0u; i < vk->max_textures; ++i) {
                if (vk->textures[i].occupied)
                    vk_texture_destroy(vk, vk_make_handle(i, vk->textures[i].gen));
            }
        }
        if (vk->buffers) {
            for (i = 0u; i < vk->max_buffers; ++i) {
                if (vk->buffers[i].occupied)
                    vk_buffer_destroy(vk, vk_make_handle(i, vk->buffers[i].gen));
            }
        }
        for (i = 0u; i < VK_MAX_ACCEL_STRUCTS; ++i) {
            if (vk->accel_structs[i].occupied) {
                VkAccelSlot* a = &vk->accel_structs[i];
                if (a->tlas != VK_NULL_HANDLE && vk->fpDestroyAccelerationStructureKHR)
                    vk->fpDestroyAccelerationStructureKHR(vk->device, a->tlas, NULL);
                if (a->blas != VK_NULL_HANDLE && vk->fpDestroyAccelerationStructureKHR)
                    vk->fpDestroyAccelerationStructureKHR(vk->device, a->blas, NULL);
                if (a->tlas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, a->tlas_buf, NULL);
                if (a->blas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, a->blas_buf, NULL);
                vk_free_memory(vk, a->tlas_mem, a->tlas_alloc);
                vk_free_memory(vk, a->blas_mem, a->blas_alloc);
                memset(a, 0, sizeof(*a));
            }
        }
        if (vk->staging_buf != VK_NULL_HANDLE) {
            if (vk->staging_mapped) vk->fpUnmapMemory(vk->device, vk->staging_mem);
            vk->fpDestroyBuffer(vk->device, vk->staging_buf, NULL);
            vk_free_memory(vk, vk->staging_mem, vk->staging_size);
        }
        if (vk->pipeline_cache != VK_NULL_HANDLE && vk->fpDestroyPipelineCache) {
            vk->fpDestroyPipelineCache(vk->device, vk->pipeline_cache, NULL);
        }
        if (vk->desc_pool != VK_NULL_HANDLE) vk->fpDestroyDescriptorPool(vk->device, vk->desc_pool, NULL);
        if (vk->cmd_pool != VK_NULL_HANDLE) vk->fpDestroyCommandPool(vk->device, vk->cmd_pool, NULL);
        if (vk->ts_pool != VK_NULL_HANDLE && vk->fpDestroyQueryPool) vk->fpDestroyQueryPool(vk->device, vk->ts_pool, NULL);
        if (vk->fence != VK_NULL_HANDLE) vk->fpDestroyFence(vk->device, vk->fence, NULL);
        if (vk->util_fence != VK_NULL_HANDLE) vk->fpDestroyFence(vk->device, vk->util_fence, NULL);
        if (vk->img_avail_sem != VK_NULL_HANDLE) vk->fpDestroySemaphore(vk->device, vk->img_avail_sem, NULL);
        if (vk->render_done_sem != VK_NULL_HANDLE) vk->fpDestroySemaphore(vk->device, vk->render_done_sem, NULL);
        if (vk->fpDestroyDevice) vk->fpDestroyDevice(vk->device, NULL);
    }

    if (vk->surface != VK_NULL_HANDLE && vk->host.destroy_vk_surface) {
        vk->host.destroy_vk_surface(vk->host.user_data, vk->instance, vk->surface);
    }
    if (vk->instance && vk->fpDestroyInstance) {
        vk->fpDestroyInstance(vk->instance, NULL);
    }
#if SAGE_VK_HAVE_DLOPEN
    if (vk->dl_handle) dlclose(vk->dl_handle);
#endif
    free(vk->buffers);
    free(vk->textures);
    free(vk->shaders);
    free(vk->pipelines);
    free(vk);
}

static SageResult vk_pipeline_cache_load(void* impl, const void* data, size_t size) {
    VkBackend* vk = (VkBackend*)impl;
    VkPipelineCacheCreateInfo pcci;
    uint64_t next_cache = VK_NULL_HANDLE;
    if (!vk->fpCreatePipelineCache) return SAGE_OK;
    memset(&pcci, 0, sizeof(pcci));
    pcci.sType = 17; /* VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO */
    pcci.initialDataSize = data ? size : 0u;
    pcci.pInitialData = data;
    if (vk->fpCreatePipelineCache(vk->device, &pcci, NULL, &next_cache) != VK_SUCCESS) {
        return SAGE_ERR_RENDER;
    }
    if (vk->pipeline_cache != VK_NULL_HANDLE && vk->fpDestroyPipelineCache) {
        vk->fpDestroyPipelineCache(vk->device, vk->pipeline_cache, NULL);
    }
    vk->pipeline_cache = next_cache;
    return SAGE_OK;
}

static SageResult vk_pipeline_cache_save(void* impl, void* out_data, size_t cap, size_t* out_size) {
    VkBackend* vk = (VkBackend*)impl;
    size_t sz = 0u;
    if (!out_size) return SAGE_ERR_ARGUMENT;
    *out_size = 0u;
    if (!vk->fpGetPipelineCacheData || vk->pipeline_cache == VK_NULL_HANDLE) return SAGE_OK;
    if (vk->fpGetPipelineCacheData(vk->device, vk->pipeline_cache, &sz, NULL) != VK_SUCCESS) {
        return SAGE_ERR_RENDER;
    }
    *out_size = sz;
    if (!out_data || cap == 0u) return SAGE_OK;
    if (cap < sz) return SAGE_ERR_LIMIT;
    if (vk->fpGetPipelineCacheData(vk->device, vk->pipeline_cache, &sz, out_data) != VK_SUCCESS) {
        return SAGE_ERR_RENDER;
    }
    *out_size = sz;
    return SAGE_OK;
}

static void vk_extra_swapchain_destroy_objs(VkBackend* vk, VkExtraSwapchainSlot* esc) {
    uint32_t i;
    vk_clear_fb_cache(vk);
    for (i = 0u; i < esc->image_count; ++i) {
        if (esc->views[i] != VK_NULL_HANDLE) {
            vk->fpDestroyImageView(vk->device, esc->views[i], NULL);
            esc->views[i] = VK_NULL_HANDLE;
        }
    }
    esc->image_count = 0u;
    if (esc->swapchain != VK_NULL_HANDLE && vk->fpDestroySwapchainKHR) {
        vk->fpDestroySwapchainKHR(vk->device, esc->swapchain, NULL);
        esc->swapchain = VK_NULL_HANDLE;
    }
}

static SageResult vk_extra_swapchain_build_objs(VkBackend* vk,
                                                VkExtraSwapchainSlot* esc,
                                                int32_t req_w,
                                                int32_t req_h,
                                                int32_t vsync) {
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR formats[32];
    uint32_t format_count = 32u;
    int32_t modes[8];
    uint32_t mode_count = 8u;
    VkSurfaceFormatKHR chosen_fmt;
    int32_t chosen_mode = VK_PRESENT_MODE_FIFO_KHR;
    VkExtent2D extent;
    uint32_t img_count;
    VkSwapchainCreateInfoKHR sci;
    uint32_t i;

    if (esc->surface == VK_NULL_HANDLE || !vk->fpCreateSwapchainKHR ||
        !vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR) {
        esc->w = req_w > 0 ? req_w : 1;
        esc->h = req_h > 0 ? req_h : 1;
        esc->vsync = vsync ? 1 : 0;
        return SAGE_OK;
    }
    if (vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->phys, esc->surface, &caps) != VK_SUCCESS)
        return SAGE_ERR_RENDER;

    {
        VkResult r_fmt = vk->fpGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, esc->surface, &format_count, formats);
        if ((r_fmt != VK_SUCCESS && r_fmt != VK_INCOMPLETE) || format_count == 0u)
            return SAGE_ERR_RENDER;
    }
    chosen_fmt = formats[0];
    for (i = 0u; i < format_count; ++i) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosen_fmt = formats[i];
            break;
        }
    }
    if (vk->fpGetPhysicalDeviceSurfacePresentModesKHR) {
        VkResult r_pm = vk->fpGetPhysicalDeviceSurfacePresentModesKHR(vk->phys, esc->surface, &mode_count, modes);
        if ((r_pm == VK_SUCCESS || r_pm == VK_INCOMPLETE) && !vsync) {
            for (i = 0u; i < mode_count; ++i) {
                if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                    chosen_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                    break;
                }
                if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
                    chosen_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                }
            }
        }
    }
    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0u) {
        extent = caps.currentExtent;
    } else {
        uint32_t w = (uint32_t)(req_w > 1 ? req_w : 1);
        uint32_t h = (uint32_t)(req_h > 1 ? req_h : 1);
        if (w < caps.minImageExtent.width) w = caps.minImageExtent.width;
        if (w > caps.maxImageExtent.width) w = caps.maxImageExtent.width;
        if (h < caps.minImageExtent.height) h = caps.minImageExtent.height;
        if (h > caps.maxImageExtent.height) h = caps.maxImageExtent.height;
        extent.width = w;
        extent.height = h;
    }
    if (extent.width == 0u || extent.height == 0u) return SAGE_ERR_RENDER;

    img_count = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0u && img_count > caps.maxImageCount) img_count = caps.maxImageCount;
    if (img_count > VK_MAX_SWAPCHAIN_IMAGES) img_count = VK_MAX_SWAPCHAIN_IMAGES;

    vk_extra_swapchain_destroy_objs(vk, esc);

    memset(&sci, 0, sizeof(sci));
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = esc->surface;
    sci.minImageCount = img_count;
    sci.imageFormat = chosen_fmt.format;
    sci.imageColorSpace = chosen_fmt.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1u;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
        sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = chosen_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = VK_NULL_HANDLE;

    if (vk->fpCreateSwapchainKHR(vk->device, &sci, NULL, &esc->swapchain) != VK_SUCCESS)
        return SAGE_ERR_RENDER;

    img_count = VK_MAX_SWAPCHAIN_IMAGES;
    if (vk->fpGetSwapchainImagesKHR(vk->device, esc->swapchain, &img_count, esc->images) != VK_SUCCESS ||
        img_count == 0u) {
        vk_extra_swapchain_destroy_objs(vk, esc);
        return SAGE_ERR_RENDER;
    }
    esc->image_count = img_count;
    esc->format = chosen_fmt.format;
    esc->w = (int32_t)extent.width;
    esc->h = (int32_t)extent.height;
    esc->vsync = vsync ? 1 : 0;

    for (i = 0u; i < img_count; ++i) {
        VkImageViewCreateInfo ivci;
        memset(&ivci, 0, sizeof(ivci));
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = esc->images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = chosen_fmt.format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1u;
        ivci.subresourceRange.layerCount = 1u;
        if (vk->fpCreateImageView(vk->device, &ivci, NULL, &esc->views[i]) != VK_SUCCESS) {
            vk_extra_swapchain_destroy_objs(vk, esc);
            return SAGE_ERR_RENDER;
        }
    }
    esc->needs_recreate = 0;
    return SAGE_OK;
}

static SageResult vk_swapchain_create(void* impl,
                                      const SageGpuSwapchainDesc* desc,
                                      SageGpuSwapchain* out_sc) {
    VkBackend* vk = (VkBackend*)impl;
    uint32_t slot = VK_MAX_EXTRA_SWAPCHAINS;
    uint32_t i;
    VkExtraSwapchainSlot* esc;
    VkSemaphoreCreateInfo smci;

    if (!desc || !out_sc || desc->width <= 0 || desc->height <= 0) return SAGE_ERR_ARGUMENT;
    for (i = 0u; i < VK_MAX_EXTRA_SWAPCHAINS; ++i) {
        if (!vk->extra_swapchains[i].occupied) { slot = i; break; }
    }
    if (slot == VK_MAX_EXTRA_SWAPCHAINS) return SAGE_ERR_LIMIT;

    esc = &vk->extra_swapchains[slot];
    memset(esc, 0, sizeof(*esc));
    esc->host = desc->host;
    esc->w = desc->width;
    esc->h = desc->height;
    esc->vsync = desc->vsync ? 1 : 0;

    if (esc->host.create_vk_surface) {
        if (!vk->fpCreateSwapchainKHR) return SAGE_ERR_NOT_FOUND;
        if (!vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR) {
            vk->fpGetPhysicalDeviceSurfaceSupportKHR =
                (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
            vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR =
                (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            vk->fpGetPhysicalDeviceSurfaceFormatsKHR =
                (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
            vk->fpGetPhysicalDeviceSurfacePresentModesKHR =
                (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        }
        if (esc->host.create_vk_surface(esc->host.user_data, vk->instance, &esc->surface) != SAGE_OK ||
            esc->surface == VK_NULL_HANDLE) {
            return SAGE_ERR_RENDER;
        }
        memset(&smci, 0, sizeof(smci));
        smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vk->fpCreateSemaphore(vk->device, &smci, NULL, &esc->img_avail_sem) != VK_SUCCESS ||
            vk->fpCreateSemaphore(vk->device, &smci, NULL, &esc->render_done_sem) != VK_SUCCESS) {
            if (esc->img_avail_sem != VK_NULL_HANDLE) vk->fpDestroySemaphore(vk->device, esc->img_avail_sem, NULL);
            if (esc->render_done_sem != VK_NULL_HANDLE) vk->fpDestroySemaphore(vk->device, esc->render_done_sem, NULL);
            if (esc->host.destroy_vk_surface)
                esc->host.destroy_vk_surface(esc->host.user_data, vk->instance, esc->surface);
            memset(esc, 0, sizeof(*esc));
            return SAGE_ERR_RENDER;
        }
        if (vk_extra_swapchain_build_objs(vk, esc, desc->width, desc->height, desc->vsync) != SAGE_OK) {
            vk->fpDestroySemaphore(vk->device, esc->img_avail_sem, NULL);
            vk->fpDestroySemaphore(vk->device, esc->render_done_sem, NULL);
            if (esc->host.destroy_vk_surface)
                esc->host.destroy_vk_surface(esc->host.user_data, vk->instance, esc->surface);
            memset(esc, 0, sizeof(*esc));
            return SAGE_ERR_RENDER;
        }
    }

    esc->occupied = 1;
    esc->gen++;
    if (esc->gen == 0u) esc->gen = 1u;
    *out_sc = vk_make_handle(slot, esc->gen);
    return SAGE_OK;
}

static SageResult vk_swapchain_resize_handle(void* impl,
                                             SageGpuSwapchain sc_handle,
                                             int32_t width,
                                             int32_t height,
                                             int32_t vsync) {
    VkBackend* vk = (VkBackend*)impl;
    VkExtraSwapchainSlot* esc = vk_get_extra_swapchain(vk, sc_handle);
    if (!esc || width <= 0 || height <= 0) return SAGE_ERR_ARGUMENT;
    if (esc->surface == VK_NULL_HANDLE) {
        esc->w = width;
        esc->h = height;
        esc->vsync = vsync ? 1 : 0;
        return SAGE_OK;
    }
    vk->fpDeviceWaitIdle(vk->device);
    return vk_extra_swapchain_build_objs(vk, esc, width, height, vsync);
}

static void vk_swapchain_destroy_handle(void* impl, SageGpuSwapchain sc_handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkExtraSwapchainSlot* esc = vk_get_extra_swapchain(vk, sc_handle);
    if (!esc) return;
    vk->fpDeviceWaitIdle(vk->device);
    vk_extra_swapchain_destroy_objs(vk, esc);
    if (esc->img_avail_sem != VK_NULL_HANDLE)
        vk->fpDestroySemaphore(vk->device, esc->img_avail_sem, NULL);
    if (esc->render_done_sem != VK_NULL_HANDLE)
        vk->fpDestroySemaphore(vk->device, esc->render_done_sem, NULL);
    if (esc->surface != VK_NULL_HANDLE && esc->host.destroy_vk_surface)
        esc->host.destroy_vk_surface(esc->host.user_data, vk->instance, esc->surface);
    esc->occupied = 0;
    esc->surface = VK_NULL_HANDLE;
    esc->img_avail_sem = VK_NULL_HANDLE;
    esc->render_done_sem = VK_NULL_HANDLE;
}

static SageResult vk_swapchain_get_size(const void* impl,
                                        SageGpuSwapchain sc_handle,
                                        int32_t* out_w,
                                        int32_t* out_h) {
    const VkBackend* vk = (const VkBackend*)impl;
    uint32_t idx = vk_handle_idx(sc_handle);
    if (idx >= VK_MAX_EXTRA_SWAPCHAINS || !vk->extra_swapchains[idx].occupied ||
        vk->extra_swapchains[idx].gen != vk_handle_gen(sc_handle)) {
        return SAGE_ERR_ARGUMENT;
    }
    if (out_w) *out_w = vk->extra_swapchains[idx].w;
    if (out_h) *out_h = vk->extra_swapchains[idx].h;
    return SAGE_OK;
}

static SageResult vk_get_interop_info(const void* impl, SageGpuVkInteropInfo* out_info) {
    const VkBackend* vk = (const VkBackend*)impl;
    if (!vk || !out_info) return SAGE_ERR_ARGUMENT;
    memset(out_info, 0, sizeof(*out_info));
    out_info->instance = vk->instance;
    out_info->physical_device = vk->phys;
    out_info->device = vk->device;
    out_info->graphics_queue = vk->queue;
    out_info->queue_family_index = vk->queue_family;
    out_info->api_version = vk->api_version_packed;
    out_info->descriptor_pool = vk->desc_pool;
    out_info->pipeline_cache = vk->pipeline_cache;
    out_info->active_command_buffer = vk->in_frame ? vk->cmd : NULL;
    out_info->active_render_pass = vk->in_render_pass ? vk->active_render_pass : 0u;
    out_info->swapchain_vk_format = vk->swapchain_format;
    out_info->swapchain_image_count = vk->swapchain_image_count;
    return SAGE_OK;
}

static SageResult vk_get_texture_interop(const void* impl,
                                         SageGpuTexture tex_handle,
                                         SageGpuVkTextureInteropInfo* out_info) {
    const VkBackend* vk = (const VkBackend*)impl;
    uint32_t idx = vk_handle_idx(tex_handle);
    const VkTexSlot* t;
    if (!vk || !out_info || !vk->textures || idx >= vk->max_textures ||
        !vk->textures[idx].occupied || vk->textures[idx].gen != vk_handle_gen(tex_handle)) {
        return SAGE_ERR_ARGUMENT;
    }
    t = &vk->textures[idx];
    out_info->image = t->image;
    out_info->image_view = t->view;
    out_info->vk_format = t->vk_format;
    out_info->current_layout = t->current_layout;
    out_info->width = t->width;
    out_info->height = t->height;
    out_info->mip_levels = t->mip_levels;
    return SAGE_OK;
}

static SageResult vk_get_sampler_interop(const void* impl,
                                         SageGpuSampler samp_handle,
                                         SageGpuVkSamplerInteropInfo* out_info) {
    const VkBackend* vk = (const VkBackend*)impl;
    uint32_t idx = vk_handle_idx(samp_handle);
    if (!vk || !out_info || idx >= VK_MAX_SAMPLERS ||
        !vk->samplers[idx].occupied || vk->samplers[idx].gen != vk_handle_gen(samp_handle)) {
        return SAGE_ERR_ARGUMENT;
    }
    out_info->sampler = vk->samplers[idx].sampler;
    return SAGE_OK;
}

static SageResult vk_texture_transition_for_sampling(void* impl, SageGpuTexture tex_handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkTexSlot* t = vk_get_tex(vk, tex_handle);
    int32_t target_layout;
    VkFlags aspect;
    if (!t) return SAGE_ERR_ARGUMENT;
    target_layout = t->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (t->current_layout == target_layout) return SAGE_OK;
    aspect = t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (vk->in_frame) {
        if (vk->in_render_pass) return SAGE_ERR_BUSY;
        vk_transition_image_mips(vk, vk->cmd, t->image, aspect, 0u, t->mip_levels,
                                 t->current_layout, target_layout);
    } else {
        if (vk_begin_util_cmd(vk) != SAGE_OK) return SAGE_ERR_RENDER;
        vk_transition_image_mips(vk, vk->util_cmd, t->image, aspect, 0u, t->mip_levels,
                                 t->current_layout, target_layout);
        if (vk_end_util_cmd(vk) != SAGE_OK) return SAGE_ERR_RENDER;
    }
    t->current_layout = target_layout;
    return SAGE_OK;
}

static SageResult vk_cmd_invoke_native_pass_hook(void* impl,
                                                SageGpuDevice* dev,
                                                SageGpuNativePassHookFn hook,
                                                void* user_data) {
    VkBackend* vk = (VkBackend*)impl;
    if (!vk->in_frame || !vk->in_render_pass || !hook) return SAGE_ERR_ARGUMENT;
    hook(dev, vk->cmd, vk->active_render_pass, vk->active_pass_w, vk->active_pass_h, user_data);
    return SAGE_OK;
}

static VkAccelSlot* vk_get_accel(VkBackend* vk, SageGpuAccelStruct h) {
    uint32_t idx = vk_handle_idx(h);
    if (idx >= VK_MAX_ACCEL_STRUCTS || !vk->accel_structs[idx].occupied ||
        vk->accel_structs[idx].gen != vk_handle_gen(h)) return NULL;
    return &vk->accel_structs[idx];
}

static VkDeviceAddress vk_buffer_device_addr(VkBackend* vk, VkBuffer buf) {
    VkBufferDeviceAddressInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    ai.buffer = buf;
    return vk->fpGetBufferDeviceAddress(vk->device, &ai);
}

static SageResult vk_create_bda_buffer(VkBackend* vk, uint64_t size, VkFlags usage,
                                       VkFlags mem_pref, VkBuffer* out_buf,
                                       VkDeviceMemory* out_mem, uint64_t* out_alloc, void** out_map) {
    VkBufferCreateInfo bci;
    VkMemoryRequirements req;
    SageResult r;
    *out_buf = VK_NULL_HANDLE; *out_mem = VK_NULL_HANDLE; *out_alloc = 0u;
    if (out_map) *out_map = NULL;
    memset(&bci, 0, sizeof(bci));
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->fpCreateBuffer(vk->device, &bci, NULL, out_buf) != VK_SUCCESS) return SAGE_ERR_RENDER;
    vk->fpGetBufferMemoryRequirements(vk->device, *out_buf, &req);
    r = vk_alloc_memory_flags(vk, &req, mem_pref, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                              VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, out_mem);
    if (r != SAGE_OK) {
        vk->fpDestroyBuffer(vk->device, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return r;
    }
    if (vk->fpBindBufferMemory(vk->device, *out_buf, *out_mem, 0u) != VK_SUCCESS) {
        vk->fpDestroyBuffer(vk->device, *out_buf, NULL);
        vk_free_memory(vk, *out_mem, req.size);
        *out_buf = VK_NULL_HANDLE; *out_mem = VK_NULL_HANDLE;
        return SAGE_ERR_RENDER;
    }
    if (out_map) {
        if (vk->fpMapMemory(vk->device, *out_mem, 0u, req.size, 0u, out_map) != VK_SUCCESS) {
            vk->fpDestroyBuffer(vk->device, *out_buf, NULL);
            vk_free_memory(vk, *out_mem, req.size);
            *out_buf = VK_NULL_HANDLE; *out_mem = VK_NULL_HANDLE;
            return SAGE_ERR_RENDER;
        }
    }
    *out_alloc = req.size;
    return SAGE_OK;
}

static void vk_tlas_destroy(void* impl, SageGpuAccelStruct handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkAccelSlot* a = vk_get_accel(vk, handle);
    if (!a) return;
    vk->fpDeviceWaitIdle(vk->device);
    if (a->tlas != VK_NULL_HANDLE && vk->fpDestroyAccelerationStructureKHR)
        vk->fpDestroyAccelerationStructureKHR(vk->device, a->tlas, NULL);
    if (a->blas != VK_NULL_HANDLE && vk->fpDestroyAccelerationStructureKHR)
        vk->fpDestroyAccelerationStructureKHR(vk->device, a->blas, NULL);
    if (a->tlas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, a->tlas_buf, NULL);
    if (a->blas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, a->blas_buf, NULL);
    vk_free_memory(vk, a->tlas_mem, a->tlas_alloc);
    vk_free_memory(vk, a->blas_mem, a->blas_alloc);
    a->occupied = 0;
    a->blas = VK_NULL_HANDLE; a->tlas = VK_NULL_HANDLE;
    a->blas_buf = VK_NULL_HANDLE; a->tlas_buf = VK_NULL_HANDLE;
    a->blas_mem = VK_NULL_HANDLE; a->tlas_mem = VK_NULL_HANDLE;
    a->blas_alloc = 0u; a->tlas_alloc = 0u;
}

static SageResult vk_tlas_build_triangles(void* impl,
                                          SageGpuBuffer vbuf_h, uint32_t vcount, uint32_t vstride,
                                          SageGpuBuffer ibuf_h, uint32_t tri_count,
                                          SageGpuAccelStruct* out_tlas, uint64_t* out_gpu_bytes) {
    VkBackend* vk = (VkBackend*)impl;
    VkBufSlot* vb;
    VkBufSlot* ib;
    uint32_t slot = VK_MAX_ACCEL_STRUCTS, i;
    VkAccelerationStructureGeometryKHR blas_geom, tlas_geom;
    VkAccelerationStructureBuildGeometryInfoKHR blas_bi, tlas_bi;
    VkAccelerationStructureBuildSizesInfoKHR blas_sz, tlas_sz;
    VkAccelerationStructureCreateInfoKHR asci;
    VkAccelerationStructureBuildRangeInfoKHR blas_rng, tlas_rng;
    const VkAccelerationStructureBuildRangeInfoKHR* p_rng;
    VkAccelerationStructureDeviceAddressInfoKHR addr_info;
    VkBuffer blas_buf = VK_NULL_HANDLE, tlas_buf = VK_NULL_HANDLE;
    VkDeviceMemory blas_mem = VK_NULL_HANDLE, tlas_mem = VK_NULL_HANDLE;
    uint64_t blas_alloc = 0u, tlas_alloc = 0u;
    VkBuffer scratch_buf = VK_NULL_HANDLE, inst_buf = VK_NULL_HANDLE;
    VkDeviceMemory scratch_mem = VK_NULL_HANDLE, inst_mem = VK_NULL_HANDLE;
    uint64_t scratch_alloc = 0u, inst_alloc = 0u;
    void* inst_map = NULL;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkAccelerationStructureInstanceKHR inst;
    VkMemoryBarrier mb;
    uint32_t inst_count = 1u;
    uint64_t scratch_need;
    SageResult r = SAGE_ERR_RENDER;

    if (!vk->has_ray_query || !vk->fpCreateAccelerationStructureKHR ||
        !vk->fpGetAccelerationStructureBuildSizesKHR || !vk->fpCmdBuildAccelerationStructuresKHR ||
        !vk->fpGetAccelerationStructureDeviceAddressKHR || !vk->fpGetBufferDeviceAddress) {
        return SAGE_ERR_NOT_FOUND;
    }
    vb = vk_get_buf(vk, vbuf_h);
    ib = vk_get_buf(vk, ibuf_h);
    if (!vb || !ib || vcount == 0u || tri_count == 0u || vstride < 12u || !out_tlas) {
        return SAGE_ERR_ARGUMENT;
    }
    for (i = 0u; i < VK_MAX_ACCEL_STRUCTS; ++i) {
        if (!vk->accel_structs[i].occupied) { slot = i; break; }
    }
    if (slot == VK_MAX_ACCEL_STRUCTS) return SAGE_ERR_LIMIT;

    /* 1. BLAS build size & buffer allocation */
    memset(&blas_geom, 0, sizeof(blas_geom));
    blas_geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    blas_geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blas_geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blas_geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    blas_geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    blas_geom.geometry.triangles.vertexData.deviceAddress = vk_buffer_device_addr(vk, vb->buffer);
    blas_geom.geometry.triangles.vertexStride = vstride;
    blas_geom.geometry.triangles.maxVertex = vcount - 1u;
    blas_geom.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
    blas_geom.geometry.triangles.indexData.deviceAddress = vk_buffer_device_addr(vk, ib->buffer);

    memset(&blas_bi, 0, sizeof(blas_bi));
    blas_bi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    blas_bi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blas_bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    blas_bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blas_bi.geometryCount = 1u;
    blas_bi.pGeometries = &blas_geom;

    memset(&blas_sz, 0, sizeof(blas_sz));
    blas_sz.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    vk->fpGetAccelerationStructureBuildSizesKHR(vk->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                &blas_bi, &tri_count, &blas_sz);

    r = vk_create_bda_buffer(vk, blas_sz.accelerationStructureSize,
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                             &blas_buf, &blas_mem, &blas_alloc, NULL);
    if (r != SAGE_OK) goto fail;

    memset(&asci, 0, sizeof(asci));
    asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    asci.buffer = blas_buf;
    asci.size = blas_sz.accelerationStructureSize;
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (vk->fpCreateAccelerationStructureKHR(vk->device, &asci, NULL, &blas) != VK_SUCCESS) {
        r = SAGE_ERR_RENDER;
        goto fail;
    }

    /* 2. Instance buffer + TLAS build size & buffer allocation */
    memset(&addr_info, 0, sizeof(addr_info));
    addr_info.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    addr_info.accelerationStructure = blas;

    memset(&inst, 0, sizeof(inst));
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex_mask = (0xFFu << 24);
    inst.sbtOffset_flags = (VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR << 24);
    inst.accelerationStructureReference = vk->fpGetAccelerationStructureDeviceAddressKHR(vk->device, &addr_info);

    r = vk_create_bda_buffer(vk, sizeof(inst),
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             &inst_buf, &inst_mem, &inst_alloc, &inst_map);
    if (r != SAGE_OK) goto fail;
    memcpy(inst_map, &inst, sizeof(inst));

    memset(&tlas_geom, 0, sizeof(tlas_geom));
    tlas_geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlas_geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlas_geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    tlas_geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlas_geom.geometry.instances.arrayOfPointers = VK_FALSE;
    tlas_geom.geometry.instances.data.deviceAddress = vk_buffer_device_addr(vk, inst_buf);

    memset(&tlas_bi, 0, sizeof(tlas_bi));
    tlas_bi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlas_bi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlas_bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlas_bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlas_bi.geometryCount = 1u;
    tlas_bi.pGeometries = &tlas_geom;

    memset(&tlas_sz, 0, sizeof(tlas_sz));
    tlas_sz.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    vk->fpGetAccelerationStructureBuildSizesKHR(vk->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                &tlas_bi, &inst_count, &tlas_sz);

    r = vk_create_bda_buffer(vk, tlas_sz.accelerationStructureSize,
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                             &tlas_buf, &tlas_mem, &tlas_alloc, NULL);
    if (r != SAGE_OK) goto fail;

    memset(&asci, 0, sizeof(asci));
    asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    asci.buffer = tlas_buf;
    asci.size = tlas_sz.accelerationStructureSize;
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (vk->fpCreateAccelerationStructureKHR(vk->device, &asci, NULL, &tlas) != VK_SUCCESS) {
        r = SAGE_ERR_RENDER;
        goto fail;
    }

    /* 3. Shared scratch buffer & synchronous BLAS -> barrier -> TLAS GPU build */
    scratch_need = blas_sz.buildScratchSize > tlas_sz.buildScratchSize
                       ? blas_sz.buildScratchSize : tlas_sz.buildScratchSize;
    if (scratch_need < 256u) scratch_need = 256u;
    r = vk_create_bda_buffer(vk, scratch_need + 256u,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                             &scratch_buf, &scratch_mem, &scratch_alloc, NULL);
    if (r != SAGE_OK) goto fail;

    {
        VkDeviceAddress saddr = (vk_buffer_device_addr(vk, scratch_buf) + 255ull) & ~255ull;
        blas_bi.dstAccelerationStructure = blas;
        blas_bi.scratchData.deviceAddress = saddr;
        tlas_bi.dstAccelerationStructure = tlas;
        tlas_bi.scratchData.deviceAddress = saddr;
    }

    memset(&blas_rng, 0, sizeof(blas_rng));
    blas_rng.primitiveCount = tri_count;
    memset(&tlas_rng, 0, sizeof(tlas_rng));
    tlas_rng.primitiveCount = 1u;

    if (vk_begin_util_cmd(vk) != SAGE_OK) { r = SAGE_ERR_RENDER; goto fail; }
    p_rng = &blas_rng;
    vk->fpCmdBuildAccelerationStructuresKHR(vk->util_cmd, 1u, &blas_bi, &p_rng);

    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                       VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    vk->fpCmdPipelineBarrier(vk->util_cmd,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             0u, 1u, &mb, 0u, NULL, 0u, NULL);

    p_rng = &tlas_rng;
    vk->fpCmdBuildAccelerationStructuresKHR(vk->util_cmd, 1u, &tlas_bi, &p_rng);

    mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
    vk->fpCmdPipelineBarrier(vk->util_cmd,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0u, 1u, &mb, 0u, NULL, 0u, NULL);
    if (vk_end_util_cmd(vk) != SAGE_OK) { r = SAGE_ERR_RENDER; goto fail; }

    /* Release transient scratch + instance buffers */
    vk->fpDestroyBuffer(vk->device, scratch_buf, NULL);
    vk_free_memory(vk, scratch_mem, scratch_alloc);
    if (inst_map) vk->fpUnmapMemory(vk->device, inst_mem);
    vk->fpDestroyBuffer(vk->device, inst_buf, NULL);
    vk_free_memory(vk, inst_mem, inst_alloc);

    vk->accel_structs[slot].occupied = 1;
    vk->accel_structs[slot].gen++;
    if (vk->accel_structs[slot].gen == 0u) vk->accel_structs[slot].gen = 1u;
    vk->accel_structs[slot].blas = blas;
    vk->accel_structs[slot].blas_buf = blas_buf;
    vk->accel_structs[slot].blas_mem = blas_mem;
    vk->accel_structs[slot].blas_alloc = blas_alloc;
    vk->accel_structs[slot].tlas = tlas;
    vk->accel_structs[slot].tlas_buf = tlas_buf;
    vk->accel_structs[slot].tlas_mem = tlas_mem;
    vk->accel_structs[slot].tlas_alloc = tlas_alloc;

    *out_tlas = vk_make_handle(slot, vk->accel_structs[slot].gen);
    if (out_gpu_bytes) *out_gpu_bytes = blas_alloc + tlas_alloc;
    return SAGE_OK;

fail:
    if (scratch_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, scratch_buf, NULL);
    vk_free_memory(vk, scratch_mem, scratch_alloc);
    if (inst_map) vk->fpUnmapMemory(vk->device, inst_mem);
    if (inst_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, inst_buf, NULL);
    vk_free_memory(vk, inst_mem, inst_alloc);
    if (tlas != VK_NULL_HANDLE) vk->fpDestroyAccelerationStructureKHR(vk->device, tlas, NULL);
    if (blas != VK_NULL_HANDLE) vk->fpDestroyAccelerationStructureKHR(vk->device, blas, NULL);
    if (tlas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, tlas_buf, NULL);
    if (blas_buf != VK_NULL_HANDLE) vk->fpDestroyBuffer(vk->device, blas_buf, NULL);
    vk_free_memory(vk, tlas_mem, tlas_alloc);
    vk_free_memory(vk, blas_mem, blas_alloc);
    return r;
}

static SageResult vk_cmd_bind_accel_struct(void* impl, uint32_t binding, SageGpuAccelStruct handle) {
    VkBackend* vk = (VkBackend*)impl;
    VkAccelSlot* a = vk_get_accel(vk, handle);
    if (!vk->in_frame || !a || binding >= SAGE_GPU_MAX_BINDINGS) return SAGE_ERR_ARGUMENT;
    vk->bound_accel[binding] = a;
    vk->descriptors_dirty = 1;
    return SAGE_OK;
}

static const SageGpuBackendOps kVkOps = {
    vk_destroy,
    vk_get_info,
    vk_wait_idle,
    vk_swapchain_resize,
    vk_buffer_create,
    vk_buffer_destroy,
    vk_buffer_upload,
    vk_buffer_readback,
    vk_texture_create,
    vk_texture_destroy,
    vk_texture_upload,
    vk_texture_upload_mip,
    vk_texture_readback_rgba8,
    vk_sampler_create,
    vk_sampler_destroy,
    vk_shader_create,
    vk_shader_destroy,
    vk_render_pass_create,
    vk_render_pass_destroy,
    vk_graphics_pipeline_create,
    vk_compute_pipeline_create,
    vk_pipeline_destroy,
    vk_frame_begin,
    vk_cmd_begin_render_pass,
    vk_cmd_next_subpass,
    vk_cmd_end_render_pass,
    vk_cmd_set_viewport,
    vk_cmd_set_scissor,
    vk_cmd_bind_pipeline,
    vk_cmd_push_constants,
    vk_cmd_bind_vertex_buffer,
    vk_cmd_bind_index_buffer,
    vk_cmd_bind_storage_buffer,
    vk_cmd_bind_uniform_buffer,
    vk_cmd_bind_texture,
    vk_cmd_draw,
    vk_cmd_draw_indexed,
    vk_cmd_dispatch,
    vk_cmd_memory_barrier,
    vk_frame_end,
    vk_pipeline_cache_load,
    vk_pipeline_cache_save,
    vk_swapchain_create,
    vk_swapchain_resize_handle,
    vk_swapchain_destroy_handle,
    vk_swapchain_get_size,
    vk_get_interop_info,
    vk_get_texture_interop,
    vk_get_sampler_interop,
    vk_texture_transition_for_sampling,
    vk_cmd_invoke_native_pass_hook,
    vk_tlas_build_triangles,
    vk_tlas_destroy,
    vk_cmd_bind_accel_struct
};

#define LOAD_INST(field, sym) \
    do { vk->field = (PFN_##sym)vk_resolve_inst(vk, vk->instance, #sym); if (!vk->field) goto fail; } while (0)
#define LOAD_DEV(field, sym) \
    do { vk->field = (PFN_##sym)vk_resolve_dev(vk, #sym); if (!vk->field) goto fail; } while (0)

void* sage_gpu_vk_create(const SageGpuDeviceConfig* config, const SageGpuBackendOps** out_ops) {
    VkBackend* vk = (VkBackend*)calloc(1u, sizeof(*vk));
    const char* inst_exts[16];
    uint32_t inst_ext_count = 0u;
    VkFlags inst_flags = 0u;
    VkApplicationInfo app_info;
    VkInstanceCreateInfo ici;
    VkPhysicalDevice phys_list[8];
    uint32_t phys_count = 8u;
    VkQueueFamilyProperties qprops[16];
    uint32_t qcount = 16u;
    VkPhysicalDevicePropertiesRaw props;
    VkPhysicalDeviceFeaturesRaw feats;
    VkExtensionProperties dev_exts[256];
    uint32_t dev_ext_count = 256u;
    const char* enabled_dev_exts[12];
    uint32_t enabled_dev_ext_count = 0u;
    int has_portability_subset = 0;
    int has_swapchain_ext = 0;
    int has_accel_struct_ext = 0;
    int has_ray_query_ext = 0;
    int has_deferred_host_ext = 0;
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo dqci;
    VkDeviceCreateInfo dci;
    VkCommandPoolCreateInfo cpci;
    VkCommandBufferAllocateInfo cbai;
    VkCommandBuffer cbs[2];
    VkFenceCreateInfo fci;
    VkSemaphoreCreateInfo smci;
    VkDescriptorPoolSize pool_sizes[4];
    VkDescriptorPoolCreateInfo dpci;
    uint32_t i;

    if (!vk) return NULL;
    vk->host = config->host;
    vk->present_mode = config->present_mode;
    vk->vsync = config->vsync ? 1 : 0;
    vk->budget_profile = config->budget_profile;
    vk->warning_budget_bytes = config->warning_budget_bytes;
    vk->memory_budget_bytes = config->memory_budget_bytes
                                  ? config->memory_budget_bytes
                                  : SAGE_GPU_DEFAULT_MEMORY_BUDGET_BYTES;

    {
        int is_authoring = (config->budget_profile != SAGE_BUDGET_KUMO_128M);
        vk->max_buffers = config->max_buffers ? config->max_buffers
                                              : (is_authoring ? VK_AUTHORING_MAX_BUFFERS : VK_DEFAULT_MAX_BUFFERS);
        vk->max_textures = config->max_textures ? config->max_textures
                                                : (is_authoring ? VK_AUTHORING_MAX_TEXTURES : VK_DEFAULT_MAX_TEXTURES);
        vk->max_shaders = config->max_shaders ? config->max_shaders
                                              : (is_authoring ? VK_AUTHORING_MAX_SHADERS : VK_DEFAULT_MAX_SHADERS);
        vk->max_pipelines = config->max_pipelines ? config->max_pipelines
                                                  : (is_authoring ? VK_AUTHORING_MAX_PIPELINES : VK_DEFAULT_MAX_PIPELINES);
        vk->buffers = (VkBufSlot*)calloc(vk->max_buffers, sizeof(VkBufSlot));
        vk->textures = (VkTexSlot*)calloc(vk->max_textures, sizeof(VkTexSlot));
        vk->shaders = (VkShaderSlot*)calloc(vk->max_shaders, sizeof(VkShaderSlot));
        vk->pipelines = (VkPipeSlot*)calloc(vk->max_pipelines, sizeof(VkPipeSlot));
        if (!vk->buffers || !vk->textures || !vk->shaders || !vk->pipelines) goto fail;
    }

#if SAGE_VK_HAVE_DLOPEN
    if (!vk->host.get_vk_proc_addr) {
        static const char* const kLibNames[] = {
#if defined(__APPLE__)
            "libvulkan.1.dylib",
            "/opt/homebrew/lib/libvulkan.1.dylib",
            "/usr/local/lib/libvulkan.1.dylib",
            "libMoltenVK.dylib",
            "/opt/homebrew/lib/libMoltenVK.dylib",
            "/usr/local/lib/libMoltenVK.dylib"
#else
            "libvulkan.so.1",
            "libvulkan.so"
#endif
        };
        for (i = 0u; i < sizeof(kLibNames) / sizeof(kLibNames[0]); ++i) {
            vk->dl_handle = dlopen(kLibNames[i], RTLD_NOW | RTLD_LOCAL);
            if (vk->dl_handle) {
                vk->dl_gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->dl_handle, "vkGetInstanceProcAddr");
                if (vk->dl_gipa) break;
                dlclose(vk->dl_handle);
                vk->dl_handle = NULL;
            }
        }
    }
#endif

    vk->fpCreateInstance = (PFN_vkCreateInstance)vk_resolve_inst(vk, NULL, "vkCreateInstance");
    vk->fpEnumerateInstanceExtensionProperties =
        (PFN_vkEnumerateInstanceExtensionProperties)vk_resolve_inst(vk, NULL, "vkEnumerateInstanceExtensionProperties");
    if (!vk->fpCreateInstance) goto fail;

    if (vk->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN && vk->host.get_vk_instance_extensions) {
        uint32_t host_ext_count = 0u;
        const char* const* host_exts = vk->host.get_vk_instance_extensions(vk->host.user_data, &host_ext_count);
        for (i = 0u; i < host_ext_count && inst_ext_count < 14u; ++i) {
            inst_exts[inst_ext_count++] = host_exts[i];
        }
    }

    if (vk->fpEnumerateInstanceExtensionProperties) {
        VkExtensionProperties avail[128];
        uint32_t avail_count = 128u;
        VkResult r_ext = vk->fpEnumerateInstanceExtensionProperties(NULL, &avail_count, avail);
        if (r_ext == VK_SUCCESS || r_ext == VK_INCOMPLETE) {
            /* VK_KHR_swapchain (enabled below whenever the device supports it)
             * requires the VK_KHR_surface instance extension even in headless
             * offscreen mode; without it the validation layer reports
             * VUID-vkCreateDevice-ppEnabledExtensionNames-01387. */
            for (i = 0u; i < avail_count; ++i) {
                if (strcmp(avail[i].extensionName, "VK_KHR_surface") == 0) {
                    int already = 0;
                    uint32_t k;
                    for (k = 0u; k < inst_ext_count; ++k) {
                        if (strcmp(inst_exts[k], "VK_KHR_surface") == 0) already = 1;
                    }
                    if (!already && inst_ext_count < 16u)
                        inst_exts[inst_ext_count++] = "VK_KHR_surface";
                    break;
                }
            }
            for (i = 0u; i < avail_count; ++i) {
                if (strcmp(avail[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                    int already = 0;
                    uint32_t k;
                    for (k = 0u; k < inst_ext_count; ++k) {
                        if (strcmp(inst_exts[k], "VK_KHR_portability_enumeration") == 0) already = 1;
                    }
                    if (!already && inst_ext_count < 16u) {
                        inst_exts[inst_ext_count++] = "VK_KHR_portability_enumeration";
                    }
                    inst_flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
                    break;
                }
            }
        }
    }

    memset(&app_info, 0, sizeof(app_info));
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "SAGE";
    app_info.pEngineName = "SAGE";
    app_info.apiVersion = VK_MAKE_API_VERSION(0u, 1u, 2u, 0u);

    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.flags = inst_flags;
    ici.pApplicationInfo = &app_info;
    ici.enabledExtensionCount = inst_ext_count;
    ici.ppEnabledExtensionNames = inst_ext_count ? inst_exts : NULL;

    if (vk->fpCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) {
        app_info.apiVersion = VK_MAKE_API_VERSION(0u, 1u, 1u, 0u);
        if (vk->fpCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) goto fail;
    }

    LOAD_INST(fpDestroyInstance, vkDestroyInstance);
    LOAD_INST(fpEnumeratePhysicalDevices, vkEnumeratePhysicalDevices);
    LOAD_INST(fpGetPhysicalDeviceProperties, vkGetPhysicalDeviceProperties);
    LOAD_INST(fpGetPhysicalDeviceFeatures, vkGetPhysicalDeviceFeatures);
    LOAD_INST(fpGetPhysicalDeviceQueueFamilyProperties, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(fpGetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceMemoryProperties);
    LOAD_INST(fpEnumerateDeviceExtensionProperties, vkEnumerateDeviceExtensionProperties);
    LOAD_INST(fpCreateDevice, vkCreateDevice);
    vk->fpGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)vk_resolve_inst(vk, vk->instance, "vkGetDeviceProcAddr");

    if (vk->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN && vk->host.create_vk_surface) {
        if (vk->host.create_vk_surface(vk->host.user_data, vk->instance, &vk->surface) != SAGE_OK ||
            vk->surface == VK_NULL_HANDLE) {
            vk->present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
        } else {
            vk->fpGetPhysicalDeviceSurfaceSupportKHR =
                (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
            vk->fpGetPhysicalDeviceSurfaceCapabilitiesKHR =
                (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            vk->fpGetPhysicalDeviceSurfaceFormatsKHR =
                (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
            vk->fpGetPhysicalDeviceSurfacePresentModesKHR =
                (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)vk_resolve_inst(vk, vk->instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        }
    } else {
        vk->present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    }

    {
        VkResult r_pd = vk->fpEnumeratePhysicalDevices(vk->instance, &phys_count, phys_list);
        if ((r_pd != VK_SUCCESS && r_pd != VK_INCOMPLETE) || phys_count == 0u) {
            goto fail;
        }
    }

    vk->phys = phys_list[0];
    vk->fpGetPhysicalDeviceQueueFamilyProperties(vk->phys, &qcount, qprops);
    vk->queue_family = UINT32_MAX;
    for (i = 0u; i < qcount; ++i) {
        VkBool32 present_ok = VK_TRUE;
        if (!(qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (vk->surface != VK_NULL_HANDLE && vk->fpGetPhysicalDeviceSurfaceSupportKHR) {
            vk->fpGetPhysicalDeviceSurfaceSupportKHR(vk->phys, i, vk->surface, &present_ok);
        }
        if (present_ok) {
            vk->queue_family = i;
            vk->has_compute = (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) ? 1 : 0;
            if (vk->has_compute) break;
        }
    }
    if (vk->queue_family == UINT32_MAX) goto fail;

    memset(&props, 0, sizeof(props));
    vk->fpGetPhysicalDeviceProperties(vk->phys, &props);
    vk->api_version_packed = props.apiVersion;
    vk->trace_device_type=props.deviceType; vk->trace_vendor_id=props.vendorID; vk->trace_device_id=props.deviceID; vk->trace_driver_version=props.driverVersion;
    {
        /* VkPhysicalDeviceLimits starts at byte 296 of VkPhysicalDeviceProperties;
         * timestampPeriod is at byte 720 (rest[] begins at byte 292). */
        float period = 0.0f;
        uint32_t valid_bits = qprops[vk->queue_family].timestampValidBits;
        memcpy(&period, props.rest + (720u - 292u), sizeof(period));
        vk->ts_period_ns = (period > 0.0f && period < 1.0e6f) ? (double)period : 0.0;
        vk->ts_mask = (valid_bits >= 64u) ? ~0ull : (valid_bits > 0u ? ((1ull << valid_bits) - 1ull) : 0ull);
    }
    memcpy(vk->ext_uuid,props.pipelineCacheUUID,16);
    snprintf(vk->device_name, sizeof(vk->device_name), "%s", props.deviceName);
    snprintf(vk->api_version, sizeof(vk->api_version), "Vulkan %u.%u.%u",
             (props.apiVersion >> 22) & 0x7Fu,
             (props.apiVersion >> 12) & 0x3FFu,
             props.apiVersion & 0xFFFu);

    memset(&feats, 0, sizeof(feats));
    vk->fpGetPhysicalDeviceFeatures(vk->phys, &feats);
    vk->has_astc = feats.features[21] ? 1 : 0;
    vk->has_anisotropy = feats.features[19] ? 1 : 0;
    vk->fpGetPhysicalDeviceMemoryProperties(vk->phys, &vk->mem_props);

    {
        VkResult r_dext = vk->fpEnumerateDeviceExtensionProperties(vk->phys, NULL, &dev_ext_count, dev_exts);
        if (r_dext == VK_SUCCESS || r_dext == VK_INCOMPLETE) {
            for (i = 0u; i < dev_ext_count; ++i) {
                if (strcmp(dev_exts[i].extensionName, "VK_KHR_portability_subset") == 0)
                    has_portability_subset = 1;
                if (strcmp(dev_exts[i].extensionName, "VK_KHR_swapchain") == 0)
                    has_swapchain_ext = 1;
                if (strcmp(dev_exts[i].extensionName, "VK_KHR_acceleration_structure") == 0)
                    has_accel_struct_ext = 1;
                if (strcmp(dev_exts[i].extensionName, "VK_KHR_ray_query") == 0)
                    has_ray_query_ext = 1;
                if (strcmp(dev_exts[i].extensionName, "VK_KHR_deferred_host_operations") == 0)
                    has_deferred_host_ext = 1;
            }
        }
    }
    vk->has_ray_query = (has_accel_struct_ext && has_ray_query_ext && has_deferred_host_ext &&
                         ((props.apiVersion >> 12) >= ((1u << 10) | 2u))) ? 1 : 0;
    if (has_portability_subset) enabled_dev_exts[enabled_dev_ext_count++] = "VK_KHR_portability_subset";
    if (has_swapchain_ext) {
        enabled_dev_exts[enabled_dev_ext_count++] = "VK_KHR_swapchain";
    } else if (vk->surface != VK_NULL_HANDLE) {
        vk->present_mode = SAGE_GPU_PRESENT_OFFSCREEN;
    }

    memset(&dqci, 0, sizeof(dqci));
    dqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex = vk->queue_family;
    dqci.queueCount = 1u;
    dqci.pQueuePriorities = &qprio;

    {
        VkPhysicalDeviceFeaturesRaw enabled_feats;
        uint32_t base_ext_count = enabled_dev_ext_count;
        memset(&enabled_feats, 0, sizeof(enabled_feats));
        if (vk->has_anisotropy) enabled_feats.features[19] = VK_TRUE;
        memset(&dci, 0, sizeof(dci));
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &dqci;
        dci.pEnabledFeatures = &enabled_feats;

        if (vk->has_ray_query) {
            VkPhysicalDeviceBufferDeviceAddressFeatures bda_f;
            VkPhysicalDeviceAccelerationStructureFeaturesKHR as_f;
            VkPhysicalDeviceRayQueryFeaturesKHR rq_f;
            memset(&bda_f, 0, sizeof(bda_f));
            memset(&as_f, 0, sizeof(as_f));
            memset(&rq_f, 0, sizeof(rq_f));
            bda_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
            bda_f.bufferDeviceAddress = VK_TRUE;
            bda_f.pNext = &as_f;
            as_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
            as_f.accelerationStructure = VK_TRUE;
            as_f.pNext = &rq_f;
            rq_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
            rq_f.rayQuery = VK_TRUE;

            enabled_dev_exts[enabled_dev_ext_count++] = "VK_KHR_deferred_host_operations";
            enabled_dev_exts[enabled_dev_ext_count++] = "VK_KHR_acceleration_structure";
            enabled_dev_exts[enabled_dev_ext_count++] = "VK_KHR_ray_query";
            dci.pNext = &bda_f;
            dci.enabledExtensionCount = enabled_dev_ext_count;
            dci.ppEnabledExtensionNames = enabled_dev_exts;
            if (vk->fpCreateDevice(vk->phys, &dci, NULL, &vk->device) != VK_SUCCESS) {
                vk->has_ray_query = 0;
                enabled_dev_ext_count = base_ext_count;
                dci.pNext = NULL;
                dci.enabledExtensionCount = enabled_dev_ext_count;
                dci.ppEnabledExtensionNames = enabled_dev_ext_count ? enabled_dev_exts : NULL;
                if (vk->fpCreateDevice(vk->phys, &dci, NULL, &vk->device) != VK_SUCCESS) goto fail;
            }
        } else {
            dci.enabledExtensionCount = enabled_dev_ext_count;
            dci.ppEnabledExtensionNames = enabled_dev_ext_count ? enabled_dev_exts : NULL;
            if (vk->fpCreateDevice(vk->phys, &dci, NULL, &vk->device) != VK_SUCCESS) goto fail;
        }
    }

    LOAD_DEV(fpDestroyDevice, vkDestroyDevice);
    LOAD_DEV(fpGetDeviceQueue, vkGetDeviceQueue);
    LOAD_DEV(fpDeviceWaitIdle, vkDeviceWaitIdle);
    LOAD_DEV(fpQueueSubmit, vkQueueSubmit);
    LOAD_DEV(fpQueueWaitIdle, vkQueueWaitIdle);
    LOAD_DEV(fpCreateCommandPool, vkCreateCommandPool);
    LOAD_DEV(fpDestroyCommandPool, vkDestroyCommandPool);
    LOAD_DEV(fpAllocateCommandBuffers, vkAllocateCommandBuffers);
    LOAD_DEV(fpResetCommandBuffer, vkResetCommandBuffer);
    LOAD_DEV(fpBeginCommandBuffer, vkBeginCommandBuffer);
    LOAD_DEV(fpEndCommandBuffer, vkEndCommandBuffer);
    LOAD_DEV(fpCreateFence, vkCreateFence);
    LOAD_DEV(fpDestroyFence, vkDestroyFence);
    LOAD_DEV(fpWaitForFences, vkWaitForFences);
    LOAD_DEV(fpResetFences, vkResetFences);
    LOAD_DEV(fpCreateSemaphore, vkCreateSemaphore);
    LOAD_DEV(fpDestroySemaphore, vkDestroySemaphore);
    LOAD_DEV(fpCreateBuffer, vkCreateBuffer);
    LOAD_DEV(fpDestroyBuffer, vkDestroyBuffer);
    LOAD_DEV(fpGetBufferMemoryRequirements, vkGetBufferMemoryRequirements);
    LOAD_DEV(fpBindBufferMemory, vkBindBufferMemory);
    LOAD_DEV(fpCreateImage, vkCreateImage);
    LOAD_DEV(fpDestroyImage, vkDestroyImage);
    LOAD_DEV(fpGetImageMemoryRequirements, vkGetImageMemoryRequirements);
    LOAD_DEV(fpBindImageMemory, vkBindImageMemory);
    LOAD_DEV(fpCreateImageView, vkCreateImageView);
    LOAD_DEV(fpDestroyImageView, vkDestroyImageView);
    LOAD_DEV(fpCreateSampler, vkCreateSampler);
    LOAD_DEV(fpDestroySampler, vkDestroySampler);
    LOAD_DEV(fpAllocateMemory, vkAllocateMemory);
    LOAD_DEV(fpFreeMemory, vkFreeMemory);
    LOAD_DEV(fpMapMemory, vkMapMemory);
    LOAD_DEV(fpUnmapMemory, vkUnmapMemory);
    LOAD_DEV(fpCreateShaderModule, vkCreateShaderModule);
    LOAD_DEV(fpDestroyShaderModule, vkDestroyShaderModule);
    LOAD_DEV(fpCreateRenderPass, vkCreateRenderPass);
    LOAD_DEV(fpDestroyRenderPass, vkDestroyRenderPass);
    LOAD_DEV(fpCreateFramebuffer, vkCreateFramebuffer);
    LOAD_DEV(fpDestroyFramebuffer, vkDestroyFramebuffer);
    LOAD_DEV(fpCreateDescriptorSetLayout, vkCreateDescriptorSetLayout);
    LOAD_DEV(fpDestroyDescriptorSetLayout, vkDestroyDescriptorSetLayout);
    LOAD_DEV(fpCreateDescriptorPool, vkCreateDescriptorPool);
    LOAD_DEV(fpDestroyDescriptorPool, vkDestroyDescriptorPool);
    LOAD_DEV(fpResetDescriptorPool, vkResetDescriptorPool);
    LOAD_DEV(fpAllocateDescriptorSets, vkAllocateDescriptorSets);
    LOAD_DEV(fpUpdateDescriptorSets, vkUpdateDescriptorSets);
    vk->fpCreatePipelineCache = (PFN_vkCreatePipelineCache)vk_resolve_dev(vk, "vkCreatePipelineCache");
    vk->fpDestroyPipelineCache = (PFN_vkDestroyPipelineCache)vk_resolve_dev(vk, "vkDestroyPipelineCache");
    vk->fpGetPipelineCacheData = (PFN_vkGetPipelineCacheData)vk_resolve_dev(vk, "vkGetPipelineCacheData");
    LOAD_DEV(fpCreatePipelineLayout, vkCreatePipelineLayout);
    LOAD_DEV(fpDestroyPipelineLayout, vkDestroyPipelineLayout);
    LOAD_DEV(fpCreateGraphicsPipelines, vkCreateGraphicsPipelines);
    LOAD_DEV(fpCreateComputePipelines, vkCreateComputePipelines);
    LOAD_DEV(fpDestroyPipeline, vkDestroyPipeline);
    LOAD_DEV(fpCmdBeginRenderPass, vkCmdBeginRenderPass);
    LOAD_DEV(fpCmdNextSubpass, vkCmdNextSubpass);
    LOAD_DEV(fpCmdEndRenderPass, vkCmdEndRenderPass);
    LOAD_DEV(fpCmdSetViewport, vkCmdSetViewport);
    LOAD_DEV(fpCmdSetScissor, vkCmdSetScissor);
    LOAD_DEV(fpCmdBindPipeline, vkCmdBindPipeline);
    LOAD_DEV(fpCmdBindDescriptorSets, vkCmdBindDescriptorSets);
    LOAD_DEV(fpCmdPushConstants, vkCmdPushConstants);
    LOAD_DEV(fpCmdBindVertexBuffers, vkCmdBindVertexBuffers);
    LOAD_DEV(fpCmdBindIndexBuffer, vkCmdBindIndexBuffer);
    LOAD_DEV(fpCmdDraw, vkCmdDraw);
    LOAD_DEV(fpCmdDrawIndexed, vkCmdDrawIndexed);
    LOAD_DEV(fpCmdDispatch, vkCmdDispatch);
    LOAD_DEV(fpCmdPipelineBarrier, vkCmdPipelineBarrier);
    LOAD_DEV(fpCmdCopyBufferToImage, vkCmdCopyBufferToImage);
    LOAD_DEV(fpCmdCopyImageToBuffer, vkCmdCopyImageToBuffer);
    vk->fpCmdBlitImage = (PFN_vkCmdBlitImage)vk_resolve_dev(vk, "vkCmdBlitImage");

    if (vk->has_ray_query) {
        vk->fpGetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)vk_resolve_dev(vk, "vkGetBufferDeviceAddress");
        if (!vk->fpGetBufferDeviceAddress)
            vk->fpGetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)vk_resolve_dev(vk, "vkGetBufferDeviceAddressKHR");
        vk->fpCreateAccelerationStructureKHR = (PFN_vkCreateAccelerationStructureKHR)vk_resolve_dev(vk, "vkCreateAccelerationStructureKHR");
        vk->fpDestroyAccelerationStructureKHR = (PFN_vkDestroyAccelerationStructureKHR)vk_resolve_dev(vk, "vkDestroyAccelerationStructureKHR");
        vk->fpGetAccelerationStructureBuildSizesKHR = (PFN_vkGetAccelerationStructureBuildSizesKHR)vk_resolve_dev(vk, "vkGetAccelerationStructureBuildSizesKHR");
        vk->fpCmdBuildAccelerationStructuresKHR = (PFN_vkCmdBuildAccelerationStructuresKHR)vk_resolve_dev(vk, "vkCmdBuildAccelerationStructuresKHR");
        vk->fpGetAccelerationStructureDeviceAddressKHR = (PFN_vkGetAccelerationStructureDeviceAddressKHR)vk_resolve_dev(vk, "vkGetAccelerationStructureDeviceAddressKHR");
        if (!vk->fpGetBufferDeviceAddress || !vk->fpCreateAccelerationStructureKHR ||
            !vk->fpDestroyAccelerationStructureKHR || !vk->fpGetAccelerationStructureBuildSizesKHR ||
            !vk->fpCmdBuildAccelerationStructuresKHR || !vk->fpGetAccelerationStructureDeviceAddressKHR) {
            vk->has_ray_query = 0;
        }
    }

    if (has_swapchain_ext) {
        vk->fpCreateSwapchainKHR = (PFN_vkCreateSwapchainKHR)vk_resolve_dev(vk, "vkCreateSwapchainKHR");
        vk->fpDestroySwapchainKHR = (PFN_vkDestroySwapchainKHR)vk_resolve_dev(vk, "vkDestroySwapchainKHR");
        vk->fpGetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR)vk_resolve_dev(vk, "vkGetSwapchainImagesKHR");
        vk->fpAcquireNextImageKHR = (PFN_vkAcquireNextImageKHR)vk_resolve_dev(vk, "vkAcquireNextImageKHR");
        vk->fpQueuePresentKHR = (PFN_vkQueuePresentKHR)vk_resolve_dev(vk, "vkQueuePresentKHR");
        if (vk->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN &&
            (!vk->fpCreateSwapchainKHR || !vk->fpDestroySwapchainKHR ||
             !vk->fpGetSwapchainImagesKHR || !vk->fpAcquireNextImageKHR || !vk->fpQueuePresentKHR)) {
            goto fail;
        }
    }

    vk->fpGetDeviceQueue(vk->device, vk->queue_family, 0u, &vk->queue);

    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = vk->queue_family;
    if (vk->fpCreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pool) != VK_SUCCESS) goto fail;

    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = vk->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 2u;
    if (vk->fpAllocateCommandBuffers(vk->device, &cbai, cbs) != VK_SUCCESS) goto fail;
    vk->cmd = cbs[0];
    vk->util_cmd = cbs[1];

    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vk->fpCreateFence(vk->device, &fci, NULL, &vk->fence) != VK_SUCCESS) goto fail;
    fci.flags = 0u;
    if (vk->fpCreateFence(vk->device, &fci, NULL, &vk->util_fence) != VK_SUCCESS) goto fail;

    /* Optional GPU timestamps (M21). Missing support keeps the CPU-side fallback. */
    if (vk->ts_period_ns > 0.0 && vk->ts_mask != 0u) {
        vk->fpCreateQueryPool = (PFN_vkCreateQueryPool)vk_resolve_dev(vk, "vkCreateQueryPool");
        vk->fpDestroyQueryPool = (PFN_vkDestroyQueryPool)vk_resolve_dev(vk, "vkDestroyQueryPool");
        vk->fpCmdResetQueryPool = (PFN_vkCmdResetQueryPool)vk_resolve_dev(vk, "vkCmdResetQueryPool");
        vk->fpCmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)vk_resolve_dev(vk, "vkCmdWriteTimestamp");
        vk->fpGetQueryPoolResults = (PFN_vkGetQueryPoolResults)vk_resolve_dev(vk, "vkGetQueryPoolResults");
        if (vk->fpCreateQueryPool && vk->fpDestroyQueryPool && vk->fpCmdResetQueryPool &&
            vk->fpCmdWriteTimestamp && vk->fpGetQueryPoolResults) {
            VkQueryPoolCreateInfo qpci;
            memset(&qpci, 0, sizeof(qpci));
            qpci.sType = SAGE_VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qpci.queryType = SAGE_VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = 2u;
            if (vk->fpCreateQueryPool(vk->device, &qpci, NULL, &vk->ts_pool) != VK_SUCCESS) {
                vk->ts_pool = VK_NULL_HANDLE;
            }
        }
    }

    memset(&smci, 0, sizeof(smci));
    smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    if (vk->fpCreateSemaphore(vk->device, &smci, NULL, &vk->img_avail_sem) != VK_SUCCESS ||
        vk->fpCreateSemaphore(vk->device, &smci, NULL, &vk->render_done_sem) != VK_SUCCESS) goto fail;

    {
        uint32_t dscale = (vk->budget_profile != SAGE_BUDGET_KUMO_128M) ? 2u : 1u;
        uint32_t ps_count = 3u;
        pool_sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        pool_sizes[0].descriptorCount = 4096u * dscale;
        pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        pool_sizes[1].descriptorCount = 1024u * dscale;
        pool_sizes[2].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        pool_sizes[2].descriptorCount = 7168u * dscale; /* M25: PBR sets carry 14 samplers */
        if (vk->has_ray_query) {
            pool_sizes[3].type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            pool_sizes[3].descriptorCount = 64u * dscale;
            ps_count = 4u;
        }
        memset(&dpci, 0, sizeof(dpci));
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 2048u * dscale;
        dpci.poolSizeCount = ps_count;
        dpci.pPoolSizes = pool_sizes;
        if (vk->fpCreateDescriptorPool(vk->device, &dpci, NULL, &vk->desc_pool) != VK_SUCCESS) goto fail;
    }
    (void)vk_pipeline_cache_load(vk, NULL, 0u);

    if (vk->present_mode == SAGE_GPU_PRESENT_SWAPCHAIN) {
        int32_t w = config->surface_width > 0 ? config->surface_width : 960;
        int32_t h = config->surface_height > 0 ? config->surface_height : 540;
        if (vk->host.get_drawable_size) vk->host.get_drawable_size(vk->host.user_data, &w, &h);
        if (vk_create_swapchain_objects(vk, w, h, vk->vsync) != SAGE_OK) goto fail;
    } else {
        vk->swapchain_w = config->surface_width > 0 ? config->surface_width : 0;
        vk->swapchain_h = config->surface_height > 0 ? config->surface_height : 0;
    }

    *out_ops = &kVkOps;
    return vk;

fail:
    vk_destroy(vk);
    return NULL;
}

void sage_gpu_vk_trace_info(const void *impl,SageTraceGpuInfo *out) {
    const VkBackend *vk=(const VkBackend*)impl;
    out->abi_version=SAGE_TRACE_ABI_VERSION; out->api_version_raw=vk->api_version_packed;
    out->timestamp_serial=vk->trace_timestamp_serial;
    out->native_gpu_duration_ns=vk->ts_valid?(uint64_t)(vk->ts_gpu_ms*1e6):0;
    out->device_type=vk->trace_device_type; out->vendor_id=vk->trace_vendor_id; out->device_id=vk->trace_device_id; out->driver_version_raw=vk->trace_driver_version;
}

/* M33 optional explicit-tier commands. Core Vulkan 1.0 entry points, resolved
 * per-device; no public Vulkan types or bindless/mesh-shader requirement. */
typedef VkResult (*ExtGetFenceStatus)(VkDevice, VkFence);
typedef struct ExtBufferBarrier {
    int32_t sType;
    const void *pNext;
    VkFlags srcAccessMask, dstAccessMask;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkBuffer buffer;
    VkDeviceSize offset, size;
} ExtBufferBarrier;
typedef struct ExtBufferCopy {
    VkDeviceSize srcOffset, dstOffset, size;
} ExtBufferCopy;
typedef void (*ExtCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const ExtBufferCopy *);
typedef void (*ExtDrawIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*ExtDispatchIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize);
SageResult sage_gpu_vk_ext_poll(void *raw, int32_t *done) {
    VkBackend *vk = (VkBackend *)raw;
    ExtGetFenceStatus fn = (ExtGetFenceStatus)vk_resolve_dev(vk, "vkGetFenceStatus");
    VkResult r;
    if (!done || !fn)
        return SAGE_ERR_UNSUPPORTED;
    *done = 0;
    if (vk->ext_device_lost || vk->ext_device_error)
        return SAGE_ERR_RENDER;
    r = fn(vk->device, vk->fence);
    if (r == VK_SUCCESS)
        *done = 1;
    else if (r != 1) {
        if (r == -4)
            vk->ext_device_lost = 1;
        return SAGE_ERR_RENDER;
    }
    return SAGE_OK;
}
SageResult sage_gpu_vk_ext_caps(void *raw, SageGpuCapabilities *out, uint8_t uuid[16]) {
    VkBackend *vk = (VkBackend *)raw;
    out->texture_3d = out->texture_arrays = 1;
    out->indirect_draw = 1;
    out->indirect_dispatch = vk->has_compute;
    out->compute_sampled_textures = vk->has_compute;
    out->native_fences = 1;
    out->native_timestamps = vk->ts_pool != VK_NULL_HANDLE;
    out->asynchronous_copy = 1;
    /* Conservative core-spec minima, not extrapolated vendor limits. */
    out->max_3d_dimension = 256;
    out->max_array_layers = 256;
    out->committed_bytes = vk->memory_used_bytes;
    out->peak_committed_bytes = vk->ext_peak;
    out->allocation_count = vk->ext_allocations;
    out->live_allocations = vk->ext_live_allocations;
    out->device_lost = vk->ext_device_lost;
    out->device_error = vk->ext_device_error;
    memcpy(uuid, vk->ext_uuid, 16);
    return SAGE_OK;
}
SageResult sage_gpu_vk_ext_info(void *raw, SageGpuBuffer bh, SageGpuTexture th,
                                SageGpuResourceInfo *out) {
    VkBackend *vk = (VkBackend *)raw;
    if (bh) {
        VkBufSlot *b = vk_get_buf(vk, bh);
        if (!b)
            return SAGE_ERR_ARGUMENT;
        out->size_bytes = b->size;
        out->usage = b->usage;
        out->memory = b->mapped ? SAGE_GPU_MEMORY_HOST_VISIBLE : SAGE_GPU_MEMORY_DEVICE_LOCAL;
    } else {
        VkTexSlot *t = vk_get_tex(vk, th);
        if (!t)
            return SAGE_ERR_ARGUMENT;
        out->texture = 1;
        out->size_bytes = t->alloc_size;
        out->usage = t->usage;
        out->width = t->width;
        out->height = t->height;
        out->depth = t->shape_depth;
        out->layers = t->layers;
        out->format = t->format;
        out->type = t->shape_type;
    }
    return SAGE_OK;
}
SageResult sage_gpu_vk_ext_texture(void *raw, const SageGpuTextureDescEx *desc,
                                   SageGpuTexture *out) {
    uint32_t d = desc->depth ? desc->depth : 1, l = desc->layers ? desc->layers : 1;
    if (l > 256 || (desc->type == SAGE_GPU_TEXTURE_3D &&
                    (d > 256 || desc->base.width > 256 || desc->base.height > 256)))
        return SAGE_ERR_UNSUPPORTED;
    if (desc->type != SAGE_GPU_TEXTURE_2D &&
        (desc->base.usage &
         (SAGE_GPU_TEXTURE_TRANSIENT | SAGE_GPU_TEXTURE_LINEAR_HOST |
          SAGE_GPU_TEXTURE_COLOR_ATTACHMENT | SAGE_GPU_TEXTURE_DEPTH_ATTACHMENT)))
        return SAGE_ERR_UNSUPPORTED;
    return vk_texture_create_shape(raw, &desc->base, d, l, desc->type, out);
}
SageResult sage_gpu_vk_ext_compute(void *raw, const SageGpuComputePipelineDescEx *d,
                                   SageGpuPipeline *out) {
    if (d->sampled_texture_count > SAGE_GPU_MAX_BINDINGS ||
        d->base.storage_buffer_count > SAGE_GPU_MAX_BINDINGS - d->sampled_texture_count ||
        d->base.accel_struct_count)
        return SAGE_ERR_ARGUMENT;
    return vk_compute_pipeline_create_sampled(raw, &d->base, d->sampled_texture_count, out);
}
static VkFlags ext_access(uint32_t a) {
    VkFlags v = 0;
    if (a & (SAGE_GPU_ACCESS_SAMPLED | SAGE_GPU_ACCESS_STORAGE_READ))
        v |= VK_ACCESS_SHADER_READ_BIT;
    if (a & SAGE_GPU_ACCESS_STORAGE_WRITE)
        v |= VK_ACCESS_SHADER_WRITE_BIT;
    if (a & SAGE_GPU_ACCESS_COLOR_READ)
        v |= 0x80;
    if (a & SAGE_GPU_ACCESS_COLOR_WRITE)
        v |= 0x100;
    if (a & SAGE_GPU_ACCESS_DEPTH_READ)
        v |= 0x200;
    if (a & SAGE_GPU_ACCESS_DEPTH_WRITE)
        v |= 0x400;
    if (a & SAGE_GPU_ACCESS_TRANSFER_READ)
        v |= VK_ACCESS_TRANSFER_READ_BIT;
    if (a & SAGE_GPU_ACCESS_TRANSFER_WRITE)
        v |= VK_ACCESS_TRANSFER_WRITE_BIT;
    if (a & SAGE_GPU_ACCESS_INDIRECT)
        v |= 1;
    if (a & SAGE_GPU_ACCESS_INDEX)
        v |= 2;
    if (a & SAGE_GPU_ACCESS_VERTEX)
        v |= 4;
    if (a & SAGE_GPU_ACCESS_UNIFORM)
        v |= 8;
    if (a & SAGE_GPU_ACCESS_HOST_READ)
        v |= VK_ACCESS_HOST_READ_BIT;
    if (a & SAGE_GPU_ACCESS_HOST_WRITE)
        v |= 0x4000;
    return v;
}
SageResult sage_gpu_vk_ext_barrier(void *raw, const SageGpuResourceBarrier *d) {
    VkBackend *vk = (VkBackend *)raw;
    if (!vk->in_frame || vk->in_render_pass || vk->ext_device_lost)
        return SAGE_ERR_BUSY;
    if (d->buffer) {
        VkBufSlot *b = vk_get_buf(vk, d->buffer);
        ExtBufferBarrier bar;
        if (!b)
            return SAGE_ERR_ARGUMENT;
        memset(&bar, 0, sizeof(bar));
        bar.sType = 44;
        bar.srcAccessMask = ext_access(d->before);
        bar.dstAccessMask = ext_access(d->after);
        bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = 0xffffffffu;
        bar.buffer = b->buffer;
        bar.size = VK_WHOLE_SIZE;
        vk->fpCmdPipelineBarrier(vk->cmd,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                                 0, NULL, 1, &bar, 0, NULL);
    } else {
        VkTexSlot *t = vk_get_tex(vk, d->texture);
        VkImageMemoryBarrier bar;
        int32_t layout;
        if (!t)
            return SAGE_ERR_ARGUMENT;
        if (d->after & SAGE_GPU_ACCESS_TRANSFER_WRITE)
            layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        else if (d->after & SAGE_GPU_ACCESS_TRANSFER_READ)
            layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        else if (d->after & (SAGE_GPU_ACCESS_DEPTH_READ | SAGE_GPU_ACCESS_DEPTH_WRITE))
            layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        else if (d->after & (SAGE_GPU_ACCESS_COLOR_READ | SAGE_GPU_ACCESS_COLOR_WRITE))
            layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        else if (d->after & (SAGE_GPU_ACCESS_STORAGE_READ | SAGE_GPU_ACCESS_STORAGE_WRITE))
            layout = 1; /* GENERAL */
        else
            layout = t->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(&bar, 0, sizeof(bar));
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout = t->current_layout;
        bar.newLayout = layout;
        bar.srcAccessMask =
            t->current_layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : ext_access(d->before);
        bar.dstAccessMask = ext_access(d->after);
        bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = 0xffffffffu;
        bar.image = t->image;
        bar.subresourceRange.aspectMask =
            t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        bar.subresourceRange.levelCount = t->mip_levels;
        bar.subresourceRange.layerCount = t->layers;
        vk->fpCmdPipelineBarrier(vk->cmd,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                                 0, NULL, 0, NULL, 1, &bar);
        t->current_layout = layout;
    }
    return SAGE_OK;
}
SageResult sage_gpu_vk_ext_copy(void *raw, SageGpuBuffer sh, uint64_t so, SageGpuBuffer dh,
                                uint64_t off, uint64_t size) {
    VkBackend *vk = (VkBackend *)raw;
    VkBufSlot *s = vk_get_buf(vk, sh), *d = vk_get_buf(vk, dh);
    ExtBufferCopy region;
    ExtCopyBuffer fn = (ExtCopyBuffer)vk_resolve_dev(vk, "vkCmdCopyBuffer");
    if (!s || !d || !fn || vk->in_render_pass || !vk->in_frame || so > s->size ||
        size > s->size - so || off > d->size || size > d->size - off ||
        !(s->usage & SAGE_GPU_BUFFER_TRANSFER_SRC) || !(d->usage & SAGE_GPU_BUFFER_TRANSFER_DST) ||
        (sh == dh && so < off + size && off < so + size))
        return SAGE_ERR_ARGUMENT;
    region.srcOffset = so;
    region.dstOffset = off;
    region.size = size;
    fn(vk->cmd, s->buffer, d->buffer, 1, &region);
    return SAGE_OK;
}
SageResult sage_gpu_vk_ext_indirect(void *raw, SageGpuBuffer handle, uint64_t off, int32_t mode) {
    VkBackend *vk = (VkBackend *)raw;
    VkBufSlot *b = vk_get_buf(vk, handle);
    uint64_t size = mode == 2 ? 12 : (mode ? 20 : 16);
    if (!b || !(b->usage & SAGE_GPU_BUFFER_INDIRECT) || off > b->size || size > b->size - off ||
        !vk->in_frame || !vk->bound_pipe)
        return SAGE_ERR_ARGUMENT;
    if (mode == 2) {
        ExtDispatchIndirect fn = (ExtDispatchIndirect)vk_resolve_dev(vk, "vkCmdDispatchIndirect");
        if (vk->in_render_pass || !vk->bound_pipe->is_compute || !fn)
            return SAGE_ERR_ARGUMENT;
        if (vk_flush_descriptors(vk) != SAGE_OK)
            return SAGE_ERR_RENDER;
        fn(vk->cmd, b->buffer, off);
    } else {
        ExtDrawIndirect fn = (ExtDrawIndirect)vk_resolve_dev(vk, mode ? "vkCmdDrawIndexedIndirect"
                                                                      : "vkCmdDrawIndirect");
        if (!vk->in_render_pass || vk->bound_pipe->is_compute || !fn)
            return SAGE_ERR_ARGUMENT;
        if (vk_flush_descriptors(vk) != SAGE_OK)
            return SAGE_ERR_RENDER;
        fn(vk->cmd, b->buffer, off, 1, (uint32_t)size);
    }
    return SAGE_OK;
}
/* Device-local buffer pages, first-fit by requirements alignment. Only explicit
 * graph allocations use these pages; legacy mapped buffers retain their model. */
SageResult sage_gpu_vk_ext_local(void *raw, const SageGpuBufferDesc *desc, SageGpuBuffer *out) {
    VkBackend *vk = (VkBackend *)raw;
    VkBufferCreateInfo ci;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkMemoryRequirements req, allocation;
    VkFlags usage = 0;
    uint32_t slot, page, free_page = 64, i;
    int32_t mt;
    uint64_t offset = 0;
    SageResult r;
    if (!desc || !out || !desc->size_bytes || desc->initial_data)
        return SAGE_ERR_ARGUMENT;
    if (desc->usage & SAGE_GPU_BUFFER_ACCEL_INPUT)
        return SAGE_ERR_UNSUPPORTED;
    for (slot = 0; slot < vk->max_buffers && vk->buffers[slot].occupied; ++slot) {
    }
    if (slot == vk->max_buffers)
        return SAGE_ERR_LIMIT;
    if (desc->usage & SAGE_GPU_BUFFER_VERTEX)
        usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_INDEX)
        usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_UNIFORM)
        usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_STORAGE)
        usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (desc->usage & SAGE_GPU_BUFFER_INDIRECT)
        usage |= 0x100;
    usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = desc->size_bytes;
    ci.usage = usage;
    if (vk->fpCreateBuffer(vk->device, &ci, NULL, &buffer) != VK_SUCCESS)
        return SAGE_ERR_RENDER;
    vk->fpGetBufferMemoryRequirements(vk->device, buffer, &req);
    mt = find_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        vk->fpDestroyBuffer(vk->device, buffer, NULL);
        return SAGE_ERR_UNSUPPORTED;
    }
    for (page = 0; page < 64; ++page) {
        VkExtPage *p = &vk->ext_pages[page];
        int overlap;
        if (!p->refs) {
            if (free_page == 64)
                free_page = page;
            continue;
        }
        if (p->memory_type != (uint32_t)mt)
            continue;
        offset = 0;
        do {
            overlap = 0;
            if (offset > UINT64_MAX - (req.alignment - 1))
                break;
            offset = (offset + req.alignment - 1) & ~(req.alignment - 1);
            for (i = 0; i < vk->max_buffers; ++i) {
                VkBufSlot *b = &vk->buffers[i];
                if (!b->occupied || b->pool_page != page + 1)
                    continue;
                if (offset < b->pool_offset + b->alloc_size && b->pool_offset < offset + req.size) {
                    offset = b->pool_offset + b->alloc_size;
                    overlap = 1;
                    break;
                }
            }
        } while (overlap && offset <= p->size);
        if (!overlap && offset <= p->size && req.size <= p->size - offset)
            break;
    }
    if (page == 64) {
        VkExtPage *p;
        if (free_page == 64) {
            vk->fpDestroyBuffer(vk->device, buffer, NULL);
            return SAGE_ERR_LIMIT;
        }
        page = free_page;
        p = &vk->ext_pages[page];
        allocation = req;
        allocation.size = req.size < (1u << 20) ? (1u << 20) : req.size;
        allocation.memoryTypeBits = 1u << (uint32_t)mt;
        r = vk_alloc_memory(vk, &allocation, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, &p->memory);
        if (r != SAGE_OK) {
            vk->fpDestroyBuffer(vk->device, buffer, NULL);
            return r;
        }
        p->memory_type = (uint32_t)mt;
        p->size = allocation.size;
        offset = 0;
    }
    if (vk->fpBindBufferMemory(vk->device, buffer, vk->ext_pages[page].memory, offset) !=
        VK_SUCCESS) {
        VkExtPage *p = &vk->ext_pages[page];
        vk->fpDestroyBuffer(vk->device, buffer, NULL);
        if (!p->refs) {
            vk_free_memory(vk, p->memory, p->size);
            memset(p, 0, sizeof(*p));
        }
        return SAGE_ERR_RENDER;
    }
    {
        VkBufSlot *b = &vk->buffers[slot];
        b->occupied = 1;
        if (!++b->gen)
            ++b->gen;
        b->buffer = buffer;
        b->memory = vk->ext_pages[page].memory;
        b->size = desc->size_bytes;
        b->alloc_size = req.size;
        b->mapped = NULL;
        b->pool_page = page + 1;
        b->pool_offset = offset;
        b->usage = desc->usage;
        ++vk->ext_pages[page].refs;
        *out = vk_make_handle(slot, b->gen);
    }
    return SAGE_OK;
}
