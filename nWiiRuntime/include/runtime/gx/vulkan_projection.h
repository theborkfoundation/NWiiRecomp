#pragma once
#include "runtime/gx_state.h"
#include <array>

namespace nwii::runtime::gx {
// Snapshot the GL-compatible GX projection at the point the draw is decoded.
// Later XF writes can change the frame's global state before command recording.
inline std::array<float, 16> VulkanProjection(const GXState &state) {
  std::array<float, 16> p{};
  const float *sp = state.projection;
  if (!state.projSet) {
    p[0] = p[5] = p[10] = p[15] = 1.0f;
  } else if (state.projType == 0) {
    p[0] = sp[0]; p[8] = sp[1];
    p[5] = sp[2]; p[9] = sp[3];
    p[10] = 2.0f * sp[4] - 1.0f; p[14] = 2.0f * sp[5];
    p[11] = -1.0f;
  } else {
    p[0] = sp[0]; p[12] = sp[1];
    p[5] = sp[2]; p[13] = sp[3];
    p[10] = sp[4]; p[14] = sp[5]; p[15] = 1.0f;
  }
  return p;
}
} // namespace nwii::runtime::gx
