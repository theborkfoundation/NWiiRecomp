#!/usr/bin/env python3
"""Compile and inspect the TEV shader's Vulkan 1.0 std140 interface."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

compiler, validator, disassembler, shader, vertex_shader = sys.argv[1:]
with tempfile.TemporaryDirectory(prefix="nwii-tev-test-") as tmp:
    spv = Path(tmp) / "shader.spv"
    subprocess.run([compiler, "-V", "--target-env", "vulkan1.0", "-Os",
                    shader, "-o", str(spv)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([validator, "--target-env", "vulkan1.0", str(spv)], check=True)
    source = subprocess.check_output([disassembler, str(spv)], text=True)
    subprocess.run([compiler, "-V", "--target-env", "vulkan1.0", "-Os",
                    vertex_shader, "-o", str(spv)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([validator, "--target-env", "vulkan1.0", str(spv)], check=True)
    vertex_source = subprocess.check_output([disassembler, str(spv)], text=True)
    for src, defs in [
        (vertex_shader, ["-DFAST_UNLIT=1"]),
        (shader, ["-DNO_ALPHA_TEST=1"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFIXED_STAGES=1"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFIXED_STAGES=2"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFAST_PATH=1"]),
        (shader, ["-DFAST_PATH=1"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFAST_PATH=2"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFAST_PATH=3", "-DS1_MAP=0", "-DS1_TC=0"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFAST_PATH=3", "-DS1_MAP=1", "-DS1_TC=1"]),
        (shader, ["-DFAST_PATH=3", "-DS1_MAP=1", "-DS1_TC=1"]),
        (shader, ["-DNO_ALPHA_TEST=1", "-DFAST_PATH=4"]),
    ]:
        vspv = Path(tmp) / "variant.spv"
        subprocess.run([compiler, "-V", "--target-env", "vulkan1.0", "-Os",
                        *defs, src, "-o", str(vspv)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([validator, "--target-env", "vulkan1.0", str(vspv)], check=True)

# Corresponds to the fields and static_asserts in vulkan_tev.h, including the
# per-stage arrays, alpha test and per-stage chroma flags.
expected = [0, 16, 80, 144, 400, 656, 912, 1168, 1424, 1680, 1936,
            2192, 2448, 2464, 2480, 2736, 2768, 2800, 2816, 2944,
            3072, 3200, 3328, 3456]
actual = {int(index): int(offset) for index, offset in re.findall(
    r"OpMemberDecorate\s+%TevU\s+(\d+)\s+Offset\s+(\d+)", source)}
for index, offset in enumerate(expected):
    if actual.get(index) != offset:
        raise SystemExit(f"TEV member {index}: expected offset {offset}, got {actual.get(index)}")
vertex_expected = [2736, 2768, 2800, 2816, 2944, 3072, 3200, 3328]
actual = {int(index): int(offset) for index, offset in re.findall(
    r"OpMemberDecorate\s+%ChannelU\s+(\d+)\s+Offset\s+(\d+)", vertex_source)}
for index, offset in enumerate(vertex_expected):
    if actual.get(index) != offset:
        raise SystemExit(f"Channel member {index}: expected offset {offset}, got {actual.get(index)}")
print("Vulkan TEV and channel shaders compile and match the std140 host layout")
