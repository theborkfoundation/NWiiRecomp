#pragma once

namespace nwii::runtime {
struct CPUContext;
// Replace SOJE41's video-only Bink frames with a one-second test card.
// Returns false for unrecognised calls, which run the original guest body.
// Configured per game through [optional_hooks] in the recompiler TOML, so a
// regenerated export keeps wiring it up without hand-editing generated code.
bool decode_rayman_bink_frame(CPUContext &ctx);
}
