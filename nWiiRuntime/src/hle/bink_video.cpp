#include "runtime/bink_video.h"
#include "runtime/cpu_context.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace nwii::runtime {
namespace {
constexpr unsigned kWidth = 640, kHeight = 456, kChromaWidth = 320, kChromaHeight = 232;

struct Plane { uint8_t *dst; unsigned pitch, width, height; };
struct Color { uint8_t y, cb, cr; };

// Full-range BT.601 YCbCr bars, followed by grayscale and black/white patches.
// The guest's existing movie TEV shader converts these planes to RGB.
Color test_card(unsigned x, unsigned y) {
  static constexpr Color bars[] = {
      {191,128,128}, {169,32,144}, {133,160,32}, {112,64,48},
      {79,192,208}, {57,96,224}, {22,224,112}, {0,128,128}};
  if (y < 304) return bars[std::min(x / 80, 7u)];
  if (y < 380) {
    const uint8_t level = static_cast<uint8_t>((x / 80) * 255 / 7);
    return {level, 128, 128};
  }
  return x < 213 ? Color{16,128,128} :
         x < 426 ? Color{235,128,128} : Color{0,128,128};
}

struct Fixture {
  std::array<uint8_t, kWidth * kHeight> y{};
  std::array<uint8_t, kChromaWidth * kChromaHeight> cb{}, cr{};
  Fixture() {
    for (unsigned row = 0; row < kHeight; ++row)
      for (unsigned col = 0; col < kWidth; ++col)
        y[row * kWidth + col] = test_card(col, row).y;
    for (unsigned row = 0; row < kChromaHeight; ++row)
      for (unsigned col = 0; col < kChromaWidth; ++col) {
        const Color c = test_card(col * 2, std::min(row * 2, kHeight - 1));
        cb[row * kChromaWidth + col] = c.cb;
        cr[row * kChromaWidth + col] = c.cr;
      }
  }
};
} // namespace

bool decode_rayman_bink_frame(CPUContext &ctx) {
  if (ctx.lr != 0x8000e4a0) return false;
  auto &mem = ctx.mmu;
  const uint32_t handle = ctx.gpr[24], buffers = ctx.gpr[3];
  if (!handle || !buffers || !mem.range_is_ram(handle, 0xd4) ||
      !mem.range_is_ram(buffers, 0x78)) return false;
  const uint32_t number = mem.read32(handle + 0x0c);
  const uint32_t slot = mem.read32(buffers + 0x14);
  const uint32_t width = mem.read32(handle), height = mem.read32(handle + 4);
  const uint32_t begin = ctx.gpr[6], end = ctx.gpr[8];
  // Restrict the hook to the known full-colour Rayman movie call.
  if (ctx.gpr[4] || ctx.gpr[10] != 0x0c000400 || mem.read32(handle + 0x24) ||
      mem.read32(handle + 0xd0) != buffers || slot > 1 || !number ||
      width != kWidth || height != kHeight || mem.read32(buffers + 4) != width ||
      mem.read32(buffers + 8) != height || mem.read32(buffers + 12) != kChromaWidth ||
      mem.read32(buffers + 16) != kChromaHeight || end < begin || end - begin < 4 ||
      end - begin > (1u << 20) || (end - begin) % 4 ||
      !mem.range_is_ram(begin, end - begin)) return false;

  std::array<Plane, 3> planes{};
  const uint32_t reference = buffers + slot * 0x30;
  const uint32_t alternate = buffers + (slot ^ 1u) * 0x30;
  const uint32_t base = mem.read32(alternate + 0x1c) ? alternate : reference;
  constexpr unsigned offsets[] = {0x1c, 0x34, 0x28}; // guest: Y, Cr, Cb
  for (unsigned i = 0; i < planes.size(); ++i) {
    const uint32_t address = mem.read32(base + offsets[i]);
    const unsigned pitch = mem.read32(base + offsets[i] + 4);
    const unsigned w = i ? kChromaWidth : kWidth, h = i ? kChromaHeight : kHeight;
    if (!address || pitch != mem.read32(reference + offsets[i] + 4) ||
        pitch < w || pitch > 4096 || !mem.range_is_ram(address, (h - 1) * pitch + w))
      return false;
    planes[i] = {mem.get_ptr(address), pitch, w, h};
  }

  // Bink's public handle carries total frames and the rate numerator/divisor.
  // Shorten the guest's own playback timeline, without touching source files.
  if (number == 1) {
    const uint32_t rate = mem.read32(handle + 0x14), divisor = mem.read32(handle + 0x18);
    if (rate && divisor) {
      const uint64_t seconds_frames = (uint64_t(rate) + divisor - 1) / divisor;
      if (seconds_frames && seconds_frames <= UINT32_MAX)
        mem.write32(handle + 8, std::min(mem.read32(handle + 8), uint32_t(seconds_frames)));
    }
    std::fprintf(stderr, "[Bink] test card: %u frames at %u/%u fps\n",
                 mem.read32(handle + 8), rate, divisor);
  }
  static const Fixture fixture;
  const uint8_t *src[] = {fixture.y.data(), fixture.cb.data(), fixture.cr.data()};
  for (unsigned i = 0; i < planes.size(); ++i)
    for (unsigned row = 0; row < planes[i].height; ++row)
      std::memcpy(planes[i].dst + row * planes[i].pitch,
                  src[i] + row * planes[i].width, planes[i].width);
  ctx.gpr[3] = 100;
  return true;
}
} // namespace nwii::runtime
