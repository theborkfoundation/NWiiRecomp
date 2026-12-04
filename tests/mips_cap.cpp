// NWII_MIPS_CAP regression: the limiter must bound guest instruction
// throughput to the requested rate, stay free when disabled, and not bank idle
// time into an unbounded future burst.
#include "runtime/cpu_context.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace nwii::runtime {
CPUContext *g_ctx_ptr = nullptr;
MMU *g_mmu = nullptr;
uint32_t g_debug_pc = 0;
} // namespace nwii::runtime

// ios.cpp references the generated entry point; this test never runs it.
extern "C" void run_game(nwii::runtime::CPUContext &) { std::abort(); }

namespace {

using Clock = std::chrono::steady_clock;

void require(bool value) {
  if (!value)
    std::abort();
}

// Retire instructions in the same 2048-instruction quanta the poll path uses,
// calling the limiter between quanta. Returns wall time including sleeps.
double run_instr(nwii::runtime::CPUContext &ctx, uint64_t instructions) {
  const auto t0 = Clock::now();
  while (instructions) {
    const uint64_t step = instructions < 2048 ? instructions : 2048;
    ctx.inst_count += step;
    ctx.mips_throttle();
    instructions -= step;
  }
  return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

} // namespace

int main() {
  using namespace nwii::runtime;

  // Disabled by default and cheap: a limiter off must not add measurable cost.
  {
    CPUContext ctx;
    require(ctx.mips_cap == 0.0);
    require(ctx.mips_ticks_per_inst == 0);
    const double ms = run_instr(ctx, 200000);
    require(ms < 100.0);
  }

  // 400k instructions at 20 MIPS is 20 ms of guest work. Unthrottled this is
  // well under a millisecond, so the lower bound is what proves the cap acts.
  {
    CPUContext ctx;
    ctx.set_mips_cap(20.0);
    require(ctx.mips_ticks_per_inst != 0);
    const double ms = run_instr(ctx, 400000);
    std::printf("[mips_cap] 400k instr at 20 MIPS: %.2f ms (budget 20 ms)\n",
                ms);
    require(ms >= 10.0);
    require(ms <= 500.0); // generous for a loaded CI host
  }

  // Idle time is not a banked allowance: 40 ms of no guest progress must not
  // let the next 20 ms of work run for free.
  {
    CPUContext ctx;
    ctx.set_mips_cap(20.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const double ms = run_instr(ctx, 400000);
    std::printf("[mips_cap] 400k instr after 40 ms idle: %.2f ms\n", ms);
    require(ms >= 10.0);
    require(ms <= 500.0);
  }

  // A cap below 1 MIPS or above the accepted ceiling is clamped/disabled
  // rather than overflowing the 32.32 tick multiplier.
  {
    CPUContext ctx;
    ctx.set_mips_cap(0.5);
    require(ctx.mips_cap == 0.0);
    require(ctx.mips_ticks_per_inst == 0);
    ctx.set_mips_cap(1.0e9);
    require(ctx.mips_cap == 100000.0);
    require(ctx.mips_ticks_per_inst != 0);
  }

  // Environment parsing: a valid value arms the limiter, junk leaves it off.
  setenv("NWII_MIPS_CAP", "37.5", 1);
  {
    CPUContext ctx;
    ctx.init_mips_cap();
    require(ctx.mips_cap == 37.5);
  }
  setenv("NWII_MIPS_CAP", "banana", 1);
  {
    CPUContext ctx;
    ctx.init_mips_cap();
    require(ctx.mips_ticks_per_inst == 0);
  }
  unsetenv("NWII_MIPS_CAP");

  // The runtime arms it from init_timebase(), before the CPU thread starts.
  setenv("NWII_MIPS_CAP", "12", 1);
  {
    CPUContext ctx;
    ctx.init_timebase();
    require(ctx.mips_cap == 12.0);
    require(ctx.mips_ticks_per_inst != 0);
  }
  unsetenv("NWII_MIPS_CAP");

  return 0;
}
