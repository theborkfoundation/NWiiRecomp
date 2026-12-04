#include "runtime/gx/renderer.h"
#include "runtime/config.h"
#include "runtime/diagnostics.h"
#include "runtime/gx_state.h"
#include "runtime/gx/fifo_parser.h"
#include "runtime/gx/texture_decode.h"
#include "runtime/texture_cache_gl.h"
#include "runtime/gx/vulkan_shaders.h"
#include "runtime/gx/vulkan_tev.h"
#include "runtime/gx/vulkan_projection.h"
#include "runtime/gx/vulkan_vertex.h"
#include "runtime/gx/vulkan_tev_spirv.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <vector>

void GX_GetClearColor(unsigned char rgba[4]);

extern uint64_t g_stat_frames;

namespace nwii::runtime {
extern CPUContext *g_ctx_ptr;
}

namespace nwii::runtime::gx {
namespace {

// The EFB is the fixed-size GX framebuffer, scaled into the swapchain.
constexpr uint32_t kEfbWidth = 640;
constexpr uint32_t kEfbHeight = 480;

constexpr uint32_t kFramesInFlight = 2;
constexpr VkDeviceSize kStagingSlabBytes = 4u * 1024u * 1024u;
constexpr VkDeviceSize kTexturePoolSlabBytes = 16u * 1024u * 1024u;
constexpr VkDeviceSize kFrameVbBytes = 6u * 1024u * 1024u;
constexpr uint32_t kMaxTevDraws = 8192;
constexpr size_t kMaxCachedTextures = 512;
constexpr size_t kTargetCachedTextures = 384;

struct MemSpan {
  VkDeviceSize offset = 0;
  VkDeviceSize size = 0;
};

struct MemSlab {
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint32_t type_index = 0;
  VkDeviceSize size = 0;
  std::vector<MemSpan> free_spans;
};

struct SubAlloc {
  int slab = -1;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize offset = 0;
  VkDeviceSize size = 0;
};

// One uploaded GX texture: image, view and sampler.
struct TextureEntry {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  SubAlloc alloc;
  VkImageView view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  uint32_t width = 0, height = 0, format = 0;
  uint64_t last_used = 0;
};

struct TextureTupleKey {
  std::array<VkImageView, 8> views{};
  std::array<VkSampler, 8> samplers{};
  bool operator==(const TextureTupleKey &o) const = default;
};

struct TextureTupleKeyHash {
  size_t operator()(const TextureTupleKey &k) const {
    size_t h = 14695981039346656037ull;
    for (size_t i = 0; i < 8; ++i) {
      h = (h ^ reinterpret_cast<uintptr_t>(k.views[i])) * 1099511628211ull;
      h = (h ^ reinterpret_cast<uintptr_t>(k.samplers[i])) * 1099511628211ull;
    }
    return h;
  }
};

struct EfbTexture {
  TextureEntry texture;
  bool initialized = false;
  uint32_t ram_addr = 0;
  uint32_t ram_bytes = 0;
  uint32_t ram_hash = 0;
};

struct BoundTexture {
  VkImageView view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
};

struct VulkanTextureKey {
  hle::TextureKey texture;
  uint8_t wrap_s, wrap_t;
  bool operator==(const VulkanTextureKey &o) const {
    return texture == o.texture && wrap_s == o.wrap_s && wrap_t == o.wrap_t;
  }
};
struct VulkanTextureKeyHash {
  size_t operator()(const VulkanTextureKey &k) const {
    size_t h = hle::TextureKeyHash{}(k.texture);
    return (h * 31 + k.wrap_s) * 31 + k.wrap_t;
  }
};

struct VulkanState {
  bool inited = false;
  SDL_Window *window = nullptr;

  VkInstance instance = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family = 0;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  VkExtent2D extent{0, 0};
  std::vector<VkImage> images;

  VkImage efb_image = VK_NULL_HANDLE;
  VkDeviceMemory efb_memory = VK_NULL_HANDLE;
  VkImageView efb_view = VK_NULL_HANDLE;
  VkImage efb_depth = VK_NULL_HANDLE;
  VkDeviceMemory efb_depth_memory = VK_NULL_HANDLE;
  VkImageView efb_depth_view = VK_NULL_HANDLE;
  VkFormat depth_format = VK_FORMAT_UNDEFINED;
  VkRenderPass efb_pass = VK_NULL_HANDLE;
  VkRenderPass efb_frame_pass = VK_NULL_HANDLE;
  VkRenderPass efb_load_pass = VK_NULL_HANDLE;
  VkFramebuffer efb_framebuffer = VK_NULL_HANDLE;

  VkCommandPool pool = VK_NULL_HANDLE;
  // A present wait may outlive the frame fence. Reuse a semaphore only after
  // the associated swapchain image has been acquired again.
  std::vector<VkSemaphore> sem_draw;

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkDeviceSize tev_stride = 0;
  VkDeviceSize staging_align = 16;

  struct PendingUpload {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkImage image = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
  };
  struct OverflowBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
  };
  struct RetiredTexture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    SubAlloc alloc;
    VkDeviceMemory own_memory = VK_NULL_HANDLE;
  };
  struct FrameSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore sem_image = VK_NULL_HANDLE;
    VkDescriptorPool tev_pool = VK_NULL_HANDLE;
    std::unordered_map<TextureTupleKey, VkDescriptorSet, TextureTupleKeyHash> tex_sets;
    bool reset_pool = false;
    VkBuffer vb = VK_NULL_HANDLE;
    VkDeviceMemory vb_memory = VK_NULL_HANDLE;
    void *vb_ptr = nullptr;
    VkDeviceSize vb_capacity = 0;
    VkBuffer tev_buffer = VK_NULL_HANDLE;
    VkDeviceMemory tev_memory = VK_NULL_HANDLE;
    void *tev_ptr = nullptr;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    uint8_t *staging_ptr = nullptr;
    VkDeviceSize staging_capacity = 0;
    VkDeviceSize staging_used = 0;
    std::vector<PendingUpload> uploads;
    std::vector<OverflowBuffer> overflow_uploads;
    std::vector<RetiredTexture> retired;
  };
  FrameSlot frames_ring[kFramesInFlight]{};
  uint32_t cur_frame = 0;
  bool slot_ready = false;

  std::vector<MemSlab> tex_slabs;
  TextureEntry white_texture;
  std::unordered_map<VulkanTextureKey, TextureEntry, VulkanTextureKeyHash> textures;
  // Entries remain alive while earlier commands can reference them, including
  // when the guest changes the dimensions for the same destination address.
  std::vector<std::unique_ptr<EfbTexture>> efb_textures;
  std::unordered_map<uint32_t, EfbTexture *> efb_by_address;
  VkSampler efb_samplers[3][3]{};

  uint32_t vb_used = 0;

  enum VertVariant : uint8_t {
    VERT_FULL = 0,
    VERT_UNLIT = 1,
    VERT_COUNT = 2,
  };
  enum FragVariant : uint8_t {
    FRAG_FULL = 0,
    FRAG_FULL_NO_AT = 1,
    FRAG_ST1_NO_AT = 2,
    FRAG_ST2_NO_AT = 3,
    FRAG_FAST1_TEX0_NO_AT = 4,
    FRAG_FAST1_TEX0_AT = 5,
    FRAG_FAST1_SOLID_NO_AT = 6,
    FRAG_FAST2_TINT_MAP0_NO_AT = 7,
    FRAG_FAST2_TINT_MAP1_NO_AT = 8,
    FRAG_FAST2_TINT_MAP1_AT = 9,
    FRAG_FAST4_YUV_NO_AT = 10,
    FRAG_COUNT = 11,
  };
  // Draw state is taken from the GX registers at the point each draw appears,
  // the same ordering the GL renderer applies.
  struct DrawState {
    bool blend = false;
    bool subtract = false;
    uint8_t src_factor = 0;
    uint8_t dst_factor = 0;
    bool depth_test = false;
    bool depth_write = true;
    uint8_t depth_func = 7;
    uint8_t cull = 0;
    uint8_t vert_variant = VERT_FULL;
    uint8_t frag_variant = FRAG_FULL;
    bool lines = false;
    bool operator==(const DrawState &o) const = default;
    uint64_t key() const {
      uint64_t k = blend | (subtract << 1) | (depth_test << 2) |
                   (depth_write << 3) | ((uint64_t)(src_factor & 7) << 4) |
                   ((uint64_t)(dst_factor & 7) << 7) |
                   ((uint64_t)(depth_func & 7) << 10) |
                   ((uint64_t)(cull & 3) << 13) |
                   ((uint64_t)(vert_variant & 1) << 15) |
                   ((uint64_t)(frag_variant & 15) << 16) |
                   ((uint64_t)lines << 20);
      return k;
    }
  };
  struct DrawRange {
    uint32_t first, count;
    DrawState state;
    TextureTupleKey textures;
    std::array<float, 16> projection;
    size_t tev_index;
    uint8_t num_stages;
    bool no_at;
  };
  std::vector<DrawRange> draws;
  struct EfbCopy {
    size_t before_draw;
    EfbTexture *target;
    uint32_t x, y, width, height;
    bool clear;
    std::array<float, 4> clear_color;
  };
  std::vector<EfbCopy> efb_copies;
  bool frame_pending = false;
  bool efb_initialized = false;
  bool frame_clear_color = false;
  std::array<float, 4> frame_clear{};
  VulkanTevUniform last_tev{};
  bool last_tev_lit = false;
  uint32_t tev_used = 0;
  double last_wait_ms = 0.0;
  std::unordered_map<uint64_t, VkPipeline> pipelines;

  VkShaderModule vert_modules[VERT_COUNT]{};
  VkShaderModule frag_modules[FRAG_COUNT]{};

  VkBuffer shot_buffer = VK_NULL_HANDLE;
  VkDeviceMemory shot_memory = VK_NULL_HANDLE;
  bool shot_pending = false;
  int shot_index = 0;

  uint64_t frames = 0;
  uint64_t commands_seen = 0;
};

struct VkVertex {
  float pos[3];
  float col[4];
  float uv[4][4];
  float normal[3];
};


// Same matrix the GL renderer uploads as `mvp` (column-major), so both backends
// project identically.

VulkanState g_vk;

void fatal(const char *what, VkResult r) {
  std::cerr << "[VK] " << what << " failed (" << (int)r
            << "); select backend = \"OpenGL\" or \"OpenGLES\"."
            << std::endl;
  std::exit(1);
}

void check(VkResult r, const char *what) {
  if (r != VK_SUCCESS) fatal(what, r);
}

uint32_t find_memory_type(VulkanState &s, uint32_t type_bits,
                          VkMemoryPropertyFlags want,
                          const char *what = "memory allocation") {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(s.phys, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) &&
        (mp.memoryTypes[i].propertyFlags & want) == want)
      return i;
  }
  if (want == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT && type_bits != 0) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      std::cerr << "[VK] warning: DEVICE_LOCAL memory unavailable for " << what
                << "; falling back to first compatible type" << std::endl;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
      if (type_bits & (1u << i)) return i;
    }
  }
  fatal(what, VK_ERROR_FEATURE_NOT_PRESENT);
  return 0;
}

bool create_instance(VulkanState &s) {
  unsigned ext_count = 0;
  if (!SDL_Vulkan_GetInstanceExtensions(s.window, &ext_count, nullptr)) {
    std::cerr << "[VK] SDL_Vulkan_GetInstanceExtensions: " << SDL_GetError()
              << std::endl;
    return false;
  }
  std::vector<const char *> exts(ext_count);
  if (!SDL_Vulkan_GetInstanceExtensions(s.window, &ext_count, exts.data())) {
    std::cerr << "[VK] SDL_Vulkan_GetInstanceExtensions: " << SDL_GetError()
              << std::endl;
    return false;
  }

  // Portability drivers (MoltenVK) need both the extension and the
  // enumerate-portability flag, or instance creation fails with
  // VK_ERROR_INCOMPATIBLE_DRIVER.
  uint32_t avail = 0;
  bool portability = false;
  bool properties2 = false;
  if (vkEnumerateInstanceExtensionProperties(nullptr, &avail, nullptr) == VK_SUCCESS && avail) {
    std::vector<VkExtensionProperties> props(avail);
    if (vkEnumerateInstanceExtensionProperties(nullptr, &avail, props.data()) == VK_SUCCESS) {
      for (uint32_t i = 0; i < avail; ++i) {
        if (std::strcmp(props[i].extensionName, "VK_KHR_portability_enumeration") == 0)
          portability = true;
        if (std::strcmp(props[i].extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) == 0)
          properties2 = true;
      }
    }
  }
  if (portability) exts.push_back("VK_KHR_portability_enumeration");
  if (portability && properties2 &&
      std::none_of(exts.begin(), exts.end(), [](const char *name) {
        return std::strcmp(name, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) == 0;
      }))
    exts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "NWiiRecomp";
  app.apiVersion = VK_API_VERSION_1_0;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &app;
  ci.enabledExtensionCount = (uint32_t)exts.size();
  ci.ppEnabledExtensionNames = exts.data();
  if (portability) ci.flags |= 0x00000001u;  // ENUMERATE_PORTABILITY_BIT_KHR
  check(vkCreateInstance(&ci, nullptr, &s.instance), "vkCreateInstance");
  return true;
}

bool pick_device(VulkanState &s) {
  uint32_t n = 0;
  check(vkEnumeratePhysicalDevices(s.instance, &n, nullptr), "enumerate");
  if (!n) {
    std::cerr << "[VK] no Vulkan physical devices" << std::endl;
    return false;
  }
  std::vector<VkPhysicalDevice> devs(n);
  check(vkEnumeratePhysicalDevices(s.instance, &n, devs.data()), "enumerate");

  int chosen = -1;
  for (uint32_t i = 0; i < n; ++i) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(devs[i], &p);
    std::cout << "[VK] device " << i << ": " << p.deviceName << " (type "
              << (int)p.deviceType << ", api " << VK_VERSION_MAJOR(p.apiVersion)
              << "." << VK_VERSION_MINOR(p.apiVersion) << ")" << std::endl;
    if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) chosen = (int)i;
  }
  if (chosen < 0) {
    std::cerr << "[VK] only CPU (software) Vulkan devices are available; "
                 "refusing to run the Vulkan backend on one"
              << std::endl;
    return false;
  }
  s.phys = devs[(size_t)chosen];
  return true;
}

bool create_device(VulkanState &s) {
  if (!SDL_Vulkan_CreateSurface(s.window, s.instance, &s.surface)) {
    std::cerr << "[VK] SDL_Vulkan_CreateSurface: " << SDL_GetError()
              << std::endl;
    return false;
  }

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(s.phys, &qn, nullptr);
  std::vector<VkQueueFamilyProperties> qs(qn);
  vkGetPhysicalDeviceQueueFamilyProperties(s.phys, &qn, qs.data());
  int fam = -1;
  for (uint32_t i = 0; i < qn; ++i) {
    VkBool32 present = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(s.phys, i, s.surface, &present);
    if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
      fam = (int)i;
      break;
    }
  }
  if (fam < 0) {
    std::cerr << "[VK] no graphics+present queue family" << std::endl;
    return false;
  }
  s.queue_family = (uint32_t)fam;

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = s.queue_family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  std::vector<const char *> dev_exts{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  uint32_t extension_count = 0;
  check(vkEnumerateDeviceExtensionProperties(s.phys, nullptr, &extension_count,
                                              nullptr),
        "device extensions");
  std::vector<VkExtensionProperties> extensions(extension_count);
  check(vkEnumerateDeviceExtensionProperties(s.phys, nullptr, &extension_count,
                                              extensions.data()),
        "device extensions");
  for (const auto &extension : extensions) {
    if (std::strcmp(extension.extensionName, "VK_KHR_portability_subset") == 0)
      dev_exts.push_back("VK_KHR_portability_subset");
  }
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
  dci.ppEnabledExtensionNames = dev_exts.data();
  check(vkCreateDevice(s.phys, &dci, nullptr, &s.device), "vkCreateDevice");
  vkGetDeviceQueue(s.device, s.queue_family, 0, &s.queue);
  return true;
}

VkFormat pick_efb_format(VulkanState &s) {
  for (VkFormat f : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(s.phys, f, &fp);
    const VkFormatFeatureFlags need =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    if ((fp.optimalTilingFeatures & need) == need) return f;
  }
  return VK_FORMAT_UNDEFINED;
}

VkFormat pick_depth_format(VulkanState &s);

bool create_efb(VulkanState &s) {
  s.format = pick_efb_format(s);
  if (s.format == VK_FORMAT_UNDEFINED) {
    std::cerr << "[VK] no RGBA8 format supports EFB sampling and blit"
              << std::endl;
    return false;
  }

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = s.format;
  ici.extent = {kEfbWidth, kEfbHeight, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(s.device, &ici, nullptr, &s.efb_image), "EFB image");

  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(s.device, s.efb_image, &req);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex =
      find_memory_type(s, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(s.device, &mai, nullptr, &s.efb_memory), "EFB memory");
  check(vkBindImageMemory(s.device, s.efb_image, s.efb_memory, 0), "EFB bind");

  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = s.efb_image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = s.format;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  check(vkCreateImageView(s.device, &vci, nullptr, &s.efb_view), "EFB view");

  VkAttachmentDescription att{};
  att.format = s.format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  s.depth_format = pick_depth_format(s);
  if (s.depth_format == VK_FORMAT_UNDEFINED) {
    std::cerr << "[VK] no depth format available for the EFB" << std::endl;
    return false;
  }
  VkImageCreateInfo dci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  dci.imageType = VK_IMAGE_TYPE_2D;
  dci.format = s.depth_format;
  dci.extent = {kEfbWidth, kEfbHeight, 1};
  dci.mipLevels = 1;
  dci.arrayLayers = 1;
  dci.samples = VK_SAMPLE_COUNT_1_BIT;
  dci.tiling = VK_IMAGE_TILING_OPTIMAL;
  dci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
  dci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  dci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(s.device, &dci, nullptr, &s.efb_depth), "EFB depth");
  VkMemoryRequirements dreq;
  vkGetImageMemoryRequirements(s.device, s.efb_depth, &dreq);
  VkMemoryAllocateInfo dmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  dmai.allocationSize = dreq.size;
  dmai.memoryTypeIndex =
      find_memory_type(s, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(s.device, &dmai, nullptr, &s.efb_depth_memory),
        "EFB depth memory");
  check(vkBindImageMemory(s.device, s.efb_depth, s.efb_depth_memory, 0),
        "EFB depth bind");
  VkImageViewCreateInfo dvci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  dvci.image = s.efb_depth;
  dvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  dvci.format = s.depth_format;
  dvci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
  check(vkCreateImageView(s.device, &dvci, nullptr, &s.efb_depth_view),
        "EFB depth view");

  VkAttachmentDescription atts[2]{att, {}};
  atts[1].format = s.depth_format;
  atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
  atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  // A copy can split the frame into several render passes. Preserve depth so
  // later geometry sees the same depth buffer after the split.
  atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  sub.pDepthStencilAttachment = &depth_ref;

  VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = 2;
  rci.pAttachments = atts;
  rci.subpassCount = 1;
  rci.pSubpasses = &sub;
  VkSubpassDependency deps[2]{};
  deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  deps[0].dstSubpass = 0;
  deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  rci.dependencyCount = 2;
  rci.pDependencies = deps;
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.efb_pass), "EFB pass");
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  atts[0].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  atts[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.efb_frame_pass), "EFB frame pass");
  atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.efb_load_pass), "EFB load pass");

  VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fci.renderPass = s.efb_pass;
  VkImageView fb_views[2] = {s.efb_view, s.efb_depth_view};
  fci.attachmentCount = 2;
  fci.pAttachments = fb_views;
  fci.width = kEfbWidth;
  fci.height = kEfbHeight;
  fci.layers = 1;
  check(vkCreateFramebuffer(s.device, &fci, nullptr, &s.efb_framebuffer),
        "EFB framebuffer");
  return true;
}

bool create_swapchain(VulkanState &s) {
  VkSurfaceCapabilitiesKHR caps;
  check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s.phys, s.surface, &caps),
        "surface caps");

  uint32_t nfmt = 0, nmode = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(s.phys, s.surface, &nfmt, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(nfmt);
  if (nfmt)
    vkGetPhysicalDeviceSurfaceFormatsKHR(s.phys, s.surface, &nfmt, fmts.data());
  vkGetPhysicalDeviceSurfacePresentModesKHR(s.phys, s.surface, &nmode, nullptr);
  std::vector<VkPresentModeKHR> modes(nmode);
  if (nmode)
    vkGetPhysicalDeviceSurfacePresentModesKHR(s.phys, s.surface, &nmode,
                                              modes.data());
  if (!nfmt || !nmode) {
    std::cerr << "[VK] surface reports no formats or present modes" << std::endl;
    return false;
  }

  // The present path blits into the swapchain image, so the format must
  // support BLIT_DST, not merely being a colour attachment.
  auto blit_dst = [&](VkFormat f) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(s.phys, f, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
  };
  VkSurfaceFormatKHR fmt = fmts[0];
  bool have_fmt = false;
  for (auto &f : fmts) {
    if ((f.format == VK_FORMAT_B8G8R8A8_UNORM ||
         f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
        blit_dst(f.format)) {
      fmt = f;
      have_fmt = true;
      break;
    }
  }
  if (!have_fmt) {
    for (auto &f : fmts) {
      if (blit_dst(f.format)) {
        fmt = f;
        have_fmt = true;
        break;
      }
    }
  }
  if (!have_fmt) {
    std::cerr << "[VK] no surface format supports BLIT_DST" << std::endl;
    return false;
  }
  VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
  static const bool allow_no_vsync =
      std::getenv("NWII_NO_VSYNC") != nullptr &&
      std::getenv("NWII_HIDDEN_WINDOW") != nullptr;
  if (allow_no_vsync) {
    for (auto m : modes) {
      if (m == VK_PRESENT_MODE_IMMEDIATE_KHR || m == VK_PRESENT_MODE_MAILBOX_KHR) {
        mode = m;
        break;
      }
    }
  }

  VkExtent2D extent = caps.currentExtent;
  if (extent.width == 0xFFFFFFFFu) {
    int w = 0, h = 0;
    SDL_Vulkan_GetDrawableSize(s.window, &w, &h);
    if (w <= 0 || h <= 0) SDL_GetWindowSize(s.window, &w, &h);
    extent.width = (uint32_t)std::max(0, w);
    extent.height = (uint32_t)std::max(0, h);
  }
  if (extent.width == 0 || extent.height == 0) {
    s.swapchain = VK_NULL_HANDLE;
    s.extent = {0, 0};
    return true;
  }
  extent.width = std::clamp(extent.width, caps.minImageExtent.width,
                            caps.maxImageExtent.width);
  extent.height = std::clamp(extent.height, caps.minImageExtent.height,
                             caps.maxImageExtent.height);
  if (extent.width == 0 || extent.height == 0) {
    s.swapchain = VK_NULL_HANDLE;
    s.extent = {0, 0};
    return true;
  }

  uint32_t count = caps.minImageCount + 1;
  if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

  if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
    std::cerr << "[VK] swapchain does not support TRANSFER_DST; the blit "
                 "present path cannot work on this surface"
              << std::endl;
    return false;
  }

  VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  sci.surface = s.surface;
  sci.minImageCount = count;
  sci.imageFormat = fmt.format;
  sci.imageColorSpace = fmt.colorSpace;
  sci.imageExtent = extent;
  sci.imageArrayLayers = 1;
  sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  sci.preTransform = caps.currentTransform;
  sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  sci.presentMode = mode;
  sci.clipped = VK_TRUE;
  check(vkCreateSwapchainKHR(s.device, &sci, nullptr, &s.swapchain),
        "vkCreateSwapchainKHR");

  uint32_t nimg = 0;
  check(vkGetSwapchainImagesKHR(s.device, s.swapchain, &nimg, nullptr), "images");
  s.images.resize(nimg);
  check(vkGetSwapchainImagesKHR(s.device, s.swapchain, &nimg, s.images.data()),
        "images");
  s.sem_draw.resize(nimg, VK_NULL_HANDLE);
  VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (auto &semaphore : s.sem_draw)
    check(vkCreateSemaphore(s.device, &semaphore_info, nullptr, &semaphore),
          "present semaphore");

  s.color_space = fmt.colorSpace;
  s.extent = extent;
  std::cout << "[VK] swapchain " << extent.width << "x" << extent.height << ", "
            << nimg << " images, format " << (int)fmt.format
            << ", present mode " << (int)mode << std::endl;
  return true;
}

void destroy_swapchain(VulkanState &s) {
  // The caller waits for the device before destroying the swapchain.
  for (VkSemaphore semaphore : s.sem_draw)
    vkDestroySemaphore(s.device, semaphore, nullptr);
  s.sem_draw.clear();
  if (s.swapchain) vkDestroySwapchainKHR(s.device, s.swapchain, nullptr);
  s.swapchain = VK_NULL_HANDLE;
  s.images.clear();
}

// Inner rect that preserves 4:3 inside the swapchain; the bars stay black.
VkRect2D letterbox(VkExtent2D dst) {
  const float sx = (float)dst.width / (float)kEfbWidth;
  const float sy = (float)dst.height / (float)kEfbHeight;
  const float scale = std::min(sx, sy);
  const uint32_t w = (uint32_t)((float)kEfbWidth * scale);
  const uint32_t h = (uint32_t)((float)kEfbHeight * scale);
  VkRect2D r{};
  r.extent = {w, h};
  r.offset = {(int32_t)((dst.width - w) / 2), (int32_t)((dst.height - h) / 2)};
  return r;
}

// Same contract as the GL path's NWII_SCREENSHOT: frames are numbered per
// present, so two backends capturing the same index capture the same guest
// frame.
struct ShotConfig {
  const char *prefix;
  int every, from, to;
};

const ShotConfig &shot_config() {
  static const ShotConfig cfg = []() {
    ShotConfig c{std::getenv("NWII_SCREENSHOT"), 300, 0, 0x7fffffff};
    if (const char *e = std::getenv("NWII_SHOT_EVERY")) {
      int v = std::atoi(e);
      if (v > 0) c.every = v;
    }
    if (const char *e = std::getenv("NWII_SHOT_FROM")) c.from = std::atoi(e);
    if (const char *e = std::getenv("NWII_SHOT_TO")) c.to = std::atoi(e);
    return c;
  }();
  return cfg;
}

void write_bmp(const char *path, const uint8_t *pixels, int w, int h,
               VkFormat fmt) {
  FILE *f = std::fopen(path, "wb");
  if (!f) return;
  const uint32_t row = (uint32_t)w * 3u;
  const uint32_t pad = (4u - (row & 3u)) & 3u;
  const uint32_t size = (row + pad) * (uint32_t)h;
  uint8_t head[54] = {0};
  const uint32_t file_size = 54u + size;
  const uint32_t data_offset = 54u;
  const uint32_t dib_size = 40u;
  const int32_t width = w, height = h;
  const uint16_t planes = 1, bpp = 24;
  head[0] = 'B'; head[1] = 'M';
  std::memcpy(&head[2], &file_size, 4);
  std::memcpy(&head[10], &data_offset, 4);
  std::memcpy(&head[14], &dib_size, 4);
  std::memcpy(&head[18], &width, 4);
  std::memcpy(&head[22], &height, 4);
  std::memcpy(&head[26], &planes, 2);
  std::memcpy(&head[28], &bpp, 2);
  std::memcpy(&head[34], &size, 4);
  std::fwrite(head, 1, sizeof(head), f);
  const bool bgra = (fmt == VK_FORMAT_B8G8R8A8_UNORM);
  const uint8_t zero[3] = {0, 0, 0};
  for (int y = h - 1; y >= 0; --y) {
    const uint8_t *p = pixels + (size_t)y * w * 4;
    for (int x = 0; x < w; ++x) {
      const uint8_t *px = p + x * 4;
      const uint8_t bgr[3] = {bgra ? px[0] : px[2], px[1], bgra ? px[2] : px[0]};
      std::fwrite(bgr, 1, 3, f);
    }
    if (pad) std::fwrite(zero, 1, pad, f);
  }
  std::fclose(f);
}

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout from, VkImageLayout to,
                   VkAccessFlags src_access, VkAccessFlags dst_access,
                   VkPipelineStageFlags src_stage,
                   VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {aspect, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1,
                       &b);
}

VkFormat pick_depth_format(VulkanState &s) {
  for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT,
                     VK_FORMAT_D16_UNORM}) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(s.phys, f, &fp);
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
      return f;
  }
  return VK_FORMAT_UNDEFINED;
}

VkPipeline get_pipeline(VulkanState &s, const VulkanState::DrawState &st);

VkShaderModule create_shader_module(VkDevice device, const uint32_t *code,
                                    size_t bytes, const char *label) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes;
  ci.pCode = code;
  VkShaderModule mod = VK_NULL_HANDLE;
  check(vkCreateShaderModule(device, &ci, nullptr, &mod), label);
  return mod;
}

uint8_t select_vert_variant(const VulkanTevUniform &u) {
  for (int i = 0; i < 4; ++i) {
    const int32_t ctrl = u.chan_ctrl[i];
    const bool lit = (ctrl & 2) != 0;
    const bool has_light = ((ctrl & 0x3C) != 0) || ((ctrl & 0x7800) != 0);
    if (lit && has_light) return VulkanState::VERT_FULL;
  }
  return VulkanState::VERT_UNLIT;
}

/** Selects the narrowest TEV SPIR-V shader whose algebraic form matches `u`. */
uint8_t select_frag_variant(const VulkanTevUniform &u) {
  auto eq4 = [](const int32_t v[4], int a, int b, int c, int d) {
    return v[0] == a && v[1] == b && v[2] == c && v[3] == d;
  };
  auto out_r0 = [&](int i) { return u.regs[i][0] == 0 && u.regs[i][1] == 0; };
  auto id_swz = [&](int i) {
    return eq4(u.rswz[i], 0, 1, 2, 3) && eq4(u.tswz[i], 0, 1, 2, 3);
  };
  auto std_op = [&](int i) {
    return eq4(u.cop[i], 0, 0, 0, 1) && eq4(u.aop[i], 0, 0, 0, 1);
  };
  const bool no_at = (u.alpha_control[3] != 0);

  if (u.num_stages == 1) {
    if (u.regs[0][2] == 0 && u.regs[0][3] == 0 && u.texture_flags[0][0] == 0 &&
        out_r0(0) && id_swz(0) && std_op(0) && eq4(u.csel[0], 15, 10, 8, 15) &&
        eq4(u.asel[0], 7, 5, 4, 7)) {
      return no_at ? VulkanState::FRAG_FAST1_TEX0_NO_AT
                   : VulkanState::FRAG_FAST1_TEX0_AT;
    }
    if (no_at && (u.regs[0][2] < 0 || u.regs[0][2] >= 8) && out_r0(0) &&
        eq4(u.rswz[0], 0, 1, 2, 3) && std_op(0) &&
        eq4(u.csel[0], 10, 2, 3, 15) && eq4(u.asel[0], 5, 7, 7, 7)) {
      return VulkanState::FRAG_FAST1_SOLID_NO_AT;
    }
    if (no_at) return VulkanState::FRAG_ST1_NO_AT;
  } else if (u.num_stages == 2) {
    const int map1 = u.regs[1][2];
    if (u.regs[0][2] == 0 && u.regs[0][3] == 0 && u.texture_flags[0][0] == 0 &&
        out_r0(0) && id_swz(0) && std_op(0) && eq4(u.csel[0], 15, 10, 8, 15) &&
        eq4(u.asel[0], 7, 5, 4, 7) && (map1 == 0 || map1 == 1) &&
        u.regs[1][3] == (map1 == 0 ? 0 : 1) && u.texture_flags[1][0] == 0 &&
        out_r0(1) && eq4(u.rswz[1], 0, 1, 2, 3) && std_op(1) &&
        eq4(u.csel[1], 0, 2, 3, 15) && eq4(u.asel[1], 7, 5, 4, 7) &&
        u.color_chan[1][0] == u.color_chan[0][0]) {
      if (map1 == 0 && no_at) return VulkanState::FRAG_FAST2_TINT_MAP0_NO_AT;
      if (map1 == 1) {
        return no_at ? VulkanState::FRAG_FAST2_TINT_MAP1_NO_AT
                     : VulkanState::FRAG_FAST2_TINT_MAP1_AT;
      }
    }
    if (no_at) return VulkanState::FRAG_ST2_NO_AT;
  } else if (u.num_stages == 4 && no_at) {
    if (u.color_chan[0][0] == 7 && u.color_chan[1][0] == 7 &&
        u.color_chan[2][0] == 7 && u.color_chan[3][0] == 7 &&
        u.regs[0][2] == 4 && u.regs[0][3] == 0 && u.texture_flags[0][0] == 1 &&
        out_r0(0) && id_swz(0) && eq4(u.csel[0], 15, 8, 14, 2) &&
        eq4(u.asel[0], 7, 4, 6, 1) && eq4(u.cop[0], 0, 0, 0, 0) &&
        eq4(u.aop[0], 1, 0, 0, 0) && u.regs[1][2] == 3 &&
        u.regs[1][3] == 0 && u.texture_flags[1][0] == 1 && out_r0(1) &&
        id_swz(1) && eq4(u.csel[1], 15, 8, 14, 0) &&
        eq4(u.asel[1], 7, 4, 6, 0) && eq4(u.cop[1], 0, 0, 1, 0) &&
        eq4(u.aop[1], 1, 0, 0, 0) && u.regs[2][2] == 0 &&
        u.regs[2][3] == 3 && u.texture_flags[2][0] == 0 && out_r0(2) &&
        id_swz(2) && eq4(u.csel[2], 15, 8, 12, 0) &&
        eq4(u.asel[2], 4, 7, 7, 0) && eq4(u.cop[2], 0, 0, 0, 1) &&
        eq4(u.aop[2], 0, 0, 0, 1) && (u.regs[3][2] < 0 || u.regs[3][2] >= 8) &&
        out_r0(3) && eq4(u.rswz[3], 0, 1, 2, 3) &&
        eq4(u.csel[3], 1, 0, 14, 15) && eq4(u.asel[3], 7, 6, 6, 7) &&
        eq4(u.cop[3], 0, 0, 0, 1) && eq4(u.aop[3], 0, 0, 0, 1)) {
      return VulkanState::FRAG_FAST4_YUV_NO_AT;
    }
  }
  return no_at ? VulkanState::FRAG_FULL_NO_AT : VulkanState::FRAG_FULL;
}

bool create_pipeline(VulkanState &s) {
  struct ShaderSpec {
    const uint32_t *code;
    size_t bytes;
    const char *label;
  };
  const ShaderSpec vert_specs[VulkanState::VERT_COUNT] = {
      {vk_shaders::kTriangleVert, sizeof(vk_shaders::kTriangleVert), "vertex module"},
      {vk_shaders::kTriangleUnlitVert, sizeof(vk_shaders::kTriangleUnlitVert), "unlit vertex module"},
  };
  const ShaderSpec frag_specs[VulkanState::FRAG_COUNT] = {
      {vk_shaders::kTevFrag, sizeof(vk_shaders::kTevFrag), "fragment module"},
      {vk_shaders::kTevNoAtFrag, sizeof(vk_shaders::kTevNoAtFrag), "fragment no-at"},
      {vk_shaders::kTevSt1NoAtFrag, sizeof(vk_shaders::kTevSt1NoAtFrag), "fragment st1 no-at"},
      {vk_shaders::kTevSt2NoAtFrag, sizeof(vk_shaders::kTevSt2NoAtFrag), "fragment st2 no-at"},
      {vk_shaders::kTevFast1Tex0NoAtFrag, sizeof(vk_shaders::kTevFast1Tex0NoAtFrag), "fragment fast1 tex0 no-at"},
      {vk_shaders::kTevFast1Tex0AtFrag, sizeof(vk_shaders::kTevFast1Tex0AtFrag), "fragment fast1 tex0 at"},
      {vk_shaders::kTevFast1SolidNoAtFrag, sizeof(vk_shaders::kTevFast1SolidNoAtFrag), "fragment fast1 solid no-at"},
      {vk_shaders::kTevFast2TintMap0NoAtFrag, sizeof(vk_shaders::kTevFast2TintMap0NoAtFrag), "fragment fast2 map0 no-at"},
      {vk_shaders::kTevFast2TintMap1NoAtFrag, sizeof(vk_shaders::kTevFast2TintMap1NoAtFrag), "fragment fast2 map1 no-at"},
      {vk_shaders::kTevFast2TintMap1AtFrag, sizeof(vk_shaders::kTevFast2TintMap1AtFrag), "fragment fast2 map1 at"},
      {vk_shaders::kTevFast4YuvNoAtFrag, sizeof(vk_shaders::kTevFast4YuvNoAtFrag), "fragment fast4 yuv no-at"},
  };
  for (size_t i = 0; i < VulkanState::VERT_COUNT; ++i)
    s.vert_modules[i] = create_shader_module(s.device, vert_specs[i].code, vert_specs[i].bytes, vert_specs[i].label);
  for (size_t i = 0; i < VulkanState::FRAG_COUNT; ++i)
    s.frag_modules[i] = create_shader_module(s.device, frag_specs[i].code, frag_specs[i].bytes, frag_specs[i].label);

  VkDescriptorSetLayoutBinding bindings[2]{};
  bindings[0].binding = 1;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[0].descriptorCount = 8;
  bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  bindings[1].binding = 2;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  bindings[1].descriptorCount = 1;
  bindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dsl.bindingCount = 2;
  dsl.pBindings = bindings;
  check(vkCreateDescriptorSetLayout(s.device, &dsl, nullptr, &s.set_layout),
        "descriptor set layout");

  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &s.set_layout;
  VkPushConstantRange projection_range{VK_SHADER_STAGE_VERTEX_BIT, 0, 16 * sizeof(float)};
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &projection_range;
  check(vkCreatePipelineLayout(s.device, &plci, nullptr, &s.pipeline_layout),
        "pipeline layout");

  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(s.phys, &props);
  const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 1);
  s.tev_stride = (sizeof(VulkanTevUniform) + align - 1) / align * align;
  if (sizeof(VulkanTevUniform) > props.limits.maxUniformBufferRange)
    fatal("TEV uniform range unsupported", VK_ERROR_FEATURE_NOT_PRESENT);
  s.staging_align = std::max<VkDeviceSize>(
      props.limits.optimalBufferCopyOffsetAlignment, 16);

  auto alloc_host_buf = [&](VkDeviceSize bytes, VkBufferUsageFlags usage,
                            VkBuffer &buf, VkDeviceMemory &mem, void **mapped,
                            const char *label) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(s.device, &bci, nullptr, &buf), label);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s.device, buf, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = find_memory_type(
        s, req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        label);
    check(vkAllocateMemory(s.device, &mai, nullptr, &mem), label);
    check(vkBindBufferMemory(s.device, buf, mem, 0), label);
    check(vkMapMemory(s.device, mem, 0, VK_WHOLE_SIZE, 0, mapped), label);
  };

  constexpr uint32_t max_sets = 4096;
  VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 * max_sets},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, max_sets}};
  VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool.maxSets = max_sets;
  pool.poolSizeCount = 2;
  pool.pPoolSizes = sizes;

  for (uint32_t fi = 0; fi < kFramesInFlight; ++fi) {
    auto &f = s.frames_ring[fi];
    check(vkCreateDescriptorPool(s.device, &pool, nullptr, &f.tev_pool),
          "TEV descriptor pool");
    alloc_host_buf(s.tev_stride * kMaxTevDraws, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                   f.tev_buffer, f.tev_memory, &f.tev_ptr, "TEV buffer");
    alloc_host_buf(kFrameVbBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                   f.vb, f.vb_memory, &f.vb_ptr, "vertex buffer");
    f.vb_capacity = kFrameVbBytes;
    void *staging_mapped = nullptr;
    alloc_host_buf(kStagingSlabBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                   f.staging_buffer, f.staging_memory, &staging_mapped,
                   "staging slab");
    f.staging_ptr = static_cast<uint8_t *>(staging_mapped);
    f.staging_capacity = kStagingSlabBytes;
  }

  return true;
}

VulkanState::FrameSlot &active_slot(VulkanState &s) {
  return s.frames_ring[s.cur_frame];
}

void tex_pool_free(VulkanState &s, const SubAlloc &a);

void wait_and_recycle_slot(VulkanState &s, uint32_t fi) {
  auto &f = s.frames_ring[fi];
  using clock = std::chrono::steady_clock;
  const auto w0 = clock::now();
  check(vkWaitForFences(s.device, 1, &f.fence, VK_TRUE, 5000000000ull),
        "frame fence wait");
  const auto w1 = clock::now();
  s.last_wait_ms = std::chrono::duration<double, std::milli>(w1 - w0).count();
  for (const auto &r : f.retired) {
    if (r.sampler) vkDestroySampler(s.device, r.sampler, nullptr);
    if (r.view) vkDestroyImageView(s.device, r.view, nullptr);
    if (r.image) vkDestroyImage(s.device, r.image, nullptr);
    if (r.alloc.slab >= 0) tex_pool_free(s, r.alloc);
    if (r.own_memory) vkFreeMemory(s.device, r.own_memory, nullptr);
  }
  f.retired.clear();
  for (const auto &o : f.overflow_uploads) {
    vkDestroyBuffer(s.device, o.buffer, nullptr);
    vkFreeMemory(s.device, o.memory, nullptr);
  }
  f.overflow_uploads.clear();
  f.uploads.clear();
  f.staging_used = 0;
  if (f.reset_pool || f.tex_sets.size() >= 2048) {
    check(vkResetDescriptorPool(s.device, f.tev_pool, 0), "TEV pool reset");
    f.tex_sets.clear();
    f.reset_pool = false;
  }
}

void ensure_slot_ready(VulkanState &s) {
  if (!s.slot_ready) {
    wait_and_recycle_slot(s, s.cur_frame);
    s.slot_ready = true;
  }
}

SubAlloc tex_pool_alloc(VulkanState &s, const VkMemoryRequirements &req) {
  const uint32_t type_idx = find_memory_type(
      s, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      "texture pool");
  const VkDeviceSize align = std::max<VkDeviceSize>(req.alignment, 1);
  for (size_t si = 0; si < s.tex_slabs.size(); ++si) {
    auto &slab = s.tex_slabs[si];
    if (slab.type_index != type_idx) continue;
    for (size_t fi = 0; fi < slab.free_spans.size(); ++fi) {
      const MemSpan span = slab.free_spans[fi];
      const VkDeviceSize aligned = (span.offset + align - 1) & ~(align - 1);
      if (aligned + req.size <= span.offset + span.size) {
        const VkDeviceSize tail_start = aligned + req.size;
        const VkDeviceSize tail_size = (span.offset + span.size) - tail_start;
        slab.free_spans.erase(slab.free_spans.begin() + (ptrdiff_t)fi);
        size_t ins_at = fi;
        if (aligned > span.offset) {
          slab.free_spans.insert(slab.free_spans.begin() + (ptrdiff_t)ins_at++,
                                 {span.offset, aligned - span.offset});
        }
        if (tail_size > 0) {
          slab.free_spans.insert(slab.free_spans.begin() + (ptrdiff_t)ins_at,
                                 {tail_start, tail_size});
        }
        return {(int)si, slab.memory, aligned, req.size};
      }
    }
  }
  const VkDeviceSize slab_bytes = std::max(kTexturePoolSlabBytes, req.size);
  MemSlab slab;
  slab.type_index = type_idx;
  slab.size = slab_bytes;
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = slab_bytes;
  mai.memoryTypeIndex = type_idx;
  check(vkAllocateMemory(s.device, &mai, nullptr, &slab.memory),
        "texture pool slab");
  if (slab_bytes > req.size)
    slab.free_spans.push_back({req.size, slab_bytes - req.size});
  const int idx = (int)s.tex_slabs.size();
  s.tex_slabs.push_back(std::move(slab));
  return {idx, s.tex_slabs[(size_t)idx].memory, 0, req.size};
}

void tex_pool_free(VulkanState &s, const SubAlloc &a) {
  if (a.slab < 0 || (size_t)a.slab >= s.tex_slabs.size() || !a.size) return;
  auto &spans = s.tex_slabs[(size_t)a.slab].free_spans;
  auto it = std::lower_bound(
      spans.begin(), spans.end(), a.offset,
      [](const MemSpan &sp, VkDeviceSize off) { return sp.offset < off; });
  it = spans.insert(it, {a.offset, a.size});
  if (it != spans.begin()) {
    auto prev = std::prev(it);
    if (prev->offset + prev->size == it->offset) {
      prev->size += it->size;
      spans.erase(it);
      it = prev;
    }
  }
  auto next = std::next(it);
  if (next != spans.end() && it->offset + it->size == next->offset) {
    it->size += next->size;
    spans.erase(next);
  }
}

void append_vertex(VulkanState &s, const VertexData &v) {
  auto &slot = active_slot(s);
  if (!slot.vb_ptr) return;
  if ((VkDeviceSize)(s.vb_used + 1) * sizeof(VkVertex) > slot.vb_capacity) return;
  VkVertex *dst = static_cast<VkVertex *>(slot.vb_ptr) + s.vb_used;
  float x = v.pos[0], y = v.pos[1], z = v.pos[2];
  if (!v.pre_xf) {
    // Object space: apply the per-draw position matrix, as the GL renderer
    // does. Without it these vertices land in clip space untransformed and the
    // draw disappears.
    const uint32_t base = (uint32_t)v.posMtxIdx * 4u;
    const float *m = g_state.posMatrices;
    if (v.has_pos && base + 12u <= 256u) {
      dst->pos[0] = x * m[base + 0] + y * m[base + 1] + z * m[base + 2] + m[base + 3];
      dst->pos[1] = x * m[base + 4] + y * m[base + 5] + z * m[base + 6] + m[base + 7];
      dst->pos[2] = x * m[base + 8] + y * m[base + 9] + z * m[base + 10] + m[base + 11];
    } else {
      dst->pos[0] = x;
      dst->pos[1] = y;
      dst->pos[2] = z;
    }
  } else {
    dst->pos[0] = x;
    dst->pos[1] = y;
    dst->pos[2] = z;
  }
  // Match the GL renderer's screen-space convention. Orthographic UI draws
  // bypass depth but still pass through clip-space Z clipping in Vulkan.
  if (!g_state.projSet || g_state.projType != 0)
    dst->pos[2] = 0.0f;
  if (v.has_color) {
    dst->col[0] = v.color[0];
    dst->col[1] = v.color[1];
    dst->col[2] = v.color[2];
    dst->col[3] = v.color[3];
  } else {
    dst->col[0] = dst->col[1] = dst->col[2] = dst->col[3] = 1.0f;
  }
  std::fill(std::begin(dst->normal), std::end(dst->normal), 0.f);
  if (v.has_norm) {
    const unsigned base = 3 * (v.posMtxIdx & 31);
    if (!v.pre_xf && base + 9 <= 96) {
      for (int row = 0; row < 3; ++row)
        dst->normal[row] = v.norm[0] * g_state.normalMatrices[base + row * 3] +
                           v.norm[1] * g_state.normalMatrices[base + row * 3 + 1] +
                           v.norm[2] * g_state.normalMatrices[base + row * 3 + 2];
    } else {
      std::copy(std::begin(v.norm), std::end(v.norm), std::begin(dst->normal));
    }
  }
  for (unsigned t = 0; t < 8; ++t) {
    const auto uv = VulkanTextureCoord(g_state, v, t);
    dst->uv[t >> 1][(t & 1) * 2 + 0] = uv[0];
    dst->uv[t >> 1][(t & 1) * 2 + 1] = uv[1];
  }
  ++s.vb_used;
}

// Same primitive expansion as the GL renderer's EmitPrimitive.
VulkanState::DrawState snapshot_state() {
  VulkanState::DrawState st;
  const uint32_t cm = g_state.bp[0x41];
  st.blend = (cm & 1) != 0;
  st.subtract = ((cm >> 11) & 1) != 0;
  st.dst_factor = (uint8_t)((cm >> 5) & 7);
  st.src_factor = (uint8_t)((cm >> 8) & 7);
  const bool perspective = g_state.projSet &&
                           g_state.projType == 0;
  // Orthographic draws bypass depth, as in the GL renderer: the ortho depth
  // mapping is not faithful enough and stale depth displaces UI quads.
  if (perspective) {
    st.depth_test = g_state.zMode.enable != 0;
    st.depth_write = g_state.zMode.update != 0;
    st.depth_func = g_state.zMode.func;
  } else {
    st.depth_test = false;
    st.depth_write = true;
  }
  st.cull = g_state.cullMode;
  return st;
}

VkSamplerAddressMode wrap_mode(uint8_t m) {
  switch (m & 3) {
  case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
  case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
  default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  }
}

uint32_t normalize_gx_phys_addr(uint32_t addr) {
  return addr & 0x1FFFFFFFu;
}

uint32_t ram_span_bytes(const CPUContext &ctx, uint32_t addr, uint32_t want) {
  (void)ctx;
  const uint32_t p = addr & 0x3FFFFFFFu;
  if (p < 0x01800000u) return std::min(want, 0x01800000u - p);
  if (p >= 0x10000000u && p < 0x14000000u)
    return std::min(want, 0x14000000u - p);
  return 0;
}

uint32_t hash_guest_ram(const CPUContext &ctx, uint32_t addr, uint32_t want) {
  const uint32_t span = ram_span_bytes(ctx, addr, want);
  const uint8_t *p = span ? ctx.mmu.get_ptr(addr) : nullptr;
  if (!p) return 0;
  uint32_t hash = 2166136261u;
  const uint32_t prefix = std::min<uint32_t>(span, 64u);
  for (uint32_t i = 0; i + 4 <= prefix; i += 4) {
    uint32_t w;
    std::memcpy(&w, p + i, 4);
    hash = (hash ^ w) * 16777619u;
  }
  const uint32_t stride = span > 32u * 4096u ? span / 4096u : 32u;
  for (uint32_t off = prefix; off + 4 <= span; off += stride) {
    uint32_t w;
    std::memcpy(&w, p + off, 4);
    hash = (hash ^ w) * 16777619u;
  }
  return hash;
}

void create_image_view(VulkanState &s, TextureEntry &out, VkFormat format) {
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = out.image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = format;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  check(vkCreateImageView(s.device, &vci, nullptr, &out.view), "texture view");
}

void configure_texture(VulkanState &s, TextureEntry &out, VkFormat format,
                       uint8_t wrap_s, uint8_t wrap_t) {
  create_image_view(s, out, format);

  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = wrap_mode(wrap_s);
  sci.addressModeV = wrap_mode(wrap_t);
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  check(vkCreateSampler(s.device, &sci, nullptr, &out.sampler), "sampler");
}

VkSampler get_efb_sampler(VulkanState &s, uint8_t wrap_s, uint8_t wrap_t) {
  const uint8_t ws = (wrap_s & 3) > 2 ? 0 : (wrap_s & 3);
  const uint8_t wt = (wrap_t & 3) > 2 ? 0 : (wrap_t & 3);
  VkSampler &cached = s.efb_samplers[ws][wt];
  if (cached != VK_NULL_HANDLE) return cached;
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = wrap_mode(ws);
  sci.addressModeV = wrap_mode(wt);
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  check(vkCreateSampler(s.device, &sci, nullptr, &cached), "EFB sampler");
  return cached;
}

// Upload RGBA8 pixels using the active frame's linear staging slab and pooled
// device-local texture memory.
bool upload_texture(VulkanState &s, TextureEntry &out, const void *pixels,
                    uint32_t width, uint32_t height, uint8_t wrap_s,
                    uint8_t wrap_t) {
  ensure_slot_ready(s);
  auto &slot = active_slot(s);
  const VkDeviceSize byte_size = (VkDeviceSize)width * height * 4;
  const VkDeviceSize align = std::max<VkDeviceSize>(s.staging_align, 4);
  const VkDeviceSize aligned_off = (slot.staging_used + align - 1) & ~(align - 1);
  VkBuffer src_buf = VK_NULL_HANDLE;
  VkDeviceSize src_off = 0;
  if (slot.staging_ptr && aligned_off + byte_size <= slot.staging_capacity) {
    std::memcpy(slot.staging_ptr + aligned_off, pixels, (size_t)byte_size);
    src_buf = slot.staging_buffer;
    src_off = aligned_off;
    slot.staging_used = aligned_off + byte_size;
  } else {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = byte_size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    check(vkCreateBuffer(s.device, &bci, nullptr, &staging), "staging buffer");
    VkMemoryRequirements sreq;
    vkGetBufferMemoryRequirements(s.device, staging, &sreq);
    VkMemoryAllocateInfo smai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    smai.allocationSize = sreq.size;
    smai.memoryTypeIndex = find_memory_type(
        s, sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        "staging mem");
    check(vkAllocateMemory(s.device, &smai, nullptr, &staging_memory), "staging mem");
    check(vkBindBufferMemory(s.device, staging, staging_memory, 0), "staging bind");
    void *mapped = nullptr;
    check(vkMapMemory(s.device, staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped),
          "staging map");
    std::memcpy(mapped, pixels, (size_t)byte_size);
    vkUnmapMemory(s.device, staging_memory);
    src_buf = staging;
    slot.overflow_uploads.push_back({staging, staging_memory});
  }

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = VK_FORMAT_R8G8B8A8_UNORM;
  ici.extent = {width, height, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(s.device, &ici, nullptr, &out.image), "texture image");
  VkMemoryRequirements ireq;
  vkGetImageMemoryRequirements(s.device, out.image, &ireq);
  out.alloc = tex_pool_alloc(s, ireq);
  check(vkBindImageMemory(s.device, out.image, out.alloc.memory, out.alloc.offset),
        "texture bind");

  // The copy is recorded into the frame's command buffer ahead of the draws.
  slot.uploads.push_back({src_buf, src_off, out.image, width, height});

  configure_texture(s, out, VK_FORMAT_R8G8B8A8_UNORM, wrap_s, wrap_t);

  out.width = width;
  out.height = height;
  out.last_used = s.frames;
  return true;
}

EfbTexture *get_efb_texture(VulkanState &s, uint32_t address,
                            uint32_t width, uint32_t height) {
  const uint32_t key = normalize_gx_phys_addr(address);
  const uint32_t ram_bytes = width * height * 2u;
  const uint32_t ram_hash = runtime::g_ctx_ptr
      ? hash_guest_ram(*runtime::g_ctx_ptr, key, ram_bytes)
      : 0u;
  auto it = s.efb_by_address.find(key);
  if (it != s.efb_by_address.end() && it->second->texture.width == width &&
      it->second->texture.height == height) {
    it->second->ram_addr = key;
    it->second->ram_bytes = ram_bytes;
    it->second->ram_hash = ram_hash;
    return it->second;
  }
  auto entry = std::make_unique<EfbTexture>();
  TextureEntry &out = entry->texture;
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = s.format;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  check(vkCreateImage(s.device, &info, nullptr, &out.image), "EFB copy image");
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(s.device, out.image, &req);
  VkMemoryAllocateInfo mem{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mem.allocationSize = req.size;
  mem.memoryTypeIndex = find_memory_type(s, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(s.device, &mem, nullptr, &out.memory), "EFB copy memory");
  check(vkBindImageMemory(s.device, out.image, out.memory, 0), "EFB copy bind");
  create_image_view(s, out, s.format);
  out.width = width;
  out.height = height;
  entry->ram_addr = key;
  entry->ram_bytes = ram_bytes;
  entry->ram_hash = ram_hash;
  EfbTexture *result = entry.get();
  s.efb_textures.push_back(std::move(entry));
  s.efb_by_address[key] = result;
  return result;
}

bool stage_reads_texture(const TEVStage &st) {
  return st.colorInA == 8 || st.colorInA == 9 ||
         st.colorInB == 8 || st.colorInB == 9 ||
         st.colorInC == 8 || st.colorInC == 9 ||
         st.colorInD == 8 || st.colorInD == 9 ||
         st.alphaInA == 4 || st.alphaInB == 4 ||
         st.alphaInC == 4 || st.alphaInD == 4;
}

BoundTexture ensure_texture(VulkanState &s, unsigned map) {
  static const bool no_tex = std::getenv("NWII_NOTEX") != nullptr;
  if (no_tex || map >= 8 || !runtime::g_ctx_ptr)
    return {s.white_texture.view, s.white_texture.sampler};
  const auto &stage = g_state.texStages[map];
  if (!stage.base_addr || !stage.width || !stage.height)
    return {s.white_texture.view, s.white_texture.sampler};

  const uint32_t phys = normalize_gx_phys_addr(stage.base_addr);
  auto efb = s.efb_by_address.find(phys);
  if (efb != s.efb_by_address.end()) {
    const uint32_t cur_hash = hash_guest_ram(
        *runtime::g_ctx_ptr, stage.base_addr, efb->second->ram_bytes);
    if (cur_hash == efb->second->ram_hash) {
      return {efb->second->texture.view,
              get_efb_sampler(s, stage.wrap_s, stage.wrap_t)};
    }
    // Guest RAM at this EFB address was modified by CPU writes: retire the
    // stale EFB copy mapping and decode the updated CPU texture instead.
    s.efb_by_address.erase(efb);
  }

  // Match the GL cache's sampled guest-data and TLUT hash. Address alone is
  // insufficient for movie planes and other textures updated in guest RAM.
  const uint32_t size = hle::texture_data_size(stage.width, stage.height, stage.format);
  uint32_t hash = hash_guest_ram(*runtime::g_ctx_ptr, stage.base_addr, size);
  uint32_t entries = stage.format == 8 ? 16 : stage.format == 9 ? 256 :
                     stage.format == 10 ? 16384 : 0;
  if (stage.tlut_offset < sizeof(g_state.tlutMem)) {
    const uint32_t bytes = std::min<uint32_t>(entries * 2,
        sizeof(g_state.tlutMem) - stage.tlut_offset);
    const uint8_t *p = g_state.tlutMem + stage.tlut_offset;
    uint32_t off = 0;
    for (; off + 4 <= bytes; off += 4) {
      uint32_t w; std::memcpy(&w, p + off, 4);
      hash = (hash ^ w) * 16777619u;
    }
    for (; off < bytes; ++off) hash = (hash ^ p[off]) * 16777619u;
  }
  VulkanTextureKey key{{phys, stage.width, stage.height, stage.format,
                        stage.tlut_offset, stage.tlut_format, hash},
                       stage.wrap_s, stage.wrap_t};
  auto it = s.textures.find(key);
  if (it != s.textures.end()) {
    it->second.last_used = s.frames;
    return {it->second.view, it->second.sampler};
  }

  Image img = hle::decode_texture_image(*runtime::g_ctx_ptr, stage);
  TextureEntry entry;
  if (!img.data || !upload_texture(s, entry, img.data, (uint32_t)img.width,
                                   (uint32_t)img.height, stage.wrap_s,
                                   stage.wrap_t)) {
    UnloadImage(img);
    return {s.white_texture.view, s.white_texture.sampler};
  }
  UnloadImage(img);
  entry.format = stage.format;
  auto ins = s.textures.emplace(key, entry);
  return {ins.first->second.view, ins.first->second.sampler};
}

void append_draw(VulkanState &s, const GXCommand &c,
                 const VulkanState::DrawState &st) {
  const auto &v = c.vertices;
  const size_t n = v.size();
  const bool lines = c.prim_type == 0xA8 || c.prim_type == 0xB0;
  if (n < (lines ? 2u : 3u)) {
    static const int slot_small = NWII_DIAG_SLOT("vk.small_prim", diag::Kind::Info);
    diag::bump(slot_small);
    return;
  }
  uint32_t emit_verts = 0;
  switch (c.prim_type) {
  case 0x80:
  case 0x88: emit_verts = static_cast<uint32_t>((n / 4) * 6); break;
  case 0x90: emit_verts = static_cast<uint32_t>((n / 3) * 3); break;
  case 0x98:
  case 0xA0: emit_verts = static_cast<uint32_t>((n - 2) * 3); break;
  case 0xA8: emit_verts = static_cast<uint32_t>((n / 2) * 2); break;
  case 0xB0: emit_verts = static_cast<uint32_t>((n - 1) * 2); break;
  default:
    // Primitive types this expansion does not cover are reported once by kind
    // rather than dropped silently; an unexpanded draw is a missing picture,
    // and a silent one reads as a rendering bug elsewhere.
    {
      static bool seen[256] = {false};
      if (!seen[c.prim_type]) {
        seen[c.prim_type] = true;
        std::printf("[VK] primitive 0x%02x not expanded (%zu verts); draw skipped\n",
                    (unsigned)c.prim_type, n);
      }
    }
    return;
  }
  if (emit_verts == 0) return;
  auto &slot = active_slot(s);
  if ((VkDeviceSize)(s.vb_used + emit_verts) * sizeof(VkVertex) > slot.vb_capacity) {
    static const int slot_vb = NWII_DIAG_SLOT("vk.vb_overflow", diag::Kind::Warn);
    diag::bump(slot_vb);
    return;
  }
  const uint32_t first = s.vb_used;
  switch (c.prim_type) {
  case 0x80:
  case 0x88:
    for (size_t i = 0; i + 3 < n; i += 4) {
      append_vertex(s, v[i]); append_vertex(s, v[i + 1]); append_vertex(s, v[i + 2]);
      append_vertex(s, v[i + 2]); append_vertex(s, v[i + 3]); append_vertex(s, v[i]);
    }
    break;
  case 0x90:
    for (size_t i = 0; i + 2 < n; i += 3) {
      append_vertex(s, v[i]); append_vertex(s, v[i + 1]); append_vertex(s, v[i + 2]);
    }
    break;
  case 0x98:
    for (size_t i = 2; i < n; ++i) {
      if (i & 1) {
        append_vertex(s, v[i - 1]); append_vertex(s, v[i - 2]); append_vertex(s, v[i]);
      } else {
        append_vertex(s, v[i - 2]); append_vertex(s, v[i - 1]); append_vertex(s, v[i]);
      }
    }
    break;
  case 0xA0:
    for (size_t i = 1; i + 1 < n; ++i) {
      append_vertex(s, v[0]); append_vertex(s, v[i]); append_vertex(s, v[i + 1]);
    }
    break;
  case 0xA8:
    for (size_t i = 0; i + 1 < n; i += 2) {
      append_vertex(s, v[i]); append_vertex(s, v[i + 1]);
    }
    break;
  case 0xB0:
    for (size_t i = 1; i < n; ++i) {
      append_vertex(s, v[i - 1]); append_vertex(s, v[i]);
    }
    break;
  }
  const uint32_t count = s.vb_used - first;
  if (count) {
    static const bool trace = std::getenv("NWII_VK_DRAWLOG") != nullptr;
    static unsigned logged = 0;
    if (trace && logged++ < 80) {
      const auto &t = g_state.texStages[0];
      const auto &v0 = c.vertices[0];
      std::fprintf(stderr, "[VKDRAW] frame=%llu n=%zu tex=%08x %ux%u f=%u map=%u pos=%.2f,%.2f,%.2f uv=%.3f,%.3f xf=%d proj=%d type=%u bp00=%06x f3=%06x c0=%06x c1=%06x\n",
                   (unsigned long long)g_stat_frames, n, t.base_addr, t.width,
                   t.height, t.format, g_state.tevStages[0].texMap,
                   v0.pos[0],v0.pos[1],v0.pos[2],v0.tex[0][0],v0.tex[0][1],
                   v0.pre_xf, g_state.projSet, g_state.projType,
                   g_state.bp[0],g_state.bp[0xf3],g_state.bp[0xc0],g_state.bp[0xc1]);
      if (logged == 1) {
        std::fprintf(stderr, "[VKDRAW] projection %.6f %.6f %.6f %.6f %.6f %.6f\n",
                     g_state.projection[0], g_state.projection[1], g_state.projection[2],
                     g_state.projection[3], g_state.projection[4], g_state.projection[5]);
        for (const auto &v : c.vertices)
          std::fprintf(stderr, "[VKDRAW] v %.3f %.3f %.3f uv %.3f %.3f\n",
                       v.pos[0],v.pos[1],v.pos[2],v.tex[0][0],v.tex[0][1]);
      }
    }
    TextureTupleKey tex_tuple;
    tex_tuple.views.fill(s.white_texture.view);
    tex_tuple.samplers.fill(s.white_texture.sampler);
    const unsigned stages = std::clamp<unsigned>(g_state.numTevStages, 1, 16);
    for (unsigned i = 0; i < stages; ++i) {
      if (!stage_reads_texture(g_state.tevStages[i])) continue;
      unsigned map = g_state.tevStages[i].texMap;
      if (map < 8) {
        const BoundTexture bt = ensure_texture(s, map);
        tex_tuple.views[map] = bt.view;
        tex_tuple.samplers[map] = bt.sampler;
      }
    }
    const std::array<float, 16> proj = VulkanProjection(g_state);
    const VulkanTevUniform tev_u = MakeVulkanTevUniform(
        g_state, Config::get().game_profile.chroma_bias_i8);
    VulkanState::DrawState eff_st = st;
    eff_st.lines = lines;
    eff_st.vert_variant = select_vert_variant(tev_u);
    eff_st.frag_variant = select_frag_variant(tev_u);
    const bool lit = (eff_st.vert_variant == VulkanState::VERT_FULL);
    const bool matches_last =
        s.tev_used > 0 && (!lit || s.last_tev_lit) &&
        ActiveTevUniformEqual(s.last_tev, tev_u, lit);
    const bool copy_between = !s.efb_copies.empty() &&
                              s.efb_copies.back().before_draw == s.draws.size();
    if (!copy_between && !s.draws.empty()) {
      auto &prev = s.draws.back();
      if (prev.first + prev.count == first && prev.state == eff_st &&
          prev.projection == proj && prev.textures == tex_tuple &&
          matches_last && prev.tev_index + 1 == s.tev_used) {
        prev.count += count;
        return;
      }
    }
    size_t tev_index = 0;
    if (matches_last) {
      tev_index = s.tev_used - 1;
    } else {
      if (s.tev_used >= kMaxTevDraws)
        fatal("TEV draw capacity exceeded", VK_ERROR_OUT_OF_POOL_MEMORY);
      tev_index = s.tev_used++;
      s.last_tev = tev_u;
      s.last_tev_lit = lit;
      CopyActiveTevUniform(
          static_cast<char *>(slot.tev_ptr) + tev_index * s.tev_stride, tev_u, lit);
    }
    s.draws.push_back({first, count, eff_st, tex_tuple, proj, tev_index,
                       static_cast<uint8_t>(tev_u.num_stages),
                       tev_u.alpha_control[3] != 0});
  }
}

bool init_once(VulkanState &s) {
  if (s.inited) return true;
  if (!s.window) return false;
  if (!create_instance(s)) return false;
  if (!pick_device(s)) return false;
  if (!create_device(s)) return false;

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = s.queue_family;
  check(vkCreateCommandPool(s.device, &pci, nullptr, &s.pool), "command pool");

  VkCommandBuffer cmds[kFramesInFlight]{};
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = s.pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = kFramesInFlight;
  check(vkAllocateCommandBuffers(s.device, &cai, cmds), "command buffers");

  VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  for (uint32_t fi = 0; fi < kFramesInFlight; ++fi) {
    s.frames_ring[fi].cmd = cmds[fi];
    check(vkCreateSemaphore(s.device, &semi, nullptr, &s.frames_ring[fi].sem_image),
          "semaphore");
    check(vkCreateFence(s.device, &fci, nullptr, &s.frames_ring[fi].fence),
          "fence");
  }

  if (!create_efb(s)) return false;
  if (!create_pipeline(s)) return false;
  s.cur_frame = 0;
  s.slot_ready = true;
  {
    const uint8_t white[4] = {255, 255, 255, 255};
    if (!upload_texture(s, s.white_texture, white, 1, 1, 0, 0)) return false;
  }
  if (!create_swapchain(s)) return false;

  VkPhysicalDeviceProperties p;
  vkGetPhysicalDeviceProperties(s.phys, &p);
  std::cout << "[VK] " << p.deviceName << ", api "
            << VK_VERSION_MAJOR(p.apiVersion) << "."
            << VK_VERSION_MINOR(p.apiVersion)
            << "; EFB 640x480, draws from the GX command stream, present by "
               "blit"
            << std::endl;
  s.inited = true;
  return true;
}

void destroy_vulkan(VulkanState &s) {
  if (!s.device && !s.instance) return;
  if (s.device) vkDeviceWaitIdle(s.device);
  destroy_swapchain(s);
  for (auto &f : s.frames_ring) {
    for (const auto &r : f.retired) {
      if (r.sampler) vkDestroySampler(s.device, r.sampler, nullptr);
      if (r.view) vkDestroyImageView(s.device, r.view, nullptr);
      if (r.image) vkDestroyImage(s.device, r.image, nullptr);
    }
    f.retired.clear();
    for (const auto &o : f.overflow_uploads) {
      if (o.buffer) vkDestroyBuffer(s.device, o.buffer, nullptr);
      if (o.memory) vkFreeMemory(s.device, o.memory, nullptr);
    }
    f.overflow_uploads.clear();
    if (f.staging_ptr && f.staging_memory) vkUnmapMemory(s.device, f.staging_memory);
    if (f.staging_buffer) vkDestroyBuffer(s.device, f.staging_buffer, nullptr);
    if (f.staging_memory) vkFreeMemory(s.device, f.staging_memory, nullptr);
    if (f.tev_ptr && f.tev_memory) vkUnmapMemory(s.device, f.tev_memory);
    if (f.tev_buffer) vkDestroyBuffer(s.device, f.tev_buffer, nullptr);
    if (f.tev_memory) vkFreeMemory(s.device, f.tev_memory, nullptr);
    if (f.vb_ptr && f.vb_memory) vkUnmapMemory(s.device, f.vb_memory);
    if (f.vb) vkDestroyBuffer(s.device, f.vb, nullptr);
    if (f.vb_memory) vkFreeMemory(s.device, f.vb_memory, nullptr);
    if (f.tev_pool) vkDestroyDescriptorPool(s.device, f.tev_pool, nullptr);
    if (f.fence) vkDestroyFence(s.device, f.fence, nullptr);
    if (f.sem_image) vkDestroySemaphore(s.device, f.sem_image, nullptr);
  }
  for (auto &p : s.pipelines)
    if (p.second) vkDestroyPipeline(s.device, p.second, nullptr);
  s.pipelines.clear();
  for (auto &m : s.vert_modules)
    if (m) vkDestroyShaderModule(s.device, m, nullptr);
  for (auto &m : s.frag_modules)
    if (m) vkDestroyShaderModule(s.device, m, nullptr);
  if (s.pipeline_layout) vkDestroyPipelineLayout(s.device, s.pipeline_layout, nullptr);
  if (s.set_layout) vkDestroyDescriptorSetLayout(s.device, s.set_layout, nullptr);
  if (s.shot_buffer) vkDestroyBuffer(s.device, s.shot_buffer, nullptr);
  if (s.shot_memory) vkFreeMemory(s.device, s.shot_memory, nullptr);
  for (auto &row : s.efb_samplers)
    for (VkSampler &smp : row)
      if (smp) vkDestroySampler(s.device, smp, nullptr);
  if (s.white_texture.sampler) vkDestroySampler(s.device, s.white_texture.sampler, nullptr);
  if (s.white_texture.view) vkDestroyImageView(s.device, s.white_texture.view, nullptr);
  if (s.white_texture.image) vkDestroyImage(s.device, s.white_texture.image, nullptr);
  for (auto &item : s.textures) {
    if (item.second.sampler) vkDestroySampler(s.device, item.second.sampler, nullptr);
    if (item.second.view) vkDestroyImageView(s.device, item.second.view, nullptr);
    if (item.second.image) vkDestroyImage(s.device, item.second.image, nullptr);
  }
  s.textures.clear();
  for (auto &efb : s.efb_textures) {
    auto &t = efb->texture;
    if (t.sampler) vkDestroySampler(s.device, t.sampler, nullptr);
    if (t.view) vkDestroyImageView(s.device, t.view, nullptr);
    if (t.image) vkDestroyImage(s.device, t.image, nullptr);
    if (t.memory) vkFreeMemory(s.device, t.memory, nullptr);
  }
  s.efb_textures.clear();
  s.efb_by_address.clear();
  for (auto &slab : s.tex_slabs)
    if (slab.memory) vkFreeMemory(s.device, slab.memory, nullptr);
  s.tex_slabs.clear();
  if (s.efb_framebuffer) vkDestroyFramebuffer(s.device, s.efb_framebuffer, nullptr);
  if (s.efb_load_pass) vkDestroyRenderPass(s.device, s.efb_load_pass, nullptr);
  if (s.efb_frame_pass) vkDestroyRenderPass(s.device, s.efb_frame_pass, nullptr);
  if (s.efb_pass) vkDestroyRenderPass(s.device, s.efb_pass, nullptr);
  if (s.efb_depth_view) vkDestroyImageView(s.device, s.efb_depth_view, nullptr);
  if (s.efb_depth) vkDestroyImage(s.device, s.efb_depth, nullptr);
  if (s.efb_depth_memory) vkFreeMemory(s.device, s.efb_depth_memory, nullptr);
  if (s.efb_view) vkDestroyImageView(s.device, s.efb_view, nullptr);
  if (s.efb_image) vkDestroyImage(s.device, s.efb_image, nullptr);
  if (s.efb_memory) vkFreeMemory(s.device, s.efb_memory, nullptr);
  if (s.pool) vkDestroyCommandPool(s.device, s.pool, nullptr);
  if (s.device) vkDestroyDevice(s.device, nullptr);
  if (s.surface) vkDestroySurfaceKHR(s.instance, s.surface, nullptr);
  if (s.instance) vkDestroyInstance(s.instance, nullptr);
  s = VulkanState{};
}

VkDescriptorSet get_texture_set(VulkanState &s, VulkanState::FrameSlot &slot,
                                const TextureTupleKey &key) {
  auto it = slot.tex_sets.find(key);
  if (it != slot.tex_sets.end()) return it->second;
  if (slot.tex_sets.size() >= 4096)
    fatal("TEV descriptor set capacity exceeded", VK_ERROR_OUT_OF_POOL_MEMORY);
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  alloc.descriptorPool = slot.tev_pool;
  alloc.descriptorSetCount = 1;
  alloc.pSetLayouts = &s.set_layout;
  check(vkAllocateDescriptorSets(s.device, &alloc, &set), "TEV texture set");
  std::array<VkDescriptorImageInfo, 8> images{};
  for (size_t i = 0; i < 8; ++i) {
    images[i].sampler = key.samplers[i];
    images[i].imageView = key.views[i];
    images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }
  VkDescriptorBufferInfo buffer{slot.tev_buffer, 0, sizeof(VulkanTevUniform)};
  VkWriteDescriptorSet writes[2]{};
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = set;
  writes[0].dstBinding = 1;
  writes[0].descriptorCount = 8;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  writes[0].pImageInfo = images.data();
  writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[1].dstSet = set;
  writes[1].dstBinding = 2;
  writes[1].descriptorCount = 1;
  writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  writes[1].pBufferInfo = &buffer;
  vkUpdateDescriptorSets(s.device, 2, writes, 0, nullptr);
  slot.tex_sets.emplace(key, set);
  return set;
}

void record_present(VulkanState &s, VulkanState::FrameSlot &slot,
                    uint32_t image_index) {
  VkCommandBuffer cmd = slot.cmd;
  check(vkResetCommandBuffer(cmd, 0), "reset cmdbuf");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &bi), "begin cmdbuf");

  for (const auto &u : slot.uploads) {
    image_barrier(cmd, u.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = u.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {u.width, u.height, 1};
    vkCmdCopyBufferToImage(cmd, u.buffer, u.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    image_barrier(cmd, u.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  }

  if (s.frame_pending || !s.efb_initialized) {
    VkClearValue clears[2]{};
    for (int i = 0; i < 4; ++i)
      clears[0].color.float32[i] = s.frame_clear_color ? s.frame_clear[i] : (i == 3 ? 1.f : 0.f);
    clears[1].depthStencil = {1.0f, 0};

    const bool clear_efb = !s.efb_initialized || s.frame_clear_color;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = clear_efb ? s.efb_pass : s.efb_frame_pass;
    rbi.framebuffer = s.efb_framebuffer;
    rbi.renderArea = {{0, 0}, {kEfbWidth, kEfbHeight}};
    rbi.clearValueCount = 2;
    rbi.pClearValues = clears;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    size_t copy_index = 0;
    auto record_copies = [&](size_t before_draw) {
      while (copy_index < s.efb_copies.size() &&
             s.efb_copies[copy_index].before_draw == before_draw) {
        auto &copy = s.efb_copies[copy_index++];
        vkCmdEndRenderPass(cmd);
        image_barrier(cmd, s.efb_image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        image_barrier(cmd, copy.target->texture.image, VK_IMAGE_ASPECT_COLOR_BIT,
                      copy.target->initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      copy.target->initialized ? VK_ACCESS_SHADER_READ_BIT : 0,
                      VK_ACCESS_TRANSFER_WRITE_BIT,
                      copy.target->initialized ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.srcOffset = {(int32_t)copy.x, (int32_t)copy.y, 0};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {copy.width, copy.height, 1};
        vkCmdCopyImage(cmd, s.efb_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       copy.target->texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        image_barrier(cmd, copy.target->texture.image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        copy.target->initialized = true;
        image_barrier(cmd, s.efb_image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        rbi.renderPass = s.efb_load_pass;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        if (copy.clear) {
          VkClearAttachment attachments[2]{};
          attachments[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
          attachments[0].colorAttachment = 0;
          for (int i = 0; i < 4; ++i) attachments[0].clearValue.color.float32[i] = copy.clear_color[i];
          attachments[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
          attachments[1].clearValue.depthStencil = {1.0f, 0};
          VkClearRect rect{{{0, 0}, {kEfbWidth, kEfbHeight}}, 0, 1};
          vkCmdClearAttachments(cmd, 2, attachments, 1, &rect);
        }
      }
    };
    record_copies(0);
    if (!s.draws.empty()) {
      VkViewport viewport{0.0f, 0.0f, (float)kEfbWidth, (float)kEfbHeight, 0.0f, 1.0f};
      VkRect2D scissor{{0, 0}, {kEfbWidth, kEfbHeight}};
      vkCmdSetViewport(cmd, 0, 1, &viewport);
      vkCmdSetScissor(cmd, 0, 1, &scissor);
      VkDeviceSize offset = 0;
      vkCmdBindVertexBuffers(cmd, 0, 1, &slot.vb, &offset);
      VkPipeline bound_pipe = VK_NULL_HANDLE;
      std::array<float, 16> bound_proj{};
      bool have_proj = false;
      VkDescriptorSet bound_set = VK_NULL_HANDLE;
      uint32_t bound_dyn_offset = UINT32_MAX;
      size_t draw_index = 0;
      for (const auto &d : s.draws) {
        if (draw_index != 0) record_copies(draw_index);
        VkPipeline pipe = get_pipeline(s, d.state);
        if (pipe != bound_pipe) {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
          bound_pipe = pipe;
        }
        if (!have_proj || d.projection != bound_proj) {
          vkCmdPushConstants(cmd, s.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                             0, sizeof(float) * 16, d.projection.data());
          bound_proj = d.projection;
          have_proj = true;
        }
        VkDescriptorSet draw_set = get_texture_set(s, slot, d.textures);
        const uint32_t dyn_offset =
            static_cast<uint32_t>(d.tev_index * s.tev_stride);
        if (draw_set != bound_set || dyn_offset != bound_dyn_offset) {
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  s.pipeline_layout, 0, 1, &draw_set, 1,
                                  &dyn_offset);
          bound_set = draw_set;
          bound_dyn_offset = dyn_offset;
        }
        vkCmdDraw(cmd, d.count, 1, d.first, 0);
        ++draw_index;
      }
    }
    record_copies(s.draws.size());
    vkCmdEndRenderPass(cmd);
  }

  const ShotConfig &shots = shot_config();
  // Guest frame index, matching the GL path so the two can be compared.
  s.shot_index = (int)g_stat_frames;
  s.shot_pending = shots.prefix && s.shot_index >= shots.from &&
                   s.shot_index <= shots.to &&
                   (s.shot_index % shots.every) == 0;
  if (s.shot_pending) {
    if (!s.shot_buffer) {
      VkBufferCreateInfo sbci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      sbci.size = (VkDeviceSize)kEfbWidth * kEfbHeight * 4;
      sbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      check(vkCreateBuffer(s.device, &sbci, nullptr, &s.shot_buffer), "shot buffer");
      VkMemoryRequirements sreq;
      vkGetBufferMemoryRequirements(s.device, s.shot_buffer, &sreq);
      VkMemoryAllocateInfo smai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      smai.allocationSize = sreq.size;
      smai.memoryTypeIndex = find_memory_type(
          s, sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      check(vkAllocateMemory(s.device, &smai, nullptr, &s.shot_memory), "shot mem");
      check(vkBindBufferMemory(s.device, s.shot_buffer, s.shot_memory, 0),
            "shot bind");
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kEfbWidth, kEfbHeight, 1};
    vkCmdCopyImageToBuffer(cmd, s.efb_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s.shot_buffer, 1, &region);
  }

  VkImage sc = s.images[image_index];
  image_barrier(cmd, sc, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);

  VkClearColorValue bars{};
  bars.float32[0] = bars.float32[1] = bars.float32[2] = 0.0f;
  bars.float32[3] = 1.0f;
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bars, 1,
                       &range);
  image_barrier(cmd, sc, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

  VkRect2D inner = letterbox(s.extent);
  VkImageBlit blit{};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.srcOffsets[1] = {(int32_t)kEfbWidth, (int32_t)kEfbHeight, 1};
  blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstOffsets[0] = {inner.offset.x, inner.offset.y, 0};
  blit.dstOffsets[1] = {inner.offset.x + (int32_t)inner.extent.width,
                        inner.offset.y + (int32_t)inner.extent.height, 1};
  vkCmdBlitImage(cmd, s.efb_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                 VK_FILTER_LINEAR);

  image_barrier(cmd, sc, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

  // The next render pass starts with initialLayout UNDEFINED and discards the
  // previous EFB contents; UNDEFINED is not a valid barrier destination.

  check(vkEndCommandBuffer(cmd), "end cmdbuf");
}

VkPipeline get_pipeline(VulkanState &s, const VulkanState::DrawState &st) {
  const uint64_t key = st.key();
  auto it = s.pipelines.find(key);
  if (it != s.pipelines.end()) return it->second;

  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = s.vert_modules[st.vert_variant < VulkanState::VERT_COUNT
                                        ? st.vert_variant
                                        : VulkanState::VERT_FULL];
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = s.frag_modules[st.frag_variant < VulkanState::FRAG_COUNT
                                        ? st.frag_variant
                                        : VulkanState::FRAG_FULL];
  stages[1].pName = "main";

  VkVertexInputBindingDescription vbd{0, sizeof(VkVertex),
                                      VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription vad[7]{};
  vad[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(VkVertex, pos)};
  vad[1] = {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, col)};
  vad[2] = {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, uv) + 0 * 16};
  vad[3] = {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(VkVertex, normal)};
  vad[4] = {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, uv) + 1 * 16};
  vad[5] = {5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, uv) + 2 * 16};
  vad[6] = {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, uv) + 3 * 16};
  VkPipelineVertexInputStateCreateInfo vin{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vin.vertexBindingDescriptionCount = 1;
  vin.pVertexBindingDescriptions = &vbd;
  vin.vertexAttributeDescriptionCount = 7;
  vin.pVertexAttributeDescriptions = vad;

  VkPipelineInputAssemblyStateCreateInfo ia{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = st.lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST :
                           VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

  VkPipelineViewportStateCreateInfo vp{
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = 1;
  vp.scissorCount = 1;

  VkPipelineRasterizationStateCreateInfo rs{
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  static const VkCullModeFlags cull_map[4] = {
      VK_CULL_MODE_NONE, VK_CULL_MODE_BACK_BIT, VK_CULL_MODE_FRONT_BIT,
      VK_CULL_MODE_FRONT_AND_BACK};
  rs.cullMode = cull_map[st.cull & 3];
  // The shader negates Y, so console counter-clockwise arrives clockwise -
  // the same convention the GL renderer settles on.
  rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
  rs.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo ms{
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

  VkPipelineDepthStencilStateCreateInfo dss{
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  dss.depthTestEnable = st.depth_test ? VK_TRUE : VK_FALSE;
  dss.depthWriteEnable = st.depth_write ? VK_TRUE : VK_FALSE;
  static const VkCompareOp cmp_map[8] = {
      VK_COMPARE_OP_NEVER,  VK_COMPARE_OP_LESS,     VK_COMPARE_OP_EQUAL,
      VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
      VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
      VK_COMPARE_OP_ALWAYS};
  // GX LESS/LEQUAL both mean "nearer wins"; the projection is tuned against
  // LEQUAL, matching the GL renderer. NEVER/ALWAYS stay exact.
  const uint8_t f = st.depth_func & 7;
  dss.depthCompareOp = cmp_map[f == 0 ? 0 : f == 7 ? 7 : 3];
  dss.minDepthBounds = 0.0f;
  dss.maxDepthBounds = 1.0f;

  VkPipelineColorBlendAttachmentState cba{};
  cba.colorWriteMask = 0xF;
  cba.blendEnable = st.blend ? VK_TRUE : VK_FALSE;
  static const VkBlendFactor src_factor_map[8] = {
      VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR,
      VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
      VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  static const VkBlendFactor dst_factor_map[8] = {
      VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
      VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
      VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  if (st.subtract) {
    // GX subtract blends as reverse-subtract with ONE/ONE, as the GL renderer
    // does; the factor table does not apply.
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
    cba.alphaBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
  } else {
    cba.srcColorBlendFactor = src_factor_map[st.src_factor & 7];
    cba.dstColorBlendFactor = dst_factor_map[st.dst_factor & 7];
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
  }
  cba.srcAlphaBlendFactor = cba.srcColorBlendFactor;
  cba.dstAlphaBlendFactor = cba.dstColorBlendFactor;

  VkPipelineColorBlendStateCreateInfo cb{
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &cba;

  VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds{
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn;

  VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  gp.stageCount = 2;
  gp.pStages = stages;
  gp.pVertexInputState = &vin;
  gp.pInputAssemblyState = &ia;
  gp.pViewportState = &vp;
  gp.pRasterizationState = &rs;
  gp.pMultisampleState = &ms;
  gp.pDepthStencilState = &dss;
  gp.pColorBlendState = &cb;
  gp.pDynamicState = &ds;
  gp.layout = s.pipeline_layout;
  gp.renderPass = s.efb_pass;
  gp.subpass = 0;
  VkPipeline pipe = VK_NULL_HANDLE;
  check(vkCreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe),
        "graphics pipeline");
  s.pipelines.emplace(key, pipe);
  return pipe;
}

} // namespace

class RendererVulkan final : public IRenderer {
public:
  ~RendererVulkan() override { destroy_vulkan(g_vk); }

  void Initialize(void *window) override {
    if (window) g_vk.window = static_cast<SDL_Window *>(window);
    // Objects are created on the first Render/Present, once the window exists.
  }

  void Render(const std::vector<GXCommand> &commands) override {
    VulkanState &s = g_vk;
    if (!init_once(s)) return;
    ensure_slot_ready(s);
    auto &slot = active_slot(s);
    s.commands_seen += commands.size();
    // Preserve pending unsubmitted draws/copies if swapchain acquisition or a
    // minimized window deferred Present() and the guest emitted an empty tick.
    const bool preserve_pending = s.frame_pending && commands.empty();
    if (preserve_pending) return;

    const bool carry_clear = s.frame_pending && s.frame_clear_color;
    s.frame_pending = true;
    const bool new_clear = g_state.pe_clear_pending;
    s.frame_clear_color = carry_clear || new_clear;
    if (new_clear) {
      g_state.pe_clear_pending = false;
      unsigned char frame_color[4];
      GX_GetClearColor(frame_color);
      for (int i = 0; i < 4; ++i) s.frame_clear[i] = frame_color[i] / 255.f;
    }
    s.vb_used = 0;
    s.draws.clear();
    s.tev_used = 0;
    s.last_tev_lit = false;
    // An acquire failure can discard a frame before its first copy executes.
    // Do not let a later draw sample an image that was never initialized.
    for (auto it = s.efb_by_address.begin(); it != s.efb_by_address.end();) {
      if (!it->second->initialized) it = s.efb_by_address.erase(it);
      else ++it;
    }
    s.efb_copies.clear();
    // Queue retired EFB textures and LRU-evicted CPU textures onto the active
    // frame slot so they are destroyed only after its submission fence signals.
    auto retired = std::remove_if(s.efb_textures.begin(), s.efb_textures.end(),
        [&](const std::unique_ptr<EfbTexture> &entry) {
          for (const auto &mapped : s.efb_by_address)
            if (mapped.second == entry.get()) return false;
          auto &t = entry->texture;
          slot.retired.push_back({t.image, t.view, t.sampler, {}, t.memory});
          return true;
        });
    const bool efb_retired = retired != s.efb_textures.end();
    s.efb_textures.erase(retired, s.efb_textures.end());

    bool evicted = false;
    if (s.textures.size() > kMaxCachedTextures) {
      std::vector<std::pair<uint64_t, VulkanTextureKey>> lru;
      lru.reserve(s.textures.size());
      for (const auto &item : s.textures) {
        if (item.second.last_used < s.frames)
          lru.emplace_back(item.second.last_used, item.first);
      }
      const size_t excess = s.textures.size() > kTargetCachedTextures
          ? s.textures.size() - kTargetCachedTextures
          : 0;
      const size_t drop = std::min(excess, lru.size());
      if (drop > 0) {
        std::partial_sort(
            lru.begin(), lru.begin() + (ptrdiff_t)drop, lru.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
        for (size_t i = 0; i < drop; ++i) {
          auto it = s.textures.find(lru[i].second);
          if (it != s.textures.end()) {
            const auto &tex = it->second;
            slot.retired.push_back(
                {tex.image, tex.view, tex.sampler, tex.alloc, tex.memory});
            s.textures.erase(it);
            evicted = true;
          }
        }
      }
    }
    if (efb_retired || evicted) {
      for (auto &f : s.frames_ring) f.reset_pool = true;
    }
    for (const auto &c : commands) {
      if (c.type == GXCommandType::BPRegister) {
        // Same register semantics as the GL renderer; only the draws record
        // which state was in force when they appeared.
        ApplyBPRegister((uint8_t)c.reg, c.val);
        if (c.reg == 0x52 && !(c.val & 0x4000)) {
          const uint32_t x = g_state.efbSrcX, y = g_state.efbSrcY;
          const uint32_t w = g_state.efbW, h = g_state.efbH;
          const uint32_t dest = g_state.efbCopyDest;
          if (dest && w && h && x + w <= kEfbWidth && y + h <= kEfbHeight) {
            EfbTexture *target = get_efb_texture(s, dest, w, h);
            unsigned char cc[4];
            GX_GetClearColor(cc);
            s.efb_copies.push_back({s.draws.size(), target, x,
                kEfbHeight - y - h, w, h, (c.val & 0x800) != 0,
                {cc[0]/255.f, cc[1]/255.f, cc[2]/255.f, cc[3]/255.f}});
            static const int slot_efb = NWII_DIAG_SLOT("vk.efb_copy", diag::Kind::Info);
            diag::bump(slot_efb);
            static const bool log_efb_copy = std::getenv("NWII_VK_EFBCOPY") != nullptr;
            if (log_efb_copy) {
              static unsigned logged = 0;
              if (logged++ < 40)
                std::fprintf(stderr, "[VKEFB] frame=%llu before=%zu dst=%08x src=%u,%u %ux%u clear=%d\n",
                    (unsigned long long)g_stat_frames, s.draws.size(), dest,
                    x, y, w, h, (c.val & 0x800) != 0);
            }
            if (c.val & 0x800) g_state.pe_clear_pending = false;
          } else if (dest && w && h) {
            static const int slot_oob = NWII_DIAG_SLOT("vk.efb_copy_out_of_bounds", diag::Kind::Warn);
            diag::bump(slot_oob);
          }
        }
      } else if (c.type == GXCommandType::XFRegister) {
        // XF carries the position matrices, the projection and the lights.
        // Skipping it leaves the projection unset and every object-space draw
        // collapsed to the origin.
        int addr = c.reg;
        for (size_t i = 0; i < c.payload.size(); ++i) {
          const int a = addr + (int)i;
          const float v = c.payload[i];
          if (a >= 0x1000 && a < 0x1100) {
            // XF payloads contain register bits, not numeric float-to-int
            // conversions (matching RendererGL's register walk).
            std::memcpy(&g_state.xf[a - 0x1000], &v, sizeof(v));
          }
          if (a >= 0x0000 && a <= 0x00FF) {
            g_state.posMatrices[a] = v;
          } else if (a >= 0x0400 && a <= 0x045F) {
            g_state.normalMatrices[a - 0x0400] = v;
          } else if (a >= 0x0600 && a <= 0x067F) {
            int li = (a - 0x0600) / 16;
            g_state.lights[li][(a - 0x0600) % 16] = v;
          } else if (a >= 0x1020 && a <= 0x1026) {
            g_state.projection[a - 0x1020] = v;
            if (a == 0x1026) std::memcpy(&g_state.projType, &v, 4);
            g_state.projSet = true;
          }
        }
      } else if (c.type == GXCommandType::DrawPrimitive) {
        append_draw(s, c, snapshot_state());
      }
    }
  }

  void Present() override {
    VulkanState &s = g_vk;
    if (!init_once(s)) return;
    ensure_slot_ready(s);
    auto &slot = active_slot(s);

    if (!s.swapchain) {
      if (!create_swapchain(s)) fatal("swapchain", VK_ERROR_SURFACE_LOST_KHR);
      if (!s.swapchain) return; // minimized (0x0)
    }

    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(s.device, s.swapchain, 1000000000ull,
                                       slot.sem_image, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      vkDeviceWaitIdle(s.device);
      destroy_swapchain(s);
      if (!create_swapchain(s)) fatal("swapchain", VK_ERROR_SURFACE_LOST_KHR);
      if (!s.swapchain) return;
      r = vkAcquireNextImageKHR(s.device, s.swapchain, 1000000000ull,
                                slot.sem_image, VK_NULL_HANDLE, &index);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
      std::cerr << "[VK] acquire failed (" << (int)r << ")" << std::endl;
      return;
    }
    const bool suboptimal_acquire = (r == VK_SUBOPTIMAL_KHR);

    static const bool prof = std::getenv("NWII_VK_PROF") != nullptr;
    using clock = std::chrono::steady_clock;
    const auto t0 = prof ? clock::now() : clock::time_point{};

    record_present(s, slot, index);

    const auto t1 = prof ? clock::now() : clock::time_point{};

    // The acquired swapchain image is first used by transfer operations.
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &slot.sem_image;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s.sem_draw[index];
    check(vkResetFences(s.device, 1, &slot.fence), "submit fence reset");
    check(vkQueueSubmit(s.queue, 1, &si, slot.fence), "queue submit");
    if (s.shot_pending) {
      check(vkWaitForFences(s.device, 1, &slot.fence, VK_TRUE, 5000000000ull),
            "shot fence wait");
      void *mapped = nullptr;
      if (vkMapMemory(s.device, s.shot_memory, 0, VK_WHOLE_SIZE, 0, &mapped) ==
          VK_SUCCESS) {
        std::string path = std::string(shot_config().prefix) + "_" +
                           std::to_string(s.shot_index) + ".bmp";
        write_bmp(path.c_str(), static_cast<const uint8_t *>(mapped), kEfbWidth,
                  kEfbHeight, s.format);
        vkUnmapMemory(s.device, s.shot_memory);
      }
      s.shot_pending = false;
    }
    if (prof) {
      const double rec_ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count();
      if ((g_stat_frames % 30) == 0 || s.last_wait_ms > 20.0) {
        size_t st1 = 0, st2 = 0, st34 = 0, st5p = 0;
        size_t no_at = 0, unlit = 0, fast_alg = 0, gen_no_at = 0, fallback = 0;
        for (const auto &d : s.draws) {
          if (d.num_stages == 1) ++st1;
          else if (d.num_stages == 2) ++st2;
          else if (d.num_stages <= 4) ++st34;
          else ++st5p;
          if (d.no_at) ++no_at;
          if (d.state.vert_variant == VulkanState::VERT_UNLIT) ++unlit;
          if (d.state.frag_variant >= VulkanState::FRAG_FAST1_TEX0_NO_AT)
            ++fast_alg;
          else if (d.state.frag_variant >= VulkanState::FRAG_FULL_NO_AT)
            ++gen_no_at;
          else
            ++fallback;
        }
        std::fprintf(
            stderr,
            "[VKPROF] gframe=%llu draws=%zu verts=%u tevu=%u copies=%zu "
            "pipes=%zu tex=%zu slabs=%zu | st=%zu/%zu/%zu/%zu noAT=%zu unlit=%zu "
            "frag(alg/noat/full)=%zu/%zu/%zu | rec=%.2fms wait=%.2fms\n",
            (unsigned long long)g_stat_frames, s.draws.size(), s.vb_used,
            s.tev_used, s.efb_copies.size(), s.pipelines.size(),
            s.textures.size(), s.tex_slabs.size(),
            st1, st2, st34, st5p, no_at, unlit, fast_alg, gen_no_at, fallback,
            rec_ms, s.last_wait_ms);
      }
    }
    s.efb_initialized = true;
    s.frame_pending = false;
    s.slot_ready = false;
    s.cur_frame = (s.cur_frame + 1) % kFramesInFlight;

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s.sem_draw[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s.swapchain;
    pi.pImageIndices = &index;
    r = vkQueuePresentKHR(s.queue, &pi);
    if (suboptimal_acquire || r == VK_ERROR_OUT_OF_DATE_KHR ||
        r == VK_SUBOPTIMAL_KHR) {
      vkDeviceWaitIdle(s.device);
      destroy_swapchain(s);
      create_swapchain(s);
    }
    ++s.frames;
  }
};

std::unique_ptr<IRenderer> CreateRendererVulkan() {
  return std::make_unique<RendererVulkan>();
}

} // namespace nwii::runtime::gx
