#include "runtime/gx/renderer.h"
#include "runtime/config.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

namespace nwii::runtime::gx {
namespace {

// Bring-up backend: own the instance, surface and swapchain and present a
// cleared EFB. GX draws are counted and dropped until the pipeline work lands,
// so this is a platform gate and not a renderer.
constexpr float kClearR = 0.05f, kClearG = 0.05f, kClearB = 0.20f;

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
  std::vector<VkImageView> views;
  std::vector<VkFramebuffer> framebuffers;
  VkRenderPass pass = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  std::vector<VkCommandBuffer> cmds;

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
    std::cout << "[VK] device " << i << ": " << p.deviceName
              << " (type " << (int)p.deviceType << ", api "
              << VK_VERSION_MAJOR(p.apiVersion) << "."
              << VK_VERSION_MINOR(p.apiVersion) << ")"
              << std::endl;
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

void destroy_swapchain(VulkanState &s) {
  for (VkFramebuffer fb : s.framebuffers) vkDestroyFramebuffer(s.device, fb, nullptr);
  for (VkImageView v : s.views) vkDestroyImageView(s.device, v, nullptr);
  s.framebuffers.clear();
  s.views.clear();
  s.cmds.clear();
  if (s.pass) vkDestroyRenderPass(s.device, s.pass, nullptr);
  s.pass = VK_NULL_HANDLE;
  if (s.swapchain) vkDestroySwapchainKHR(s.device, s.swapchain, nullptr);
  s.swapchain = VK_NULL_HANDLE;
}

bool create_swapchain(VulkanState &s) {
  VkSurfaceCapabilitiesKHR caps;
  check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s.phys, s.surface, &caps),
        "surface caps");

  uint32_t nfmt = 0, nmode = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(s.phys, s.surface, &nfmt, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(nfmt);
  if (nfmt) vkGetPhysicalDeviceSurfaceFormatsKHR(s.phys, s.surface, &nfmt, fmts.data());
  vkGetPhysicalDeviceSurfacePresentModesKHR(s.phys, s.surface, &nmode, nullptr);
  std::vector<VkPresentModeKHR> modes(nmode);
  if (nmode)
    vkGetPhysicalDeviceSurfacePresentModesKHR(s.phys, s.surface, &nmode, modes.data());
  if (!nfmt || !nmode) {
    std::cerr << "[VK] surface reports no formats or present modes" << std::endl;
    return false;
  }

  VkSurfaceFormatKHR fmt = fmts[0];
  for (auto &f : fmts)
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM)
      fmt = f;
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

  VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  sci.surface = s.surface;
  sci.minImageCount = count;
  sci.imageFormat = fmt.format;
  sci.imageColorSpace = fmt.colorSpace;
  sci.imageExtent = extent;
  sci.imageArrayLayers = 1;
  sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  sci.preTransform = caps.currentTransform;
  sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  sci.presentMode = mode;
  sci.clipped = VK_TRUE;
  check(vkCreateSwapchainKHR(s.device, &sci, nullptr, &s.swapchain),
        "vkCreateSwapchainKHR");

  uint32_t nimg = 0;
  check(vkGetSwapchainImagesKHR(s.device, s.swapchain, &nimg, nullptr), "images");
  std::vector<VkImage> images(nimg);
  check(vkGetSwapchainImagesKHR(s.device, s.swapchain, &nimg, images.data()), "images");

  s.format = fmt.format;
  s.color_space = fmt.colorSpace;
  s.extent = extent;
  s.views.resize(nimg);
  for (uint32_t i = 0; i < nimg; ++i) {
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = images[i];
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(vkCreateImageView(s.device, &vci, nullptr, &s.views[i]), "image view");
  }

  VkAttachmentDescription att{};
  att.format = fmt.format;
  att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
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
  check(vkCreateRenderPass(s.device, &rci, nullptr, &s.pass), "render pass");

  s.framebuffers.resize(nimg);
  for (uint32_t i = 0; i < nimg; ++i) {
    VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fci.renderPass = s.pass;
    fci.attachmentCount = 1;
    fci.pAttachments = &s.views[i];
    fci.width = extent.width;
    fci.height = extent.height;
    fci.layers = 1;
    check(vkCreateFramebuffer(s.device, &fci, nullptr, &s.framebuffers[i]),
          "framebuffer");
  }

  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = s.pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = nimg;
  s.cmds.resize(nimg);
  check(vkAllocateCommandBuffers(s.device, &cai, s.cmds.data()), "command buffers");

  VkClearValue clear{};
  clear.color = {{kClearR, kClearG, kClearB, 1.0f}};
  for (uint32_t i = 0; i < nimg; ++i) {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(s.cmds[i], &bi), "begin cmdbuf");
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = s.pass;
    rbi.framebuffer = s.framebuffers[i];
    rbi.renderArea = {{0, 0}, extent};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(s.cmds[i], &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(s.cmds[i]);
    check(vkEndCommandBuffer(s.cmds[i]), "end cmdbuf");
  }

  std::cout << "[VK] swapchain " << extent.width << "x" << extent.height
            << ", " << nimg << " images, format " << (int)fmt.format
            << ", present mode " << (int)mode << std::endl;
  return true;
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

  VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateSemaphore(s.device, &semi, nullptr, &s.sem_image), "semaphore");
  check(vkCreateSemaphore(s.device, &semi, nullptr, &s.sem_draw), "semaphore");
  check(vkCreateFence(s.device, &fci, nullptr, &s.fence), "fence");

  if (!create_swapchain(s)) return false;

  VkPhysicalDeviceProperties p;
  vkGetPhysicalDeviceProperties(s.phys, &p);
  std::cout << "[VK] " << p.deviceName << ", api " << VK_VERSION_MAJOR(p.apiVersion)
            << "." << VK_VERSION_MINOR(p.apiVersion)
            << "; GX draws are not implemented yet, the EFB is cleared each "
               "frame"
            << std::endl;
  s.inited = true;
  return true;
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

    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &s.sem_image;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.cmds[index];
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
