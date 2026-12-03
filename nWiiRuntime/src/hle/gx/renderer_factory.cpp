#include "runtime/gx/renderer.h"
#include "runtime/config.h"

#include <cstdlib>
#include <iostream>

namespace nwii::runtime::gx {

std::unique_ptr<IRenderer> CreateRendererGL();
std::unique_ptr<IRenderer> CreateRendererVulkan();

std::unique_ptr<IRenderer> IRenderer::Create() {
    if (Config::get().backend == Backend::Vulkan) {
        return CreateRendererVulkan();
    }
    return CreateRendererGL();
}

} 
