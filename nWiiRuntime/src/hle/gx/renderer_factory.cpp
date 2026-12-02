#include "runtime/gx/renderer.h"
#include "runtime/config.h"

#include <cstdlib>
#include <iostream>

namespace nwii::runtime::gx {

std::unique_ptr<IRenderer> CreateRendererGL();
std::unique_ptr<IRenderer> CreateRendererVulkan();

std::unique_ptr<IRenderer> IRenderer::Create() {
    if (Config::get().backend == Backend::Vulkan) {
#if defined(NWII_ENABLE_VULKAN) && NWII_ENABLE_VULKAN
        return CreateRendererVulkan();
#else
        // The plan's rule for this backend: a selected Vulkan that is not
        // available is an error, never a silent switch to another API.
        std::cerr << "[VK] backend = \"Vulkan\" was selected but this build has "
                     "no Vulkan support (NWII_ENABLE_VULKAN=OFF). Rebuild with "
                     "-DNWII_ENABLE_VULKAN=ON or select backend = \"OpenGLES\"."
                  << std::endl;
        std::exit(1);
#endif
    }
    return CreateRendererGL();
}

} 
