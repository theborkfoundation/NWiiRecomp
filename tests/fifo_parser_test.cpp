#include "runtime/gx/fifo_parser.h"
#include "runtime/cpu_context.h"
#include "runtime/diagnostics.h"

namespace nwii::runtime {
CPUContext *g_ctx_ptr = nullptr;
MMU *g_mmu = nullptr;
} // namespace nwii::runtime

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using nwii::runtime::gx::FifoParser;
using nwii::runtime::gx::GXCommand;
using nwii::runtime::gx::GXCommandType;
using nwii::runtime::gx::g_state;

namespace {

void require(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "fifo_parser_test FAIL: %s\n", msg);
        std::exit(1);
    }
}

void push_cp(std::vector<uint8_t> &buf, uint8_t reg, uint32_t val) {
    buf.push_back(0x08);
    buf.push_back(reg);
    buf.push_back(uint8_t((val >> 24) & 0xFF));
    buf.push_back(uint8_t((val >> 16) & 0xFF));
    buf.push_back(uint8_t((val >> 8) & 0xFF));
    buf.push_back(uint8_t(val & 0xFF));
}

void push_bp(std::vector<uint8_t> &buf, uint8_t reg, uint32_t val) {
    buf.push_back(0x61);
    buf.push_back(reg);
    buf.push_back(uint8_t((val >> 16) & 0xFF));
    buf.push_back(uint8_t((val >> 8) & 0xFF));
    buf.push_back(uint8_t(val & 0xFF));
}

void test_invl_vc_one_byte() {
    // GX_CMD_INVL_VC (0x48) is 1 byte with no payload; the following CP 0xA0
    // write (0x08 0xA0 0x006FC4E0) must remain intact and set arrayBase[0].
    std::vector<uint8_t> fifo;
    fifo.push_back(0x48);
    push_cp(fifo, 0xA0, 0x006FC4E0u);
    fifo.resize(fifo.size() + 64, 0x00);

    std::vector<GXCommand> cmds;
    FifoParser::Parse(fifo, cmds);

    require(fifo.empty(), "expected INVL_VC + CP 0xA0 buffer to drain cleanly");
    require(nwii::runtime::diag::error_total() == 0,
            "unexpected diagnostic errors after 0x48 INVL_VC");
    require(g_state.arrayBase[0] == 0x006FC4E0u,
            "0x48 INVL_VC swallowed part of CP 0xA0 arrayBase write");
}

void test_streaming_draw_and_no_false_stride_repair() {
    // Configure CP VCD for 6-byte vertices: pos Index16, clr0 Index16, tex0 Index16.
    std::vector<uint8_t> fifo;
    push_cp(fifo, 0x50, 0x00006600u);
    push_cp(fifo, 0x60, 0x00000003u);

    // Emit a 300-vertex 0x90 draw (3 + 300 * 6 = 1803 bytes), plus vertex payload
    // containing 0x00, 0x47, 0x48 patterns that used to trick ScoreContinuation.
    const uint16_t count = 300;
    std::vector<uint8_t> draw;
    draw.push_back(0x90);
    draw.push_back(uint8_t(count >> 8));
    draw.push_back(uint8_t(count & 0xFF));
    for (uint16_t i = 0; i < count; ++i) {
        uint16_t idx = uint16_t(0x0047 + (i % 4));
        for (int a = 0; a < 3; ++a) {
            draw.push_back(uint8_t(idx >> 8));
            draw.push_back(uint8_t(idx & 0xFF));
        }
    }

    // Feed only the first 500 bytes of the draw (< count * 3 = 900 bytes).
    fifo.insert(fifo.end(), draw.begin(), draw.begin() + 500);
    std::vector<GXCommand> cmds;
    FifoParser::Parse(fifo, cmds);

    require(fifo.size() == 500, "partial streaming draw should stay buffered cleanly");
    require(nwii::runtime::diag::error_total() == 0,
            "partial streaming draw triggered bad_continuation");

    // Append the remaining draw payload and trailing padding.
    fifo.insert(fifo.end(), draw.begin() + 500, draw.end());
    fifo.resize(fifo.size() + 64, 0x00);
    cmds.clear();
    FifoParser::Parse(fifo, cmds);

    require(fifo.empty(), "completed draw buffer should drain completely");
    require(cmds.size() == 1 && cmds[0].type == GXCommandType::DrawPrimitive,
            "completed draw was not emitted");
    require(cmds[0].raw && cmds[0].raw->count == count &&
                cmds[0].raw->bytes.size() == size_t(count) * 6,
            "completed draw payload size mismatch");
    require(nwii::runtime::diag::error_total() == 0,
            "unexpected diagnostic errors after completed streaming draw");
}

void test_bad_continuation_aborts() {
    pid_t pid = fork();
    require(pid >= 0, "fork failed");
    if (pid == 0) {
        std::freopen("/dev/null", "w", stderr);
        std::vector<uint8_t> fifo;
        push_bp(fifo, 0x00, 0x000001u);
        fifo.push_back(0x7F); // invalid opcode after sized BP write
        fifo.resize(fifo.size() + 64, 0x00);
        std::vector<GXCommand> cmds;
        FifoParser::Parse(fifo, cmds);
        _exit(0);
    }

    int status = 0;
    require(waitpid(pid, &status, 0) == pid, "waitpid failed");
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
            "expected fifo.bad_continuation to abort with SIGABRT");
}

} // namespace

int main() {
    test_invl_vc_one_byte();
    test_streaming_draw_and_no_false_stride_repair();
    test_bad_continuation_aborts();
    std::printf("fifo_parser_test OK\n");
    return 0;
}
