#pragma once

#include "runtime/gx_state.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace nwii::runtime::gx {

// Matches the parallel std140 arrays in shaders/vulkan/tev.frag. Keep this
// independent of Vulkan headers so state packing can be tested without a GPU.
struct alignas(16) VulkanTevUniform {
  int32_t num_stages;
  int32_t padding[3];
  float konst[4][4];
  float tevcol[4][4];
  int32_t csel[16][4], asel[16][4], cop[16][4], aop[16][4], regs[16][4];
  float kcol[16][4], kalpha[16][4];
  int32_t rswz[16][4], tswz[16][4];
  int32_t alpha_control[4]; // comp0, comp1, logic, disabled
  float alpha_ref[4];
  int32_t texture_flags[16][4]; // x: apply signed chroma bias
  float mat[2][4], amb[2][4];
  int32_t chan_ctrl[4];
  float light_col[8][4], light_pos[8][4], light_dir[8][4];
  float light_cos[8][4], light_dist[8][4];
  int32_t color_chan[16][4];
};
static_assert(offsetof(VulkanTevUniform, konst) == 16);
static_assert(offsetof(VulkanTevUniform, tevcol) == 80);
static_assert(offsetof(VulkanTevUniform, csel) == 144);
static_assert(offsetof(VulkanTevUniform, tswz) == 2192);
static_assert(offsetof(VulkanTevUniform, alpha_control) == 2448);
static_assert(offsetof(VulkanTevUniform, texture_flags) == 2480);
static_assert(offsetof(VulkanTevUniform, mat) == 2736);
static_assert(offsetof(VulkanTevUniform, chan_ctrl) == 2800);
static_assert(offsetof(VulkanTevUniform, light_col) == 2816);
static_assert(offsetof(VulkanTevUniform, color_chan) == 3456);
static_assert(sizeof(VulkanTevUniform) == 3712);

inline bool VulkanAlphaTestAlwaysPasses(const GXState &state) {
  static const bool no_alpha_test = std::getenv("NWII_NOALPHATEST") != nullptr;
  if (no_alpha_test) return true;
  const uint8_t c0 = state.alphaTest.comp0;
  const uint8_t c1 = state.alphaTest.comp1;
  const uint8_t logic = state.alphaTest.logic;
  if (c0 == 7 && c1 == 7 && logic != 2) return true;
  if (logic == 1 && (c0 == 7 || c1 == 7)) return true;
  return false;
}

template <typename Fn>
inline void ForEachActiveTevRange(int num_stages, bool include_lights, Fn &&fn) {
  const size_t stage_bytes =
      static_cast<size_t>(std::clamp(num_stages, 1, 16)) * 16u;
  fn(size_t{0}, offsetof(VulkanTevUniform, csel));
  static constexpr size_t kStageOffsets[] = {
      offsetof(VulkanTevUniform, csel),
      offsetof(VulkanTevUniform, asel),
      offsetof(VulkanTevUniform, cop),
      offsetof(VulkanTevUniform, aop),
      offsetof(VulkanTevUniform, regs),
      offsetof(VulkanTevUniform, kcol),
      offsetof(VulkanTevUniform, kalpha),
      offsetof(VulkanTevUniform, rswz),
      offsetof(VulkanTevUniform, tswz),
      offsetof(VulkanTevUniform, texture_flags),
      offsetof(VulkanTevUniform, color_chan),
  };
  for (size_t off : kStageOffsets) fn(off, stage_bytes);
  fn(offsetof(VulkanTevUniform, alpha_control), size_t{32});
  fn(offsetof(VulkanTevUniform, mat), size_t{80});
  if (include_lights) fn(offsetof(VulkanTevUniform, light_col), size_t{640});
}

inline size_t CopyActiveTevUniform(void *dst, const VulkanTevUniform &u,
                                   bool include_lights) {
  auto *out = static_cast<char *>(dst);
  const auto *src = reinterpret_cast<const char *>(&u);
  size_t total = 0;
  ForEachActiveTevRange(u.num_stages, include_lights, [&](size_t off, size_t len) {
    std::memcpy(out + off, src + off, len);
    total += len;
  });
  return total;
}

inline bool ActiveTevUniformEqual(const VulkanTevUniform &a,
                                  const VulkanTevUniform &b,
                                  bool include_lights) {
  if (a.num_stages != b.num_stages) return false;
  const auto *pa = reinterpret_cast<const char *>(&a);
  const auto *pb = reinterpret_cast<const char *>(&b);
  bool equal = true;
  ForEachActiveTevRange(a.num_stages, include_lights, [&](size_t off, size_t len) {
    if (equal && std::memcmp(pa + off, pb + off, len) != 0) equal = false;
  });
  return equal;
}

inline VulkanTevUniform MakeVulkanTevUniform(const GXState &state, bool chroma_bias = false) {
  VulkanTevUniform u{};
  auto unpack = [](uint32_t c, float *out) {
    out[0] = ((c >> 24) & 255) / 255.f;
    out[1] = ((c >> 16) & 255) / 255.f;
    out[2] = ((c >> 8) & 255) / 255.f;
    out[3] = (c & 255) / 255.f;
  };
  for (int i = 0; i < 2; ++i) {
    unpack(state.xf[0x00c + i], u.mat[i]);
    unpack(state.xf[0x00a + i], u.amb[i]);
  }
  for (int i = 0; i < 4; ++i) u.chan_ctrl[i] = state.xf[0x00e + i];
  for (int i = 0; i < 8; ++i) {
    const float *light = state.lights[i];
    uint32_t color;
    std::memcpy(&color, &light[3], sizeof(color));
    unpack(color, u.light_col[i]);
    for (int j = 0; j < 3; ++j) {
      u.light_cos[i][j] = light[4 + j];
      u.light_dist[i][j] = light[7 + j];
      u.light_pos[i][j] = light[10 + j];
      u.light_dir[i][j] = light[13 + j];
    }
  }
  u.num_stages = std::clamp<int>(state.numTevStages, 1, 16);
  u.alpha_control[0] = state.alphaTest.comp0;
  u.alpha_control[1] = state.alphaTest.comp1;
  u.alpha_control[2] = state.alphaTest.logic;
  u.alpha_control[3] = VulkanAlphaTestAlwaysPasses(state) ? 1 : 0;
  u.alpha_ref[0] = state.alphaTest.ref0 / 255.f;
  u.alpha_ref[1] = state.alphaTest.ref1 / 255.f;
  uint32_t max_i8_height = 0;
  if (chroma_bias) {
    for (int i = 0; i < u.num_stages; ++i) {
      unsigned map = state.tevStages[i].texMap;
      if (map < 8 && state.texStages[map].format == 1)
        max_i8_height = std::max(max_i8_height, state.texStages[map].height);
    }
  }
  auto decode = [](uint32_t w, int shift) {
    int v = (w >> shift) & 0x7ff;
    if (v & 0x400) v -= 0x800;
    return v / 255.0f;
  };
  for (int i = 0; i < 4; ++i) {
    uint32_t ra = state.bp[0xe0 + 2*i], bg = state.bp[0xe1 + 2*i];
    float *r = (ra & 0x800000) ? u.konst[i] : u.tevcol[i];
    float *b = (bg & 0x800000) ? u.konst[i] : u.tevcol[i];
    r[0] = decode(ra, 0); r[3] = decode(ra, 12);
    b[2] = decode(bg, 0); b[1] = decode(bg, 12);
  }
  for (int i = 0; i < u.num_stages; ++i) {
    const auto &s = state.tevStages[i];
    u.color_chan[i][0] = s.colorChan;
    if (s.texMap < 8 && max_i8_height && state.texStages[s.texMap].format == 1 &&
        state.texStages[s.texMap].height < max_i8_height)
      u.texture_flags[i][0] = 1;
    const int cs[] = {s.colorInA,s.colorInB,s.colorInC,s.colorInD};
    const int as[] = {s.alphaInA,s.alphaInB,s.alphaInC,s.alphaInD};
    const int co[] = {s.colorOp,s.colorBias,s.colorScale,s.colorClamp};
    const int ao[] = {s.alphaOp,s.alphaBias,s.alphaScale,s.alphaClamp};
    const int rg[] = {s.colorRegId,s.alphaRegId,s.texMap,s.texCoord};
    for (int j=0;j<4;++j) { u.csel[i][j]=cs[j]; u.asel[i][j]=as[j];
      u.cop[i][j]=co[j]; u.aop[i][j]=ao[j]; u.regs[i][j]=rg[j]; }
    uint32_t k = state.bp[0xf6 + i/2];
    const int kc = (k >> ((i&1) ? 14 : 4)) & 31;
    const int ka = (k >> ((i&1) ? 19 : 9)) & 31;
    for (int j=0;j<3;++j) {
      u.kcol[i][j] = kc <= 7 ? (8-kc)/8.f :
          kc >= 12 && kc <= 15 ? u.konst[kc-12][j] :
          kc >= 16 ? u.konst[(kc-16)%4][(kc-16)/4] : 0.f;
    }
    u.kalpha[i][0] = ka <= 7 ? (8-ka)/8.f :
        ka >= 16 ? u.konst[(ka-16)%4][(ka-16)/4] : 0.f;
    const uint32_t ae = state.bp[0xc1 + i*2];
    auto swap = [&](int table, int32_t *dst) {
      uint32_t rg = state.bp[0xf6 + table*2], ba = state.bp[0xf7 + table*2];
      dst[0] = rg & 3; dst[1] = (rg>>2)&3; dst[2] = ba&3; dst[3] = (ba>>2)&3;
    };
    swap(ae & 3, u.rswz[i]); swap((ae>>2)&3, u.tswz[i]);
  }
  return u;
}
} // namespace nwii::runtime::gx
