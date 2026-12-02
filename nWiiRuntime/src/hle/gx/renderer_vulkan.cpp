#include "runtime/gx/renderer.h"
#include "runtime/config.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

void GX_GetClearColor(unsigned char rgba[4]);

namespace nwii::runtime::gx {
namespace {

// The EFB is the GX framebuffer: fixed 640x480, cleared with the guest's own
// clear colour and scaled into the swapchain with letterboxing. GX draws are
// still dropped, so the only content is that clear.
constexpr uint32_t kEfbWidth = 640;
constexpr uint32_t kEfbHeight = 480;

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
  VkRenderPass efb_pass = VK_NULL_HANDLE;
  VkFramebuffer efb_framebuffer = VK_NULL_HANDLE;

  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;

  VkSemaphore sem_image = VK_NULL_HANDLE;
  VkSemaphore sem_draw = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  uint64_t frames = 0;
  uint64_t commands_seen = 0;
};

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

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "NWiiRecomp";
  app.apiVersion = VK_API_VERSION_1_0;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &app;
  ci.enabledExtensionCount = ext_count;
  ci.ppEnabledExtensionNames = exts.data();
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
  VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rci.attachmentCount = 1;
  rci.pAttachments = &att;
  rci.subpassCount = 1;
  rci.pSubpasses = &sub;
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.efb_pass), "EFB pass");

  VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fci.renderPass = s.efb_pass;
  fci.attachmentCount = 1;
  fci.pAttachments = &s.efb_view;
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
  if (!create_swapchain(s)) return false;

  VkPhysicalDeviceProperties p;
  vkGetPhysicalDeviceProperties(s.phys, &p);
  std::cout << "[VK] " << p.deviceName << ", api "
            << VK_VERSION_MAJOR(p.apiVersion) << "."
            << VK_VERSION_MINOR(p.apiVersion)
            << "; EFB 640x480 cleared from the guest; GX draws are not "
               "implemented yet"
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
  // NWII_VK_DEBUG_CLEAR paints a known colour instead of the guest's. It
  // separates "the EFB is black because the guest cleared it black" from
  // "present is broken", which is otherwise indistinguishable at boot.
  if (std::getenv("NWII_VK_DEBUG_CLEAR")) {
    cc[0] = 128; cc[1] = 51; cc[2] = 179; cc[3] = 255;
  }
  static bool logged_clear = false;
  if (!logged_clear) {
    logged_clear = true;
    std::cout << "[VK] EFB clear " << (int)cc[0] << "," << (int)cc[1] << ","
              << (int)cc[2] << "," << (int)cc[3] << std::endl;
  }
  VkClearValue clear{};
  clear.color = {{cc[0] / 255.f, cc[1] / 255.f, cc[2] / 255.f, cc[3] / 255.f}};

  VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rbi.renderPass = s.efb_pass;
  rbi.framebuffer = s.efb_framebuffer;
  rbi.renderArea = {{0, 0}, {kEfbWidth, kEfbHeight}};
  rbi.clearValueCount = 1;
  rbi.pClearValues = &clear;
  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdEndRenderPass(cmd);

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

} // namespace

class RendererVulkan final : public IRenderer {
public:
  void Initialize(void *window) override {
    if (window) g_vk.window = static_cast<SDL_Window *>(window);
    // Objects are created on the first Render/Present, once the window exists.
  }

  void Render(const std::vector<GXCommand> &commands) override {
    g_vk.commands_seen += commands.size();
    init_once(g_vk);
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
