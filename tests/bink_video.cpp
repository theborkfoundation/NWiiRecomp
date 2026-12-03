// Exercise the movie fixture with synthetic guest memory; no game data or
// external decoder is required.
#include "runtime/bink_video.h"
#include "runtime/cpu_context.h"
#include <cstdlib>

namespace nwii::runtime {
CPUContext *g_ctx_ptr = nullptr;
MMU *g_mmu = nullptr;
uint32_t g_debug_pc = 0;
}
extern "C" void run_game(nwii::runtime::CPUContext &) { std::abort(); }
static void require(bool ok) { if (!ok) std::abort(); }

int main() {
  using namespace nwii::runtime;
  CPUContext ctx;
  auto &mem = ctx.mmu;
  constexpr uint32_t handle = 0x80004000, buffers = 0x80005000, packet = 0x80010000;
  ctx.lr = 0x8000e4a0;
  ctx.gpr[24] = handle; ctx.gpr[3] = buffers; ctx.gpr[6] = packet;
  ctx.gpr[8] = packet + 4; ctx.gpr[10] = 0x0c000400;
  mem.write32(handle, 640); mem.write32(handle + 4, 456);
  mem.write32(handle + 8, 450); mem.write32(handle + 12, 1);
  mem.write32(handle + 0x14, 2997); mem.write32(handle + 0x18, 100);
  mem.write32(handle + 0xd0, buffers);
  mem.write32(buffers + 4, 640); mem.write32(buffers + 8, 456);
  mem.write32(buffers + 12, 320); mem.write32(buffers + 16, 232);
  constexpr unsigned offsets[] = {0x1c, 0x28, 0x34}; // Y, Cr, Cb
  for (unsigned slot = 0; slot < 2; ++slot)
    for (unsigned plane = 0; plane < 3; ++plane) {
      const uint32_t field = buffers + slot * 0x30 + offsets[plane];
      mem.write32(field, 0x80100000 + slot * 0x200000 + plane * 0x80000);
      mem.write32(field + 4, plane ? 320 : 640);
    }
  require(decode_rayman_bink_frame(ctx));
  require(ctx.gpr[3] == 100 && mem.read32(handle + 8) == 30);
  const auto *y = mem.get_ptr(0x80300000);
  const auto *cr = mem.get_ptr(0x80380000);
  const auto *cb = mem.get_ptr(0x80400000);
  require(y[40] == 191 && y[120] == 169 && y[520] == 22);
  require(cb[60] == 32 && cr[60] == 144);
  require(y[320 * 640 + 40] == 0 && y[320 * 640 + 600] == 255);
  require(y[400 * 640 + 300] == 235);
  require(mem.get_ptr(0x80100000)[40] == 0); // reference slot untouched

  // Later frames and a single-buffer destination also receive the card.
  ctx.gpr[3] = buffers; mem.write32(handle + 12, 2);
  mem.write32(buffers + 0x30 + offsets[0], 0);
  require(decode_rayman_bink_frame(ctx));
  require(mem.get_ptr(0x80100000)[40] == 191);
  ctx.gpr[3] = buffers; ctx.lr = 0;
  require(!decode_rayman_bink_frame(ctx) && ctx.gpr[3] == buffers);
  ctx.lr = 0x8000e4a0; ctx.gpr[8] = packet - 4;
  require(!decode_rayman_bink_frame(ctx) && ctx.gpr[3] == buffers);
}
