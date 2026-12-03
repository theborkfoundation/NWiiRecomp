#pragma once
#include "runtime/gx_command.h"
#include "runtime/gx_state.h"
#include <array>

namespace nwii::runtime::gx {
// Match the existing GL renderer's per-vertex texture-matrix handling. The
// selected matrix is snapshot here, before later XF writes in the frame.
inline std::array<float, 2> VulkanTextureCoord(const GXState &state, const VertexData &v) {
  if (!v.has_tex[0]) return {0.f, 0.f};
  const float u = v.tex[0][0], t = v.tex[0][1];
  const unsigned index = v.texMtxIdx[0];
  if (state.numTexGens > 0 && index >= 30 && index * 4 + 8 <= 256) {
    const float *m = &state.posMatrices[index * 4];
    if (m[0] || m[1] || m[3] || m[4] || m[5] || m[7])
      return {m[0]*u + m[1]*t + m[2] + m[3],
              m[4]*u + m[5]*t + m[6] + m[7]};
  }
  return {u, t};
}
} // namespace nwii::runtime::gx
