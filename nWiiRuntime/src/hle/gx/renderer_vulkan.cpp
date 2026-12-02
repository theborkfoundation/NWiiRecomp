#include "runtime/gx/renderer.h"
#include "runtime/config.h"
#include "runtime/gx_state.h"
#include "runtime/gx/fifo_parser.h"
#include "runtime/gx/texture_decode.h"
#include "runtime/texture_cache_gl.h"
#include "runtime/gx/vulkan_shaders.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <unordered_map>
#include <vector>

void GX_GetClearColor(unsigned char rgba[4]);

extern uint64_t g_stat_frames;

namespace nwii::runtime {
extern CPUContext *g_ctx_ptr;
}

namespace nwii::runtime::gx {
namespace {

// The EFB is the GX framebuffer: fixed 640x480, cleared with the guest's own
// clear colour and scaled into the swapchain with letterboxing. GX draws are
// still dropped, so the only content is that clear.
constexpr uint32_t kEfbWidth = 640;
constexpr uint32_t kEfbHeight = 480;

// One uploaded GX texture: image, view, sampler and the descriptor that binds
// them for a draw.
struct TextureEntry {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  uint32_t width = 0, height = 0, format = 0;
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
  VkFramebuffer efb_framebuffer = VK_NULL_HANDLE;

  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;

  VkSemaphore sem_image = VK_NULL_HANDLE;
  VkSemaphore sem_draw = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool = VK_NULL_HANDLE;
  VkDescriptorSet desc_set = VK_NULL_HANDLE;
  VkDescriptorSet white_set = VK_NULL_HANDLE;
  TextureEntry white_texture;
  std::unordered_map<uint64_t, TextureEntry> textures;
  struct PendingUpload {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkImage image;
    uint32_t width, height;
  };
  std::vector<PendingUpload> uploads;
  VkPipeline pipeline = VK_NULL_HANDLE;

  VkBuffer vb = VK_NULL_HANDLE;
  VkDeviceMemory vb_memory = VK_NULL_HANDLE;
  void *vb_ptr = nullptr;
  VkDeviceSize vb_capacity = 0;
  uint32_t vb_used = 0;

  VkBuffer ubo = VK_NULL_HANDLE;
  VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
  float *ubo_ptr = nullptr;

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
    uint64_t key() const {
      uint64_t k = blend | (subtract << 1) | (depth_test << 2) |
                   (depth_write << 3) | ((uint64_t)(src_factor & 7) << 4) |
                   ((uint64_t)(dst_factor & 7) << 7) |
                   ((uint64_t)(depth_func & 7) << 10) |
                   ((uint64_t)(cull & 3) << 13);
      return k;
    }
  };
  struct DrawRange {
    uint32_t first, count;
    DrawState state;
    VkDescriptorSet tex_set;
  };
  std::vector<DrawRange> draws;
  std::unordered_map<uint64_t, VkPipeline> pipelines;

  VkShaderModule vert_module = VK_NULL_HANDLE;
  VkShaderModule frag_module = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties props{};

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
  float uv[2];
};


// Same matrix the GL renderer uploads as `mvp` (column-major), so both backends
// project identically.
void compute_projection(float p[16]) {
  const float *sp = g_state.projection;
  for (int i = 0; i < 16; ++i) p[i] = 0.0f;
  if (!g_state.projSet) {
    p[0] = p[5] = p[10] = p[15] = 1.0f;
  } else if (g_state.projType == 0) {
    p[0] = sp[0]; p[8] = sp[1];
    p[5] = sp[2]; p[9] = sp[3];
    p[10] = 2.0f * sp[4] - 1.0f; p[14] = 2.0f * sp[5];
    p[11] = -1.0f;
  } else {
    p[0] = sp[0]; p[12] = sp[1];
    p[5] = sp[2]; p[13] = sp[3];
    p[10] = sp[4]; p[14] = sp[5];
    p[15] = 1.0f;
  }
}

VulkanState g_vk;

void fatal(const char *what, VkResult r) {
  std::cerr << "[VK] " << what << " failed (" << (int)r
            << "); the Vulkan backend has no fallback. Build without "
               "NWII_ENABLE_VULKAN or select backend = \"OpenGLES\"."
            << std::endl;
  std::exit(1);
}

void check(VkResult r, const char *what) {
  if (r != VK_SUCCESS) fatal(what, r);
}

uint32_t find_memory_type(VulkanState &s, uint32_t type_bits,
                          VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(s.phys, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) &&
        (mp.memoryTypes[i].propertyFlags & want) == want)
      return i;
  }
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
  if (vkEnumerateInstanceExtensionProperties(nullptr, &avail, nullptr) == VK_SUCCESS && avail) {
    std::vector<VkExtensionProperties> props(avail);
    if (vkEnumerateInstanceExtensionProperties(nullptr, &avail, props.data()) == VK_SUCCESS) {
      for (uint32_t i = 0; i < avail; ++i)
        if (std::strcmp(props[i].extensionName, "VK_KHR_portability_enumeration") == 0)
          portability = true;
    }
  }
  if (portability) exts.push_back("VK_KHR_portability_enumeration");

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
  const char *dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = 1;
  dci.ppEnabledExtensionNames = dev_exts;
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
  atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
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
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.efb_pass), "EFB pass");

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
  for (auto m : modes)
    if (m == VK_PRESENT_MODE_MAILBOX_KHR) mode = m;

  VkExtent2D extent = caps.currentExtent;
  if (extent.width == 0xFFFFFFFFu) {
    int w = 0, h = 0;
    SDL_GetWindowSize(s.window, &w, &h);
    extent.width = (uint32_t)w;
    extent.height = (uint32_t)h;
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

  s.color_space = fmt.colorSpace;
  s.extent = extent;
  std::cout << "[VK] swapchain " << extent.width << "x" << extent.height << ", "
            << nimg << " images, format " << (int)fmt.format
            << ", present mode " << (int)mode << std::endl;
  return true;
}

void destroy_swapchain(VulkanState &s) {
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

void write_bmp(const char *path, const uint8_t *rgba, int w, int h) {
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
  const uint8_t zero[3] = {0, 0, 0};
  for (int y = h - 1; y >= 0; --y) {
    const uint8_t *p = rgba + (size_t)y * w * 4;
    for (int x = 0; x < w; ++x) {
      const uint8_t bgr[3] = {p[x * 4 + 2], p[x * 4 + 1], p[x * 4 + 0]};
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

bool create_pipeline(VulkanState &s) {
  VkShaderModuleCreateInfo vci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  vci.codeSize = sizeof(vk_shaders::kTriangleVert);
  vci.pCode = vk_shaders::kTriangleVert;
  VkShaderModule vert;
  check(vkCreateShaderModule(s.device, &vci, nullptr, &vert), "vertex module");
  VkShaderModuleCreateInfo fci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  fci.codeSize = sizeof(vk_shaders::kTriangleFrag);
  fci.pCode = vk_shaders::kTriangleFrag;
  VkShaderModule frag;
  check(vkCreateShaderModule(s.device, &fci, nullptr, &frag), "fragment module");

  VkDescriptorSetLayoutBinding bindings[2]{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  bindings[1].binding = 1;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  bindings[1].descriptorCount = 1;
  bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dsl.bindingCount = 2;
  dsl.pBindings = bindings;
  check(vkCreateDescriptorSetLayout(s.device, &dsl, nullptr, &s.set_layout),
        "descriptor set layout");

  VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &s.set_layout;
  check(vkCreatePipelineLayout(s.device, &plci, nullptr, &s.pipeline_layout),
        "pipeline layout");

  VkDescriptorPoolSize ps[2] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096}};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = 4097;
  pci.poolSizeCount = 2;
  pci.pPoolSizes = ps;
  check(vkCreateDescriptorPool(s.device, &pci, nullptr, &s.desc_pool),
        "descriptor pool");
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = s.desc_pool;
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = &s.set_layout;
  check(vkAllocateDescriptorSets(s.device, &dai, &s.desc_set), "descriptor set");

  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = 8u * 1024u * 1024u;
  bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateBuffer(s.device, &bci, nullptr, &s.vb), "vertex buffer");
  VkMemoryRequirements vreq;
  vkGetBufferMemoryRequirements(s.device, s.vb, &vreq);
  VkMemoryAllocateInfo vmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  vmai.allocationSize = vreq.size;
  vmai.memoryTypeIndex = find_memory_type(
      s, vreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  check(vkAllocateMemory(s.device, &vmai, nullptr, &s.vb_memory), "vb memory");
  check(vkBindBufferMemory(s.device, s.vb, s.vb_memory, 0), "vb bind");
  check(vkMapMemory(s.device, s.vb_memory, 0, VK_WHOLE_SIZE, 0, &s.vb_ptr),
        "vb map");
  s.vb_capacity = bci.size;

  VkBufferCreateInfo uci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  uci.size = 64;
  uci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
  check(vkCreateBuffer(s.device, &uci, nullptr, &s.ubo), "uniform buffer");
  VkMemoryRequirements ureq;
  vkGetBufferMemoryRequirements(s.device, s.ubo, &ureq);
  VkMemoryAllocateInfo umai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  umai.allocationSize = ureq.size;
  umai.memoryTypeIndex = find_memory_type(
      s, ureq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  check(vkAllocateMemory(s.device, &umai, nullptr, &s.ubo_memory), "ubo memory");
  check(vkBindBufferMemory(s.device, s.ubo, s.ubo_memory, 0), "ubo bind");
  check(vkMapMemory(s.device, s.ubo_memory, 0, VK_WHOLE_SIZE, 0,
                    (void **)&s.ubo_ptr),
        "ubo map");

  VkDescriptorBufferInfo dbi{s.ubo, 0, 64};
  VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  wds.dstSet = s.desc_set;
  wds.dstBinding = 0;
  wds.descriptorCount = 1;
  wds.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  wds.pBufferInfo = &dbi;
  vkUpdateDescriptorSets(s.device, 1, &wds, 0, nullptr);

  s.vert_module = vert;
  s.frag_module = frag;

  return true;
}

void append_vertex(VulkanState &s, const VertexData &v) {
  if (!s.vb_ptr) return;
  if ((VkDeviceSize)(s.vb_used + 1) * sizeof(VkVertex) > s.vb_capacity) return;
  VkVertex *dst = static_cast<VkVertex *>(s.vb_ptr) + s.vb_used;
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
  if (v.has_color) {
    dst->col[0] = v.color[0];
    dst->col[1] = v.color[1];
    dst->col[2] = v.color[2];
    dst->col[3] = v.color[3];
  } else {
    dst->col[0] = dst->col[1] = dst->col[2] = dst->col[3] = 1.0f;
  }
  if (v.has_tex[0]) {
    dst->uv[0] = v.tex[0][0];
    dst->uv[1] = v.tex[0][1];
  } else {
    dst->uv[0] = dst->uv[1] = 0.0f;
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

// Upload RGBA8 pixels and bind them through a fresh descriptor set.
bool upload_texture(VulkanState &s, TextureEntry &out, const void *pixels,
                    uint32_t width, uint32_t height, uint8_t wrap_s,
                    uint8_t wrap_t) {
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = (VkDeviceSize)width * height * 4;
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
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  check(vkAllocateMemory(s.device, &smai, nullptr, &staging_memory), "staging mem");
  check(vkBindBufferMemory(s.device, staging, staging_memory, 0), "staging bind");
  void *mapped = nullptr;
  check(vkMapMemory(s.device, staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped),
        "staging map");
  std::memcpy(mapped, pixels, (size_t)width * height * 4);
  vkUnmapMemory(s.device, staging_memory);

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
  VkMemoryAllocateInfo imai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  imai.allocationSize = ireq.size;
  imai.memoryTypeIndex =
      find_memory_type(s, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  check(vkAllocateMemory(s.device, &imai, nullptr, &out.memory), "texture memory");
  check(vkBindImageMemory(s.device, out.image, out.memory, 0), "texture bind");

  // The copy is recorded into the frame's command buffer, so a texture costs no
  // queue wait of its own: the guest keeps running while the image is
  // transitioned and filled ahead of the draw that samples it.
  s.uploads.push_back({staging, staging_memory, out.image, width, height});

  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image = out.image;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = VK_FORMAT_R8G8B8A8_UNORM;
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  check(vkCreateImageView(s.device, &vci, nullptr, &out.view), "texture view");

  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = VK_FILTER_LINEAR;
  sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = wrap_mode(wrap_s);
  sci.addressModeV = wrap_mode(wrap_t);
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  check(vkCreateSampler(s.device, &sci, nullptr, &out.sampler), "sampler");

  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = s.desc_pool;
  dai.descriptorSetCount = 1;
  dai.pSetLayouts = &s.set_layout;
  check(vkAllocateDescriptorSets(s.device, &dai, &out.set), "texture set");

  VkDescriptorBufferInfo dbi{s.ubo, 0, 64};
  VkDescriptorImageInfo dii{out.sampler, out.view,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet wds[2]{};
  for (int i = 0; i < 2; ++i) {
    wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds[i].dstSet = out.set;
    wds[i].descriptorCount = 1;
  }
  wds[0].dstBinding = 0;
  wds[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  wds[0].pBufferInfo = &dbi;
  wds[1].dstBinding = 1;
  wds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  wds[1].pImageInfo = &dii;
  vkUpdateDescriptorSets(s.device, 2, wds, 0, nullptr);

  out.width = width;
  out.height = height;
  return true;
}

VkDescriptorSet ensure_texture(VulkanState &s, const GXCommand &c) {
  const auto &stage = g_state.texStages[0];
  bool textured = !c.vertices.empty() && c.vertices[0].has_tex[0] &&
                  stage.base_addr && stage.width && stage.height;
  if (!textured || !runtime::g_ctx_ptr) return s.white_set;

  const uint64_t key = (uint64_t)stage.base_addr ^ ((uint64_t)stage.format << 40) ^
                       ((uint64_t)stage.width << 48) ^ ((uint64_t)stage.height << 56);
  auto it = s.textures.find(key);
  if (it != s.textures.end()) return it->second.set;

  Image img = hle::decode_texture_image(*runtime::g_ctx_ptr, stage);
  TextureEntry entry;
  if (!img.data || !upload_texture(s, entry, img.data, (uint32_t)img.width,
                                   (uint32_t)img.height, stage.wrap_s,
                                   stage.wrap_t)) {
    UnloadImage(img);
    return s.white_set;
  }
  UnloadImage(img);
  entry.format = stage.format;
  auto ins = s.textures.emplace(key, entry);
  return ins.first->second.set;
}

void append_draw(VulkanState &s, const GXCommand &c,
                 const VulkanState::DrawState &st) {
  const auto &v = c.vertices;
  const size_t n = v.size();
  if (n < 3) return;
  const uint32_t first = s.vb_used;
  switch (c.prim_type) {
  case 0x80:
    for (size_t i = 0; i + 3 < n; i += 4) {
      append_vertex(s, v[i]); append_vertex(s, v[i + 1]); append_vertex(s, v[i + 2]);
      append_vertex(s, v[i + 2]); append_vertex(s, v[i + 3]); append_vertex(s, v[i]);
    }
    break;
  case 0x90:
    for (const auto &vtx : v) append_vertex(s, vtx);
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
  const uint32_t count = s.vb_used - first;
  if (count) s.draws.push_back({first, count, st, ensure_texture(s, c)});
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

  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = s.pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  check(vkAllocateCommandBuffers(s.device, &cai, &s.cmd), "command buffer");

  VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateSemaphore(s.device, &semi, nullptr, &s.sem_image), "semaphore");
  check(vkCreateSemaphore(s.device, &semi, nullptr, &s.sem_draw), "semaphore");
  check(vkCreateFence(s.device, &fci, nullptr, &s.fence), "fence");

  if (!create_efb(s)) return false;
  if (!create_pipeline(s)) return false;
  {
    const uint8_t white[4] = {255, 255, 255, 255};
    if (!upload_texture(s, s.white_texture, white, 1, 1, 0, 0)) return false;
    s.white_set = s.white_texture.set;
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

void record_present(VulkanState &s, uint32_t image_index) {
  VkCommandBuffer cmd = s.cmd;
  check(vkResetCommandBuffer(cmd, 0), "reset cmdbuf");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &bi), "begin cmdbuf");

  // EFB pass: clear with the guest's colour. Nothing else is drawn yet, so the
  // EFB is cleared every frame; once draws land this follows pe_clear_pending
  // like the GL renderer does.
  unsigned char cc[4] = {0, 0, 0, 255};
  GX_GetClearColor(cc);
  for (const auto &u : s.uploads) {
    image_barrier(cmd, u.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region{};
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

  VkClearValue clears[2]{};
  clears[0].color = {{cc[0] / 255.f, cc[1] / 255.f, cc[2] / 255.f, cc[3] / 255.f}};
  clears[1].depthStencil = {1.0f, 0};

  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = s.efb_pass;
  rbi.framebuffer = s.efb_framebuffer;
  rbi.renderArea = {{0, 0}, {kEfbWidth, kEfbHeight}};
  rbi.clearValueCount = 2;
  rbi.pClearValues = clears;
  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  if (!s.draws.empty()) {
    float mvp[16];
    compute_projection(mvp);
    std::memcpy(s.ubo_ptr, mvp, sizeof(mvp));
    VkViewport viewport{0.0f, 0.0f, (float)kEfbWidth, (float)kEfbHeight, 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {kEfbWidth, kEfbHeight}};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &s.vb, &offset);
    for (const auto &d : s.draws) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        get_pipeline(s, d.state));
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              s.pipeline_layout, 0, 1, &d.tex_set, 0, nullptr);
      vkCmdDraw(cmd, d.count, 1, d.first, 0);
    }
  }
  vkCmdEndRenderPass(cmd);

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
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);

  VkClearColorValue bars{};
  bars.float32[0] = bars.float32[1] = bars.float32[2] = 0.0f;
  bars.float32[3] = 1.0f;
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bars, 1,
                       &range);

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

  // The EFB pass left the image in TRANSFER_SRC; put it back for the next
  // frame's clear.
  image_barrier(cmd, s.efb_image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_ACCESS_TRANSFER_READ_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

  check(vkEndCommandBuffer(cmd), "end cmdbuf");
}

VkPipeline get_pipeline(VulkanState &s, const VulkanState::DrawState &st) {
  const uint64_t key = st.key();
  auto it = s.pipelines.find(key);
  if (it != s.pipelines.end()) return it->second;

  VkPipelineShaderStageCreateInfo stages[2]{};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = s.vert_module;
  stages[0].pName = "main";
  stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = s.frag_module;
  stages[1].pName = "main";

  VkVertexInputBindingDescription vbd{0, sizeof(VkVertex),
                                      VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription vad[3]{};
  vad[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(VkVertex, pos)};
  vad[1] = {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(VkVertex, col)};
  vad[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(VkVertex, uv)};
  VkPipelineVertexInputStateCreateInfo vin{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vin.vertexBindingDescriptionCount = 1;
  vin.pVertexBindingDescriptions = &vbd;
  vin.vertexAttributeDescriptionCount = 3;
  vin.pVertexAttributeDescriptions = vad;

  VkPipelineInputAssemblyStateCreateInfo ia{
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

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
  static const VkBlendFactor factor_map[8] = {
      VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR,
      VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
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
    cba.srcColorBlendFactor = factor_map[st.src_factor & 7];
    cba.dstColorBlendFactor = factor_map[st.dst_factor & 7];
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
  void Initialize(void *window) override {
    if (window) g_vk.window = static_cast<SDL_Window *>(window);
    // Objects are created on the first Render/Present, once the window exists.
  }

  void Render(const std::vector<GXCommand> &commands) override {
    VulkanState &s = g_vk;
    if (!init_once(s)) return;
    s.commands_seen += commands.size();
    s.vb_used = 0;
    s.draws.clear();
    for (const auto &c : commands) {
      if (c.type == GXCommandType::BPRegister) {
        // Same register semantics as the GL renderer; only the draws record
        // which state was in force when they appeared.
        ApplyBPRegister((uint8_t)c.reg, c.val);
      } else if (c.type == GXCommandType::XFRegister) {
        // XF carries the position matrices, the projection and the lights.
        // Skipping it leaves the projection unset and every object-space draw
        // collapsed to the origin.
        int addr = c.reg;
        for (size_t i = 0; i < c.payload.size(); ++i) {
          const int a = addr + (int)i;
          const float v = c.payload[i];
          if (a >= 0x1000 && a < 0x1100) {
            g_state.xf[a - 0x1000] = v;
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

    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(s.device, s.swapchain, 1000000000ull,
                                       s.sem_image, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      vkDeviceWaitIdle(s.device);
      destroy_swapchain(s);
      if (!create_swapchain(s)) std::exit(1);
      return;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
      std::cerr << "[VK] acquire failed (" << (int)r << ")" << std::endl;
      return;
    }

    record_present(s, index);

    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &s.sem_image;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s.sem_draw;
    if (vkQueueSubmit(s.queue, 1, &si, s.fence) != VK_SUCCESS) return;
    vkWaitForFences(s.device, 1, &s.fence, VK_TRUE, 1000000000ull);
    vkResetFences(s.device, 1, &s.fence);
    if (s.shot_pending) {
      void *mapped = nullptr;
      if (vkMapMemory(s.device, s.shot_memory, 0, VK_WHOLE_SIZE, 0, &mapped) ==
          VK_SUCCESS) {
        std::string path = std::string(shot_config().prefix) + "_" +
                           std::to_string(s.shot_index) + ".bmp";
        write_bmp(path.c_str(), static_cast<const uint8_t *>(mapped), kEfbWidth,
                  kEfbHeight);
        vkUnmapMemory(s.device, s.shot_memory);
      }
      s.shot_pending = false;
    }
    for (const auto &u : s.uploads) {
      vkDestroyBuffer(s.device, u.buffer, nullptr);
      vkFreeMemory(s.device, u.memory, nullptr);
    }
    s.uploads.clear();

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s.sem_draw;
    pi.swapchainCount = 1;
    pi.pSwapchains = &s.swapchain;
    pi.pImageIndices = &index;
    r = vkQueuePresentKHR(s.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
      vkDeviceWaitIdle(s.device);
      destroy_swapchain(s);
      create_swapchain(s);
      return;
    }
    ++s.frames;
  }
};

std::unique_ptr<IRenderer> CreateRendererVulkan() {
  return std::make_unique<RendererVulkan>();
}

} // namespace nwii::runtime::gx
