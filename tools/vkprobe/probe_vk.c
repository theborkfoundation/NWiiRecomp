/*
 * Vulkan present gate for the wii-lie beds.
 *
 * Creates an SDL2 window on whatever display SDL picks (the Wayland kiosk),
 * a swapchain, and clears it to a known blue for N seconds. It prints the
 * chosen physical device and surface/swapchain details so a run is evidence
 * in itself; capture the window with grim to confirm it is really presenting.
 *
 *   cc probe_vk.c $(pkg-config --cflags --libs sdl2) -lvulkan -o probe_vk
 *   PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1 ./probe_vk 3
 */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WIDTH 640
#define HEIGHT 480

#define VK_CHECK(x)                                                            \
    do {                                                                       \
        VkResult _r = (x);                                                     \
        if (_r != VK_SUCCESS) {                                                \
            fprintf(stderr, "%s failed: VkResult %d (%s:%d)\n", #x, (int)_r,   \
                    __FILE__, __LINE__);                                       \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    double seconds = argc > 1 ? atof(argv[1]) : 3.0;

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow(
        "vkprobe", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, WIDTH,
        HEIGHT, SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }

    unsigned ext_count = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(window, &ext_count, NULL)) {
        fprintf(stderr, "get instance extensions: %s\n", SDL_GetError());
        return 1;
    }
    const char **exts = calloc(ext_count, sizeof(*exts));
    if (!SDL_Vulkan_GetInstanceExtensions(window, &ext_count, exts)) {
        fprintf(stderr, "get instance extensions: %s\n", SDL_GetError());
        return 1;
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "nwii-vkprobe",
        .apiVersion = VK_API_VERSION_1_0,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = exts,
    };
    VkInstance instance;
    VK_CHECK(vkCreateInstance(&ici, NULL, &instance));
    printf("surface extensions:");
    for (unsigned i = 0; i < ext_count; ++i) printf(" %s", exts[i]);
    printf("\n");

    uint32_t dev_count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &dev_count, NULL));
    if (!dev_count) {
        fprintf(stderr, "no Vulkan physical devices\n");
        return 2;
    }
    VkPhysicalDevice *devs = calloc(dev_count, sizeof(*devs));
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &dev_count, devs));

    int chosen = -1;
    for (uint32_t i = 0; i < dev_count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        printf("device %u: %s  type=%d  api=%u.%u.%u  driver=0x%08x\n", i,
               p.deviceName, (int)p.deviceType,
               VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
               VK_VERSION_PATCH(p.apiVersion), p.driverVersion);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) chosen = (int)i;
    }
    if (chosen < 0) chosen = 0;

    VkPhysicalDevice phys = devs[chosen];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    printf("using device %d: %s\n", chosen, props.deviceName);

    VkSurfaceKHR surface;
    if (!SDL_Vulkan_CreateSurface(window, instance, &surface)) {
        fprintf(stderr, "SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return 1;
    }

    uint32_t q_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &q_count, NULL);
    VkQueueFamilyProperties *qs = calloc(q_count, sizeof(*qs));
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &q_count, qs);
    int qfam = -1;
    for (uint32_t i = 0; i < q_count; ++i) {
        VkBool32 present = 0;
        vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &present);
        if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
            qfam = (int)i;
            break;
        }
    }
    if (qfam < 0) {
        fprintf(stderr, "no graphics+present queue family\n");
        return 2;
    }
    printf("queue family %d: %u queues\n", qfam, qs[qfam].queueCount);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = (uint32_t)qfam,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    const char *dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = dev_exts,
    };
    VkDevice device;
    VK_CHECK(vkCreateDevice(phys, &dci, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, (uint32_t)qfam, 0, &queue);

    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
    uint32_t nfmt = 0, npmode = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nfmt, NULL);
    VkSurfaceFormatKHR *fmts = calloc(nfmt, sizeof(*fmts));
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nfmt, fmts);
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &npmode, NULL);
    VkPresentModeKHR *modes = calloc(npmode, sizeof(*modes));
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &npmode, modes);

    printf("formats: %u\n", nfmt);
    for (uint32_t i = 0; i < nfmt && i < 4; ++i)
        printf("  fmt %u colorspace %u\n", fmts[i].format,
               fmts[i].colorSpace);
    printf("present modes: %u:", npmode);
    for (uint32_t i = 0; i < npmode; ++i) printf(" %d", (int)modes[i]);
    printf("\n");
    printf("extent: %ux%u  min images %u  max %u  transform %d\n",
           caps.currentExtent.width, caps.currentExtent.height,
           caps.minImageCount, caps.maxImageCount, (int)caps.currentTransform);

    VkSurfaceFormatKHR fmt = fmts[0];
    for (uint32_t i = 0; i < nfmt; ++i)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) fmt = fmts[i];
    VkPresentModeKHR pmode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < npmode; ++i)
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) pmode = modes[i];

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        extent.width = WIDTH;
        extent.height = HEIGHT;
    }
    uint32_t image_count = caps.minImageCount + 1;
    if (caps.maxImageCount && image_count > caps.maxImageCount)
        image_count = caps.maxImageCount;

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = fmt.format,
        .imageColorSpace = fmt.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = pmode,
        .clipped = VK_TRUE,
    };
    VkSwapchainKHR swapchain;
    VkResult sc = vkCreateSwapchainKHR(device, &sci, NULL, &swapchain);
    if (sc != VK_SUCCESS) {
        fprintf(stderr, "vkCreateSwapchainKHR failed: %d\n", (int)sc);
        return 3;
    }

    uint32_t nimg = 0;
    VK_CHECK(vkGetSwapchainImagesKHR(device, swapchain, &nimg, NULL));
    VkImage *img = calloc(nimg, sizeof(*img));
    VK_CHECK(vkGetSwapchainImagesKHR(device, swapchain, &nimg, img));
    printf("swapchain: %u images, %ux%u, format %d, present mode %d\n", nimg,
           extent.width, extent.height, (int)fmt.format, (int)pmode);

    VkImageView *views = calloc(nimg, sizeof(*views));
    for (uint32_t i = 0; i < nimg; ++i) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = img[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = fmt.format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        VK_CHECK(vkCreateImageView(device, &vci, NULL, &views[i]));
    }

    VkAttachmentDescription att = {
        .format = fmt.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo rci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &sub,
    };
    VkRenderPass pass;
    VK_CHECK(vkCreateRenderPass(device, &rci, NULL, &pass));

    VkFramebuffer *fbs = calloc(nimg, sizeof(*fbs));
    for (uint32_t i = 0; i < nimg; ++i) {
        VkFramebufferCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = pass,
            .attachmentCount = 1,
            .pAttachments = &views[i],
            .width = extent.width,
            .height = extent.height,
            .layers = 1,
        };
        VK_CHECK(vkCreateFramebuffer(device, &fci, NULL, &fbs[i]));
    }

    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = (uint32_t)qfam,
    };
    VkCommandPool pool;
    VK_CHECK(vkCreateCommandPool(device, &pci, NULL, &pool));
    VkCommandBuffer cmds[8];
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = nimg,
    };
    VK_CHECK(vkAllocateCommandBuffers(device, &cai, cmds));

    VkClearValue clear = {.color = {{0.1f, 0.5f, 0.9f, 1.0f}}};
    for (uint32_t i = 0; i < nimg; ++i) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK_CHECK(vkBeginCommandBuffer(cmds[i], &bi));
        VkRenderPassBeginInfo rbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = pass,
            .framebuffer = fbs[i],
            .renderArea = {{0, 0}, extent},
            .clearValueCount = 1,
            .pClearValues = &clear,
        };
        vkCmdBeginRenderPass(cmds[i], &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cmds[i]);
        VK_CHECK(vkEndCommandBuffer(cmds[i]));
    }

    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fci2 = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphore sem_img, sem_draw;
    VkFence fence;
    VK_CHECK(vkCreateSemaphore(device, &semi, NULL, &sem_img));
    VK_CHECK(vkCreateSemaphore(device, &semi, NULL, &sem_draw));
    VK_CHECK(vkCreateFence(device, &fci2, NULL, &fence));

    double t0 = now_sec(), t = t0;
    long frames = 0;
    while ((t = now_sec()) - t0 < seconds) {
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_QUIT) seconds = 0;

        uint32_t index = 0;
        VkResult r = vkAcquireNextImageKHR(device, swapchain, 1000000000ull,
                                           sem_img, VK_NULL_HANDLE, &index);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) continue;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            fprintf(stderr, "acquire failed: %d\n", (int)r);
            break;
        }
        VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &sem_img,
            .pWaitDstStageMask = &wait,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmds[index],
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &sem_draw,
        };
        VK_CHECK(vkQueueSubmit(queue, 1, &si, fence));
        VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 1000000000ull));
        VK_CHECK(vkResetFences(device, 1, &fence));

        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &sem_draw,
            .swapchainCount = 1,
            .pSwapchains = &swapchain,
            .pImageIndices = &index,
        };
        r = vkQueuePresentKHR(queue, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR &&
            r != VK_ERROR_OUT_OF_DATE_KHR) {
            fprintf(stderr, "present failed: %d\n", (int)r);
            break;
        }
        ++frames;
    }
    double dt = t - t0;
    printf("presented %ld frames in %.2fs = %.1f fps\n", frames, dt,
           dt > 0 ? frames / dt : 0.0);
    fflush(stdout);

    vkDeviceWaitIdle(device);
    return 0;
}
