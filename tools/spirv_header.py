#!/usr/bin/env python3
"""Regenerate nWiiRuntime/include/runtime/gx/vulkan_shaders.h from .spv files.

    glslangValidator -V --target-env vulkan1.0 \
        nWiiRuntime/shaders/vulkan/triangle.vert -o nWiiRuntime/shaders/vulkan/triangle.vert.spv
    glslangValidator -V --target-env vulkan1.0 \
        nWiiRuntime/shaders/vulkan/triangle.frag -o nWiiRuntime/shaders/vulkan/triangle.frag.spv
    tools/spirv_header.py

The SPIR-V is embedded rather than loaded at run time so the target needs no
shader compiler and the export stays self-contained. Record the glslang version
in the header when it changes; SPIR-V from different versions is not
byte-identical.
"""
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SHADERS = ROOT / "nWiiRuntime" / "shaders" / "vulkan"
OUT = ROOT / "nWiiRuntime" / "include" / "runtime" / "gx" / "vulkan_shaders.h"


def words(path: Path):
    data = path.read_bytes()
    if len(data) % 4:
        raise SystemExit(f"{path}: not a multiple of 4 bytes")
    return list(struct.unpack("<%dI" % (len(data) // 4), data))


def array(name: str, ws) -> str:
    lines = [
        "    " + ", ".join("0x%08xu" % w for w in ws[i:i + 8]) + ","
        for i in range(0, len(ws), 8)
    ]
    return "inline constexpr uint32_t %s[] = {\n%s\n};\n" % (name, "\n".join(lines))


def main() -> None:
    vert = words(SHADERS / "triangle.vert.spv")
    frag = words(SHADERS / "triangle.frag.spv")
    header = '''#pragma once
#include <cstdint>

// Generated from nWiiRuntime/shaders/vulkan/*.{vert,frag} with
// glslangValidator 11:16.4.0 (-V --target-env vulkan1.0); regenerate with
// tools/spirv_header.py rather than editing by hand.
namespace nwii::runtime::gx::vk_shaders {

%s
%s
} // namespace nwii::runtime::gx::vk_shaders
''' % (array("kTriangleVert", vert), array("kTriangleFrag", frag))
    OUT.write_text(header)
    print(f"wrote {OUT.relative_to(ROOT)} ({len(vert)} + {len(frag)} words)")


if __name__ == "__main__":
    main()
