#include "runtime/gx/renderer.h"
#include "runtime/config.h"

namespace nwii::runtime::gx {

std::unique_ptr<IRenderer> CreateRendererGL();

std::unique_ptr<IRenderer> IRenderer::Create() {
    return CreateRendererGL();
}

} 
