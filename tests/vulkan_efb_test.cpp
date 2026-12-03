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

  std::remove((prefix+"_1.bmp").c_str());
  std::remove((prefix+"_2.bmp").c_str());
  std::remove((prefix+"_4.bmp").c_str());
  std::remove((prefix+"_16.bmp").c_str());
  std::remove((prefix+"_17.bmp").c_str());
  // ~RendererVulkan() tears down all Vulkan resources cleanly before exit.
  return ok ? 0 : 1;
}
