// GPU integration test: draw red, copy the EFB, clear green, then sample the
// copied red pixels on the right. Requires a Vulkan-capable SDL video session.
#include "runtime/config.h"
#include "runtime/cpu_context.h"
#include "runtime/gx/renderer.h"
#include "runtime/gx_state.h"
#include <SDL2/SDL.h>
#include <array>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <string>
#include <unistd.h>

namespace nwii::runtime { CPUContext *g_ctx_ptr = nullptr; MMU *g_mmu = nullptr; }
extern uint64_t g_stat_frames;
using namespace nwii::runtime;
using namespace nwii::runtime::gx;

static GXCommand bp(uint16_t reg, uint32_t value) {
  GXCommand c{}; c.type = GXCommandType::BPRegister; c.reg = reg; c.val = value; return c;
}
static GXCommand xf(uint16_t reg, uint32_t value) {
  GXCommand c{}; c.type = GXCommandType::XFRegister; c.reg = reg;
  float bits; std::memcpy(&bits, &value, sizeof(bits)); c.payload.push_back(bits); return c;
}
static GXCommand rectangle(float x0, float x1, float y0, float y1,
                           float u0, float u1, bool textured) {
  GXCommand c{}; c.type = GXCommandType::DrawPrimitive; c.prim_type = 0x80;
  const float x[] = {x0,x1,x1,x0}, y[] = {y0,y0,y1,y1};
  const float u[] = {u0,u1,u1,u0}, v[] = {0,0,1,1};
  for (int i=0; i<4; ++i) {
    VertexData d{}; d.pos[0]=x[i]; d.pos[1]=y[i]; d.pre_xf=true; d.has_pos=true;
    d.has_color=true; d.color[0]=1; d.color[1]=textured ? 1 : 0;
    d.color[2]=textured ? 1 : 0; d.color[3]=1;
    d.has_tex[0]=textured; d.tex[0][0]=u[i]; d.tex[0][1]=v[i]; c.vertices.push_back(d);
  }
  return c;
}
static GXCommand quad(float x0, float x1, float u0, float u1, bool textured) {
  return rectangle(x0, x1, -1, 1, u0, u1, textured);
}
int main() {
  std::string prefix = "/tmp/nwii-vk-efb-test-" + std::to_string(getpid());
  setenv("NWII_SCREENSHOT", prefix.c_str(), 1); setenv("NWII_SHOT_EVERY", "1", 1);
  if (SDL_Init(SDL_INIT_VIDEO) != 0) { std::fprintf(stderr, "%s\n", SDL_GetError()); return 1; }
  SDL_Window *w = SDL_CreateWindow("Vulkan EFB test", SDL_WINDOWPOS_UNDEFINED,
      SDL_WINDOWPOS_UNDEFINED, 640, 480, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
  if (!w) { std::fprintf(stderr, "%s\n", SDL_GetError()); return 1; }
  auto ctx = std::make_unique<CPUContext>(); g_ctx_ptr=ctx.get(); g_mmu=&ctx->mmu;
  Config::get().backend = Backend::Vulkan;
  auto renderer = IRenderer::Create(); renderer->Initialize(w);
  constexpr uint32_t address = 0x1000;
  std::vector<GXCommand> cmds;
  // Use vertex material color for the EFB tests.
  cmds.push_back(xf(0x100e, 1)); cmds.push_back(xf(0x1010, 1));
  // TEV stage: zero + texture * raster color. Set the identity swap table.
  cmds.push_back(bp(0xf6, 4)); cmds.push_back(bp(0xf7, 14));
  cmds.push_back(bp(0x28, 1u << 6));
  cmds.push_back(bp(0xc0, (15u<<12) | (8u<<8) | (10u<<4) | 15u | (1u<<19)));
  cmds.push_back(bp(0xc1, (7u<<13) | (4u<<10) | (5u<<7) | (7u<<4) | (1u<<19)));
  cmds.push_back(bp(0x4f, 0xff00)); // clear alpha=1, red=0
  cmds.push_back(bp(0x50, 0xff00)); // green=1, blue=0
  cmds.push_back(quad(-1,0,0,1,false));
  cmds.push_back(bp(0x49,0));
  cmds.push_back(bp(0x4a,639 | (479u<<10)));
  cmds.push_back(bp(0x4b,address>>5));
  cmds.push_back(bp(0x52,0x800)); // copy, then clear
  cmds.push_back(bp(0x88,639 | (479u<<10) | (6u<<20)));
  cmds.push_back(bp(0x94,address>>5));
  cmds.push_back(quad(0,1,0,0.5f,true));
  g_stat_frames=1; renderer->Render(cmds); renderer->Present();
  // Re-present the same frame: copy-image layouts and descriptors must still
  // be valid even when no new GX frame arrived between presents.
  g_stat_frames=2; renderer->Present();
  // A following frame without a color clear must preserve the previous EFB.
  // This also catches accidental redraw or clear on every presentation.
  g_stat_frames=3; renderer->Render({}); renderer->Present();
  const std::string path=prefix+"_3.bmp";
  SDL_Surface *image=SDL_LoadBMP(path.c_str());
  if (!image) { std::fprintf(stderr, "capture: %s\n", SDL_GetError()); return 1; }
  auto sample=[&](int x,int y) {
    uint8_t *p=static_cast<uint8_t*>(image->pixels)+y*image->pitch+x*image->format->BytesPerPixel;
    uint32_t pixel=0; std::memcpy(&pixel,p,image->format->BytesPerPixel);
    uint8_t r,g,b,a; SDL_GetRGBA(pixel,image->format,&r,&g,&b,&a);
    return std::array<uint8_t,3>{r,g,b};
  };
  auto left=sample(160,240), right=sample(480,240);
  bool ok=left[1]>200 && left[0]<40 && right[0]>200 && right[1]<40;
  if (!ok) std::fprintf(stderr, "EFB copy/clear mismatch: left=%u,%u,%u right=%u,%u,%u\n",
      left[0],left[1],left[2],right[0],right[1],right[2]);
  SDL_FreeSurface(image); std::remove(path.c_str());
  // A copy-to-XFB with clear sets a pending clear for the *next* frame.
  g_stat_frames=4;
  renderer->Render({bp(0x4f,0xff00), bp(0x50,0x00ff), bp(0x52,0x4800)});
  renderer->Present();
  g_stat_frames=5; renderer->Render({}); renderer->Present();
  const std::string clear_path=prefix+"_5.bmp";
  image=SDL_LoadBMP(clear_path.c_str());
  if (!image) { std::fprintf(stderr, "clear capture: %s\n", SDL_GetError()); return 1; }
  const auto cleared=sample(320,240);
  if (!(cleared[2]>200 && cleared[0]<40 && cleared[1]<40)) {
    std::fprintf(stderr, "pending clear mismatch: %u,%u,%u\n", cleared[0],cleared[1],cleared[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(clear_path.c_str());
  // Redraw only the bottom half over the blue EFB, copy that half using GX's
  // bottom-origin source coordinates, then sample it across the whole frame.
  constexpr uint32_t sub_address = 0x2000;
  g_stat_frames=6;
  renderer->Render({bp(0x4f,0xff00), bp(0x50,0xff00),
      rectangle(-1,1,-1,0,0,1,false), bp(0x49,0),
      bp(0x4a,639 | (239u<<10)), bp(0x4b,sub_address>>5), bp(0x52,0x800),
      bp(0x88,639 | (239u<<10) | (6u<<20)), bp(0x94,sub_address>>5),
      quad(-1,1,0,1,true)});
  renderer->Present();
  const std::string sub_path=prefix+"_6.bmp";
  image=SDL_LoadBMP(sub_path.c_str());
  if (!image) { std::fprintf(stderr, "sub-rectangle capture: %s\n", SDL_GetError()); return 1; }
  const auto sub=sample(320,240);
  if (!(sub[0]>200 && sub[1]<40 && sub[2]<40)) {
    std::fprintf(stderr, "EFB source rectangle mismatch: %u,%u,%u\n", sub[0],sub[1],sub[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(sub_path.c_str());
  // The standard Vulkan shader must honor TEV state: output constant white
  // even though the quad's raster color is red. A texture-times-color
  // fallback would incorrectly produce red here.
  g_stat_frames=7;
  renderer->Render({bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 12u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (4u<<4) | (1u<<19)),
      quad(-1,1,0,1,false)});
  renderer->Present();
  const std::string tev_path=prefix+"_7.bmp";
  image=SDL_LoadBMP(tev_path.c_str());
  if (!image) { std::fprintf(stderr, "TEV capture: %s\n", SDL_GetError()); return 1; }
  const auto tev=sample(320,240);
  if (!(tev[0]>200 && tev[1]>200 && tev[2]>200)) {
    std::fprintf(stderr, "TEV output mismatch: %u,%u,%u\n", tev[0],tev[1],tev[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(tev_path.c_str());
  // Both quads have red vertices. Channel 0 takes its material RGB from XF,
  // so its first draw must be black and the second must be red. This is the
  // same distinction used by an offset text shadow and its foreground.
  g_stat_frames=8;
  renderer->Render({bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x100e, 0), xf(0x1010, 1), xf(0x100c, 0x000000ff),
      quad(-1,0,0,1,false), xf(0x100c, 0xff0000ff), quad(0,1,0,1,false)});
  renderer->Present();
  const std::string material_path=prefix+"_8.bmp";
  image=SDL_LoadBMP(material_path.c_str());
  if (!image) { std::fprintf(stderr, "material capture: %s\n", SDL_GetError()); return 1; }
  const auto shadow=sample(160,240), foreground=sample(480,240);
  if (!(shadow[0]<40 && shadow[1]<40 && shadow[2]<40 &&
        foreground[0]>200 && foreground[1]<40 && foreground[2]<40)) {
    std::fprintf(stderr, "material color mismatch: shadow=%u,%u,%u foreground=%u,%u,%u\n",
        shadow[0],shadow[1],shadow[2],foreground[0],foreground[1],foreground[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(material_path.c_str());
  // Stage order can select either raster channel. Channel 1 uses the XF
  // material and ambient register with lighting enabled and no lights;
  // channel 0 uses the red vertex color.
  g_stat_frames=9;
  renderer->Render({xf(0x100f, 2), xf(0x1011, 1),
      xf(0x100d, 0xffffffff), xf(0x100b, 0x0000ffff),
      bp(0x28, (1u<<6) | (1u<<7)), quad(-1,0,0,1,false),
      xf(0x100e, 1), bp(0x28, 1u<<6), quad(0,1,0,1,false)});
  renderer->Present();
  const std::string channel_path=prefix+"_9.bmp";
  image=SDL_LoadBMP(channel_path.c_str());
  if (!image) { std::fprintf(stderr, "channel capture: %s\n", SDL_GetError()); return 1; }
  const auto channel1=sample(160,240), channel0=sample(480,240);
  if (!(channel1[2]>200 && channel1[0]<40 && channel1[1]<40 &&
        channel0[0]>200 && channel0[1]<40 && channel0[2]<40)) {
    std::fprintf(stderr, "raster channel mismatch: channel1=%u,%u,%u channel0=%u,%u,%u\n",
        channel1[0],channel1[1],channel1[2],channel0[0],channel0[1],channel0[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(channel_path.c_str());
  // GX blend dst_factor=2 means SRC_COLOR, not DST_COLOR. Over a green EFB,
  // blending red with src=ONE (1), dst=SRC_COLOR (2) must produce red (not
  // yellow). Two consecutive identical quads also exercise draw batching.
  g_stat_frames=10;
  renderer->Render({xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0x00ff00ff),
      bp(0x41, 0), quad(-1,1,0,1,false),
      xf(0x100c, 0xff0000ff), bp(0x41, 1u | (2u<<5) | (1u<<8)),
      quad(-1,0,0,1,false), quad(0,1,0,1,false)});
  renderer->Present();
  const std::string blend_path=prefix+"_10.bmp";
  image=SDL_LoadBMP(blend_path.c_str());
  if (!image) { std::fprintf(stderr, "blend capture: %s\n", SDL_GetError()); return 1; }
  const auto blend_l=sample(160,240), blend_r=sample(480,240);
  if (!(blend_l[0]>200 && blend_l[1]<40 && blend_l[2]<40 &&
        blend_r[0]>200 && blend_r[1]<40 && blend_r[2]<40)) {
    std::fprintf(stderr, "blend dst factor mismatch: left=%u,%u,%u right=%u,%u,%u\n",
        blend_l[0],blend_l[1],blend_l[2],blend_r[0],blend_r[1],blend_r[2]);
    ok=false;
  }
  SDL_FreeSurface(image); std::remove(blend_path.c_str());

  // F-0009: MEM2 EFB copy (0x10001000) must not alias MEM1 (0x00001000).
  constexpr uint32_t mem1_addr = 0x00001000u;
  constexpr uint32_t mem2_addr = 0x10001000u;
  g_stat_frames = 11;
  renderer->Render({
      xf(0x100e, 0), xf(0x1010, 0),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      bp(0x41, 0), bp(0x49, 0), bp(0x4a, 639 | (479u<<10)),
      xf(0x100c, 0xff0000ff), quad(-1, 1, 0, 1, false),
      bp(0x4b, mem1_addr >> 5), bp(0x52, 0x800),
      xf(0x100c, 0x0000ffff), quad(-1, 1, 0, 1, false),
      bp(0x4b, mem2_addr >> 5), bp(0x52, 0x800),
      // Sample MEM1 (left -> red) and MEM2 (right -> blue).
      xf(0x100c, 0xffffffff),
      bp(0xc0, (15u<<12) | (8u<<8) | (10u<<4) | 15u | (1u<<19)),
      bp(0xc1, (7u<<13) | (4u<<10) | (5u<<7) | (7u<<4) | (1u<<19)),
      bp(0x28, 1u << 6), bp(0x88, 639 | (479u<<10) | (6u<<20)),
      bp(0x94, mem1_addr >> 5), quad(-1, 0, 0, 1, true),
      bp(0x94, mem2_addr >> 5), quad(0, 1, 0, 1, true),
  });
  renderer->Present();
  const std::string alias_path = prefix + "_11.bmp";
  image = SDL_LoadBMP(alias_path.c_str());
  if (!image) { std::fprintf(stderr, "alias capture: %s\n", SDL_GetError()); return 1; }
  const auto m1 = sample(160, 240), m2 = sample(480, 240);
  if (!(m1[0] > 200 && m1[2] < 40 && m2[2] > 200 && m2[0] < 40)) {
    std::fprintf(stderr, "MEM1/MEM2 alias mismatch: m1=%u,%u,%u m2=%u,%u,%u\n",
        m1[0], m1[1], m1[2], m2[0], m2[1], m2[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(alias_path.c_str());

  // F-0009: EFB copy textures must honor stage wrap_s/wrap_t (clamp vs repeat).
  constexpr uint32_t wrap_addr = 0x3000u;
  g_stat_frames = 12;
  renderer->Render({
      xf(0x100e, 0), xf(0x1010, 0),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x100c, 0x00ff00ff), quad(-1, 0, 0, 1, false),
      xf(0x100c, 0x0000ffff), quad(0, 1, 0, 1, false),
      bp(0x49, 0), bp(0x4a, 639 | (479u<<10)),
      bp(0x4b, wrap_addr >> 5), bp(0x52, 0x800),
      xf(0x100c, 0xffffffff),
      bp(0xc0, (15u<<12) | (8u<<8) | (10u<<4) | 15u | (1u<<19)),
      bp(0xc1, (7u<<13) | (4u<<10) | (5u<<7) | (7u<<4) | (1u<<19)),
      bp(0x88, 639 | (479u<<10) | (6u<<20)), bp(0x94, wrap_addr >> 5),
      bp(0x80, 0), rectangle(-1, 1, 0, 1, 0, 2, true),   // top: clamp -> right=blue
      bp(0x80, 1), rectangle(-1, 1, -1, 0, 0, 2, true),  // bottom: repeat -> right=green
  });
  renderer->Present();
  const std::string wrap_path = prefix + "_12.bmp";
  image = SDL_LoadBMP(wrap_path.c_str());
  if (!image) { std::fprintf(stderr, "wrap capture: %s\n", SDL_GetError()); return 1; }
  const auto clamp_r = sample(400, 120), repeat_r = sample(400, 360);
  if (!(clamp_r[2] > 200 && clamp_r[1] < 40 &&
        repeat_r[1] > 200 && repeat_r[2] < 40)) {
    std::fprintf(stderr, "EFB wrap mismatch: clamp=%u,%u,%u repeat=%u,%u,%u\n",
        clamp_r[0], clamp_r[1], clamp_r[2], repeat_r[0], repeat_r[1], repeat_r[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(wrap_path.c_str());

  // F-0008 + F-0009 + F-0010: CPU write overwrites an EFB copy address, and
  // TEV map=1 / tc=1 with texMtxIdx[1] works without has_tex[0].
  constexpr uint32_t ram_addr = 0x4000u;
  g_stat_frames = 13;
  renderer->Render({
      xf(0x100e, 0), xf(0x1010, 0),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x100c, 0x00ff00ff), quad(-1, 1, 0, 1, false),
      bp(0x49, 0), bp(0x4a, 7 | (3u<<10)),
      bp(0x4b, ram_addr >> 5), bp(0x52, 0x800),
  });
  renderer->Present();
  std::remove((prefix + "_13.bmp").c_str());

  // Overwrite 0x4000 with an 8x4 RGBA8 CPU texture: left tile red, right tile blue.
  for (uint32_t i = 0; i < 16; ++i) {
    ctx->mmu.write16(ram_addr + i * 2, 0xFFFFu);
    ctx->mmu.write16(ram_addr + 32 + i * 2, 0x0000u);
    ctx->mmu.write16(ram_addr + 64 + i * 2, 0xFF00u);
    ctx->mmu.write16(ram_addr + 96 + i * 2, 0x00FFu);
  }
  GXCommand mtx1{};
  mtx1.type = GXCommandType::XFRegister;
  mtx1.reg = 33 * 4;
  mtx1.payload = {1,0,0,0.5f, 0,1,0,0, 0,0,1,0};
  GXCommand map1_quad{};
  map1_quad.type = GXCommandType::DrawPrimitive;
  map1_quad.prim_type = 0x80;
  const float qx[] = {-1, 1, 1, -1}, qy[] = {-1, -1, 1, 1};
  for (int i = 0; i < 4; ++i) {
    VertexData d{};
    d.pos[0] = qx[i]; d.pos[1] = qy[i]; d.pre_xf = true; d.has_pos = true;
    d.has_color = true;
    d.color[0] = d.color[1] = d.color[2] = d.color[3] = 1.0f;
    d.has_tex[0] = false;
    d.has_tex[1] = true; d.tex[1][0] = 0.25f; d.tex[1][1] = 0.5f;
    d.texMtxIdx[1] = 33;
    map1_quad.vertices.push_back(d);
  }
  g_stat_frames = 14;
  renderer->Render({
      mtx1, bp(0x00, 2),
      xf(0x100c, 0xffffffff),
      bp(0xc0, (15u<<12) | (8u<<8) | (10u<<4) | 15u | (1u<<19)),
      bp(0xc1, (7u<<13) | (4u<<10) | (5u<<7) | (7u<<4) | (1u<<19)),
      // map=1, coord=1 in BP 0x28: bits [2:0]=1 (map), [5:3]=1 (coord) -> 9.
      bp(0x28, (9u) | (1u<<6)),
      bp(0x89, 7 | (3u<<10) | (6u<<20)),
      bp(0x95, ram_addr >> 5),
      map1_quad,
  });
  renderer->Present();
  const std::string cpu_path = prefix + "_14.bmp";
  image = SDL_LoadBMP(cpu_path.c_str());
  if (!image) { std::fprintf(stderr, "cpu-over-efb capture: %s\n", SDL_GetError()); return 1; }
  const auto sampled = sample(320, 240);
  if (!(sampled[2] > 200 && sampled[0] < 40 && sampled[1] < 40)) {
    std::fprintf(stderr, "CPU overwrite / map1 / tc1 mismatch: %u,%u,%u\n",
        sampled[0], sampled[1], sampled[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(cpu_path.c_str());

  // F-0014: lit draw with zero normal & zero light distance must not produce NaN.
  // With specular/spot light 0 active (lightmask=1, attnfunc=3) and zero
  // lightDistAtt denominator, ambient red still renders red cleanly.
  g_stat_frames = 15;
  renderer->Render({
      bp(0x00, 1), bp(0x28, 1u << 6),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x0603, 0xffffffff), xf(0x0607, 0), xf(0x0608, 0), xf(0x0609, 0),
      xf(0x100a, 0xff0000ff), xf(0x100c, 0xffffffff),
      xf(0x100e, 0x2u | (1u<<2) | (3u<<9)), xf(0x1010, 0),
      quad(-1, 1, 0, 1, false),
  });
  renderer->Present();
  const std::string nan_path = prefix + "_15.bmp";
  image = SDL_LoadBMP(nan_path.c_str());
  if (!image) { std::fprintf(stderr, "NaN-guard capture: %s\n", SDL_GetError()); return 1; }
  const auto lit_px = sample(320, 240);
  if (!(lit_px[0] > 200 && lit_px[1] < 40 && lit_px[2] < 40)) {
    std::fprintf(stderr, "NaN-guard mismatch: %u,%u,%u\n",
        lit_px[0], lit_px[1], lit_px[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(nan_path.c_str());

  // F-0011 + F-0012: exceed kMaxCachedTextures (512) across frames using the
  // pooled staging/device allocators, triggering LRU eviction cleanly.
  constexpr uint32_t pool_base = 0x50000u;
  std::vector<GXCommand> batch_cmds;
  batch_cmds.push_back(xf(0x100e, 0));
  batch_cmds.push_back(xf(0x1010, 0));
  batch_cmds.push_back(xf(0x100c, 0xffffffff));
  batch_cmds.push_back(bp(0x00, 1));
  batch_cmds.push_back(bp(0x28, 1u << 6));
  batch_cmds.push_back(bp(0xc0, (15u<<12) | (8u<<8) | (10u<<4) | 15u | (1u<<19)));
  batch_cmds.push_back(bp(0xc1, (7u<<13) | (4u<<10) | (5u<<7) | (7u<<4) | (1u<<19)));
  batch_cmds.push_back(bp(0x88, 3 | (3u<<10) | (6u<<20)));
  for (uint32_t t = 0; t < 270; ++t) {
    const uint32_t addr = pool_base + t * 64u;
    for (uint32_t i = 0; i < 16; ++i) {
      ctx->mmu.write16(addr + i * 2, 0xFFFFu);
      ctx->mmu.write16(addr + 32 + i * 2, 0x0000u);
    }
    batch_cmds.push_back(bp(0x94, addr >> 5));
    batch_cmds.push_back(quad(-1, 1, 0, 1, true));
  }
  g_stat_frames = 16;
  renderer->Render(batch_cmds);
  renderer->Present();
  std::vector<GXCommand> batch_cmds2;
  for (uint32_t t = 270; t < 530; ++t) {
    const uint32_t addr = pool_base + t * 64u;
    for (uint32_t i = 0; i < 16; ++i) {
      ctx->mmu.write16(addr + i * 2, 0xFF00u);
      ctx->mmu.write16(addr + 32 + i * 2, 0x00FFu);
    }
    batch_cmds2.push_back(bp(0x94, addr >> 5));
    batch_cmds2.push_back(quad(-1, 1, 0, 1, true));
  }
  g_stat_frames = 17;
  renderer->Render(batch_cmds2);
  renderer->Present();
  g_stat_frames = 18;
  renderer->Render({});
  renderer->Present();
  const std::string lru_path = prefix + "_18.bmp";
  image = SDL_LoadBMP(lru_path.c_str());
  if (!image) { std::fprintf(stderr, "LRU capture: %s\n", SDL_GetError()); return 1; }
  const auto lru_px = sample(320, 240);
  if (!(lru_px[2] > 200 && lru_px[0] < 40 && lru_px[1] < 40)) {
    std::fprintf(stderr, "LRU pool mismatch: %u,%u,%u\n",
        lru_px[0], lru_px[1], lru_px[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(lru_path.c_str());

  // Exercise every GX TEV color compare mode, including independent RGB8
  // comparisons, and select different final color/alpha destination registers.
  // A=(160,60,30), B=(100,100,30); C=white and D=zero.
  std::vector<GXCommand> compare_cmds{
      bp(0x00, 1), bp(0x28, 1u << 6), bp(0x41, 0),
      xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0xa03c1eff),
      bp(0xe2, 100u | (255u << 12)), bp(0xe3, 30u | (100u << 12)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19) | (3u<<22))};
  for (unsigned mode = 0; mode < 8; ++mode) {
    compare_cmds.push_back(bp(0xc0, (10u<<12) | (2u<<8) | (12u<<4) | 15u |
        (3u<<16) | ((mode&1u)<<18) | (1u<<19) | ((mode>>1)<<20) | (2u<<22)));
    const float left = -1.f + mode * 0.25f;
    compare_cmds.push_back(quad(left, left + 0.25f, 0, 1, false));
  }
  g_stat_frames = 19;
  renderer->Render(compare_cmds); renderer->Present();
  const std::string compare_path = prefix + "_19.bmp";
  image = SDL_LoadBMP(compare_path.c_str());
  if (!image) { std::fprintf(stderr, "compare capture: %s\n", SDL_GetError()); return 1; }
  const std::array<std::array<uint8_t, 3>, 8> expected_compare{{
      {255,255,255}, {0,0,0}, {0,0,0}, {0,0,0},
      {0,0,0}, {0,0,0}, {255,0,0}, {0,0,255}}};
  for (unsigned mode = 0; mode < 8; ++mode) {
    const auto actual = sample(40 + mode * 80, 240);
    for (unsigned c = 0; c < 3; ++c) {
      if (std::abs(int(actual[c]) - int(expected_compare[mode][c])) > 10) {
        std::fprintf(stderr, "TEV compare %u mismatch: %u,%u,%u\n", mode,
                     actual[0], actual[1], actual[2]);
        ok = false;
        break;
      }
    }
  }
  SDL_FreeSurface(image); std::remove(compare_path.c_str());

  // Alpha compare modes 0..5 compare the color inputs, while 6..7 compare
  // alpha inputs. Alpha test makes the result visible over a red background.
  std::vector<GXCommand> alpha_compare_cmds{
      bp(0x00, 1), bp(0x28, 0), bp(0x41, 0),
      bp(0xf3, (7u<<16) | (7u<<19)),
      xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0xff0000ff),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      quad(-1,1,0,1,false),
      xf(0x100c, 0xa03c1eff), bp(0xe2, 100u | (200u<<12)),
      bp(0xe3, 30u | (100u<<12)), bp(0xf6, 4),
      bp(0xf3, 128u | (4u<<16) | (7u<<19)),
      bp(0xc0, (10u<<12) | (2u<<8) | (15u<<4) | 12u | (1u<<19) | (2u<<22))};
  for (unsigned mode = 0; mode < 8; ++mode) {
    alpha_compare_cmds.push_back(bp(0xc1, (5u<<13) | (1u<<10) | (6u<<7) |
        (7u<<4) | (3u<<16) | ((mode&1u)<<18) | (1u<<19) |
        ((mode>>1)<<20) | (3u<<22)));
    const float left = -1.f + mode * 0.25f;
    alpha_compare_cmds.push_back(quad(left, left + 0.25f, 0, 1, false));
  }
  g_stat_frames = 20;
  renderer->Render(alpha_compare_cmds); renderer->Present();
  const std::string alpha_compare_path = prefix + "_20.bmp";
  image = SDL_LoadBMP(alpha_compare_path.c_str());
  if (!image) { std::fprintf(stderr, "alpha compare capture: %s\n", SDL_GetError()); return 1; }
  for (unsigned mode = 0; mode < 8; ++mode) {
    const auto actual = sample(40 + mode * 80, 240);
    const bool white = mode == 0 || mode == 6;
    if (!(actual[0] > 245 && (white ? actual[1] > 245 && actual[2] > 245 :
                                    actual[1] < 10 && actual[2] < 10))) {
      std::fprintf(stderr, "TEV alpha compare %u mismatch: %u,%u,%u\n", mode,
                   actual[0], actual[1], actual[2]);
      ok = false;
    }
  }
  SDL_FreeSurface(image); std::remove(alpha_compare_path.c_str());

  // Two-vertex GX_LINES, GX_LINESTRIP and the alternate quad opcode must
  // survive primitive expansion and use separate Vulkan pipeline topology.
  auto line = [](uint8_t type, std::initializer_list<std::array<float, 2>> points) {
    GXCommand cmd{}; cmd.type = GXCommandType::DrawPrimitive; cmd.prim_type = type;
    for (auto p : points) {
      VertexData v{}; v.pos[0] = p[0]; v.pos[1] = p[1];
      v.has_pos = true; v.pre_xf = true; cmd.vertices.push_back(v);
    }
    return cmd;
  };
  auto quad2 = rectangle(-0.1f, 0.1f, -0.1f, 0.1f, 0, 1, false);
  quad2.prim_type = 0x88;
  g_stat_frames = 21;
  renderer->Render({bp(0x00, 1), bp(0x28, 0), bp(0x41, 0),
      bp(0xf3, (7u<<16) | (7u<<19)), xf(0x100e, 0), xf(0x1010, 0),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x100c, 0x000000ff), quad(-1,1,0,1,false),
      xf(0x100c, 0xff0000ff), line(0xa8, {{-0.8f,0.5f},{-0.2f,0.5f}}),
      xf(0x100c, 0x00ff00ff), line(0xb0, {{0.2f,-0.5f},{0.8f,-0.5f},{0.8f,-0.2f}}),
      // Same material and TEV state: this quad must not batch into the line draw.
      rectangle(0.2f, 0.8f, 0.1f, 0.3f, 0, 1, false),
      xf(0x100c, 0x0000ffff), quad2});
  renderer->Present();
  const std::string lines_path = prefix + "_21.bmp";
  image = SDL_LoadBMP(lines_path.c_str());
  if (!image) { std::fprintf(stderr, "line capture: %s\n", SDL_GetError()); return 1; }
  auto finds_color = [&](int x, int y, int channel) {
    for (int yy = y - 3; yy <= y + 3; ++yy)
      for (int xx = x - 3; xx <= x + 3; ++xx) {
        const auto px = sample(xx, yy);
        if (px[channel] > 200 && px[(channel+1)%3] < 40 && px[(channel+2)%3] < 40)
          return true;
      }
    return false;
  };
  const bool line_red = finds_color(160, 120, 0) || finds_color(160, 360, 0);
  const bool line_green = finds_color(480, 120, 1) || finds_color(480, 360, 1);
  const bool strip_second = finds_color(576, 156, 1) || finds_color(576, 324, 1);
  const bool separate_quad = finds_color(480, 192, 1) || finds_color(480, 288, 1);
  const bool alternate_quad = finds_color(320, 240, 2);
  if (!line_red || !line_green || !strip_second || !separate_quad || !alternate_quad) {
    std::fprintf(stderr, "GX line/strip/quad/quad2 mismatch: %d,%d,%d,%d,%d\n", line_red,
                 line_green, strip_second, separate_quad, alternate_quad);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(lines_path.c_str());

  // Equal color inputs cover the true branch of each equality mode as well
  // as the false branch of each greater-than mode.
  std::vector<GXCommand> equal_cmds{
      bp(0x00, 1), bp(0x28, 0), bp(0x41, 0),
      xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0x64641eff),
      bp(0xe2, 100u | (255u<<12)), bp(0xe3, 30u | (100u<<12)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19))};
  for (unsigned mode = 0; mode < 8; ++mode) {
    equal_cmds.push_back(bp(0xc0, (10u<<12) | (2u<<8) | (12u<<4) | 15u |
        (3u<<16) | ((mode&1u)<<18) | (1u<<19) | ((mode>>1)<<20)));
    const float left = -1.f + mode * 0.25f;
    equal_cmds.push_back(quad(left, left + 0.25f, 0, 1, false));
  }
  g_stat_frames = 22;
  renderer->Render(equal_cmds); renderer->Present();
  const std::string equal_path = prefix + "_22.bmp";
  image = SDL_LoadBMP(equal_path.c_str());
  if (!image) { std::fprintf(stderr, "TEV equality capture: %s\n", SDL_GetError()); return 1; }
  for (unsigned mode = 0; mode < 8; ++mode) {
    const auto actual = sample(40 + mode * 80, 240);
    const bool white = mode & 1;
    if (white ? (actual[0] < 245 || actual[1] < 245 || actual[2] < 245) :
                (actual[0] > 10 || actual[1] > 10 || actual[2] > 10)) {
      std::fprintf(stderr, "TEV equality %u mismatch: %u,%u,%u\n", mode,
                   actual[0], actual[1], actual[2]);
      ok = false;
    }
  }
  SDL_FreeSurface(image); std::remove(equal_path.c_str());

  // RGB and alpha channels have independent lighting enables and masks.
  // Light 0 has white alpha; light 1 has zero alpha. An alpha test exposes
  // which light was used over a red background.
  g_stat_frames = 23;
  renderer->Render({bp(0x00, 1), bp(0x28, 0), bp(0x41, 0),
      bp(0xf3, (7u<<16) | (7u<<19)),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0xff0000ff),
      quad(-1,1,0,1,false),
      xf(0x100c, 0xffffffff), xf(0x100a, 0x00000000),
      xf(0x0603, 0xffffffff), xf(0x0613, 0xffffff00),
      bp(0xf3, 128u | (4u<<16) | (7u<<19)),
      xf(0x100e, 0), xf(0x1010, 6), quad(-1,-0.5f,0,1,false),
      xf(0x100e, 6), xf(0x1010, 10), quad(-0.5f,0,0,1,false),
      xf(0x100e, 6), xf(0x1010, 0), quad(0,0.5f,0,1,false),
      xf(0x100e, 0), xf(0x1010, 10), quad(0.5f,1,0,1,false)});
  renderer->Present();
  const std::string alpha_lighting_path = prefix + "_23.bmp";
  image = SDL_LoadBMP(alpha_lighting_path.c_str());
  if (!image) { std::fprintf(stderr, "alpha lighting capture: %s\n", SDL_GetError()); return 1; }
  for (unsigned i = 0; i < 4; ++i) {
    const auto actual = sample(80 + i * 160, 240);
    const bool white = i == 0 || i == 2;
    if (!(actual[0] > 245 && (white ? actual[1] > 245 && actual[2] > 245 :
                                    actual[1] < 10 && actual[2] < 10))) {
      std::fprintf(stderr, "independent alpha lighting %u mismatch: %u,%u,%u\n",
                   i, actual[0], actual[1], actual[2]);
      ok = false;
    }
  }
  SDL_FreeSurface(image); std::remove(alpha_lighting_path.c_str());

  // Equality must pass for every alpha compare mode, including modes that
  // use the color inputs instead of the alpha inputs.
  std::vector<GXCommand> alpha_equal_cmds{
      bp(0x00, 1), bp(0x28, 0), bp(0x41, 0), bp(0xf3, (7u<<16) | (7u<<19)),
      xf(0x100e, 0), xf(0x1010, 0), xf(0x100c, 0xff0000ff),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 10u | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      quad(-1,1,0,1,false),
      xf(0x100c, 0x64641ec8), bp(0xe2, 100u | (200u<<12)),
      bp(0xe3, 30u | (100u<<12)), bp(0xf6, 4),
      bp(0xf3, 128u | (4u<<16) | (7u<<19)),
      bp(0xc0, (10u<<12) | (2u<<8) | (15u<<4) | 12u | (1u<<19))};
  for (unsigned mode = 0; mode < 8; ++mode) {
    alpha_equal_cmds.push_back(bp(0xc1, (5u<<13) | (1u<<10) | (6u<<7) |
        (7u<<4) | (3u<<16) | ((mode&1u)<<18) | (1u<<19) | ((mode>>1)<<20)));
    const float left = -1.f + mode * 0.25f;
    alpha_equal_cmds.push_back(quad(left, left + 0.25f, 0, 1, false));
  }
  g_stat_frames = 24;
  renderer->Render(alpha_equal_cmds); renderer->Present();
  const std::string alpha_equal_path = prefix + "_24.bmp";
  image = SDL_LoadBMP(alpha_equal_path.c_str());
  if (!image) { std::fprintf(stderr, "alpha equality capture: %s\n", SDL_GetError()); return 1; }
  for (unsigned mode = 0; mode < 8; ++mode) {
    const auto actual = sample(40 + mode * 80, 240);
    const bool white = mode & 1;
    if (!(actual[0] > 245 && (white ? actual[1] > 245 && actual[2] > 245 :
                                    actual[1] < 10 && actual[2] < 10))) {
      std::fprintf(stderr, "TEV alpha equality %u mismatch: %u,%u,%u\n", mode,
                   actual[0], actual[1], actual[2]);
      ok = false;
    }
  }
  SDL_FreeSurface(image); std::remove(alpha_equal_path.c_str());

  // GX's HALF color input is byte 128, not an implementation-dependent
  // rounding of 127.5. Compare it with 128 and 127 in two adjacent draws.
  g_stat_frames = 25;
  renderer->Render({bp(0x00, 1), bp(0x28, 0), bp(0x41, 0),
      bp(0xf3, (7u<<16) | (7u<<19)), xf(0x100e, 0), xf(0x1010, 0),
      xf(0x100c, 0xffffffff), bp(0xe3, 0),
      bp(0xc0, (13u<<12) | (2u<<8) | (12u<<4) | 15u |
                (3u<<16) | (1u<<18) | (1u<<19)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      bp(0xe2, 128u), quad(-1,0,0,1,false),
      bp(0xe2, 127u), quad(0,1,0,1,false)});
  renderer->Present();
  const std::string half_path = prefix + "_25.bmp";
  image = SDL_LoadBMP(half_path.c_str());
  if (!image) { std::fprintf(stderr, "TEV half capture: %s\n", SDL_GetError()); return 1; }
  const auto half_equal = sample(160, 240), half_different = sample(480, 240);
  if (!(half_equal[0] > 245 && half_equal[1] > 245 && half_equal[2] > 245 &&
        half_different[0] < 10 && half_different[1] < 10 && half_different[2] < 10)) {
    std::fprintf(stderr, "TEV half compare mismatch: equal=%u,%u,%u different=%u,%u,%u\n",
                 half_equal[0], half_equal[1], half_equal[2],
                 half_different[0], half_different[1], half_different[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(half_path.c_str());

  // An unclamped negative half-bias is -128 in GX's signed register. Its low
  // byte must match 128, not 129, when a later stage compares it.
  g_stat_frames = 26;
  renderer->Render({bp(0x00, 1u | (1u<<10)), bp(0x28, 0), bp(0x41, 0),
      bp(0xf3, (7u<<16) | (7u<<19)), xf(0x100e, 0), xf(0x1010, 0),
      xf(0x100c, 0xffffffff), bp(0xe3, 0),
      bp(0xc0, (15u<<12) | (15u<<8) | (15u<<4) | 15u | (2u<<16)),
      bp(0xc1, (7u<<13) | (7u<<10) | (7u<<7) | (5u<<4) | (1u<<19)),
      bp(0xc2, (0u<<12) | (2u<<8) | (12u<<4) | 15u |
                (3u<<16) | (1u<<18) | (1u<<19)),
      bp(0xc3, (7u<<13) | (7u<<10) | (7u<<7) | (0u<<4) | (1u<<19)),
      bp(0xe2, 128u), quad(-1,0,0,1,false),
      bp(0xe2, 129u), quad(0,1,0,1,false)});
  renderer->Present();
  const std::string negative_half_path = prefix + "_26.bmp";
  image = SDL_LoadBMP(negative_half_path.c_str());
  if (!image) { std::fprintf(stderr, "negative half capture: %s\n", SDL_GetError()); return 1; }
  const auto negative_equal = sample(160, 240), negative_different = sample(480, 240);
  if (!(negative_equal[0] > 245 && negative_equal[1] > 245 && negative_equal[2] > 245 &&
        negative_different[0] < 10 && negative_different[1] < 10 && negative_different[2] < 10)) {
    std::fprintf(stderr, "TEV negative half compare mismatch: equal=%u,%u,%u different=%u,%u,%u\n",
                 negative_equal[0], negative_equal[1], negative_equal[2],
                 negative_different[0], negative_different[1], negative_different[2]);
    ok = false;
  }
  SDL_FreeSurface(image); std::remove(negative_half_path.c_str());

  std::remove((prefix+"_1.bmp").c_str());
  std::remove((prefix+"_2.bmp").c_str());
  std::remove((prefix+"_4.bmp").c_str());
  std::remove((prefix+"_16.bmp").c_str());
  std::remove((prefix+"_17.bmp").c_str());
  // ~RendererVulkan() tears down all Vulkan resources cleanly before exit.
  return ok ? 0 : 1;
}
