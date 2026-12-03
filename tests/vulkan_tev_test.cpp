#include "runtime/gx/vulkan_tev.h"
#include "runtime/gx/vulkan_projection.h"
#include "runtime/gx/vulkan_vertex.h"
#include <cmath>
#include <cstdio>
using namespace nwii::runtime::gx;
int main() {
  GXState s{};
  s.numTevStages = 2;
  s.bp[0xe0] = 255 | (0x7ffu << 12); // red 1, alpha -1/255
  s.bp[0xe1] = 127 | (64u << 12);
  s.bp[0xe2] = 0x800000 | 255;
  s.bp[0xe3] = 0x800000 | (128u << 12);
  s.tevStages[1].colorInA = 8;
  s.tevStages[1].colorRegId = 3;
  s.tevStages[1].texMap = 7;
  s.tevStages[0].texMap = 0;
  s.texStages[0].format = 1; s.texStages[0].height = 456;
  s.texStages[7].format = 1; s.texStages[7].height = 232;
  s.bp[0xc3] = 4; // stage 1 texture swap table 1
  s.bp[0xf8] = 2 | (1u << 2);
  s.bp[0xf9] = 0 | (3u << 2);
  s.bp[0xf6] = (13u << 14) | (17u << 19);
  s.alphaTest.comp0 = 4;
  s.alphaTest.comp1 = 6;
  s.alphaTest.logic = 1;
  s.alphaTest.ref0 = 128;
  auto u = MakeVulkanTevUniform(s, true);
  s.projSet = true;
  s.projType = 1;
  s.projection[0] = 2.f / 608; s.projection[1] = -1.f;
  s.projection[2] = -2.f / 456; s.projection[3] = 1.f;
  s.projection[4] = -0.01f; s.projection[5] = -1.f;
  const auto strap_projection = VulkanProjection(s);
  // The following XF projection belongs to another draw, not the strap.
  s.projType = 0;
  s.projection[0] = 1.35f; s.projection[4] = 0.5f;
  const auto perspective_projection = VulkanProjection(s);
  VertexData vertex{};
  vertex.has_tex[0] = true; vertex.tex[0][0] = 0.25f; vertex.tex[0][1] = 0.75f;
  vertex.texMtxIdx[0] = 30; s.numTexGens = 1;
  float *m = &s.posMatrices[120];
  m[0] = 2; m[3] = 1; m[5] = 3; m[7] = -1;
  const auto uv = VulkanTextureCoord(s, vertex);
  m[0] = 4; // A later XF write must not change the already emitted UV.
  const auto uv_after = VulkanTextureCoord(s, vertex);
  bool ok = u.num_stages == 2 && std::fabs(u.tevcol[0][0] - 1) < 1e-6 &&
      std::fabs(u.tevcol[0][3] + 1.f/255) < 1e-6 &&
      std::fabs(u.tevcol[0][1] - 64.f/255) < 1e-6 &&
      u.csel[1][0] == 8 && u.regs[1][0] == 3 && u.regs[1][2] == 7 &&
      u.tswz[1][0] == 2 && u.tswz[1][1] == 1 &&
      u.tswz[1][2] == 0 && u.tswz[1][3] == 3 &&
      u.alpha_control[0] == 4 && u.alpha_control[1] == 6 &&
      u.alpha_control[2] == 1 && u.alpha_control[3] == 0 &&
      std::fabs(u.alpha_ref[0] - 128.f/255) < 1e-6 &&
      u.texture_flags[0][0] == 0 && u.texture_flags[1][0] == 1 &&
      std::fabs(u.kcol[1][0] - 1.f) < 1e-6 &&
      std::fabs(u.kcol[1][1] - 128.f/255) < 1e-6 &&
      std::fabs(u.kalpha[1][0] - 1.f) < 1e-6 &&
      std::fabs(strap_projection[0] - 2.f/608) < 1e-6 &&
      strap_projection[12] == -1.f && strap_projection[14] == -1.f &&
      strap_projection[15] == 1.f && perspective_projection[11] == -1.f &&
      perspective_projection[15] == 0.f &&
      std::fabs(uv[0] - 1.5f) < 1e-6 && std::fabs(uv[1] - 1.25f) < 1e-6 &&
      std::fabs(uv_after[0] - 2.f) < 1e-6;
  GXState always{};
  always.alphaTest.comp0 = 7;
  always.alphaTest.comp1 = 7;
  always.alphaTest.logic = 1;
  ok = ok && VulkanAlphaTestAlwaysPasses(always) &&
       MakeVulkanTevUniform(always).alpha_control[3] == 1;
  always.alphaTest.logic = 2;
  ok = ok && !VulkanAlphaTestAlwaysPasses(always);
  always.alphaTest.comp1 = 4;
  always.alphaTest.logic = 1;
  ok = ok && VulkanAlphaTestAlwaysPasses(always);
  if (!ok) std::fprintf(stderr, "TEV uniform snapshot mismatch\n");
  return ok ? 0 : 1;
}
