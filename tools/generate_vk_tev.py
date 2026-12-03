#!/usr/bin/env python3
"""Compile the experimental TEV shader and embed its Vulkan 1.0 SPIR-V."""
import struct
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent.parent
shader = root / 'nWiiRuntime/shaders/vulkan/tev.frag'
output = root / 'nWiiRuntime/include/runtime/gx/vulkan_tev_spirv.h'
with tempfile.TemporaryDirectory(prefix='nwii-tev-') as directory:
    spv = Path(directory) / 'tev.spv'
    subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.0', '-Os', str(shader), '-o', str(spv)], check=True)
    subprocess.run(['spirv-val', '--target-env', 'vulkan1.0', str(spv)], check=True)
    data = spv.read_bytes()
words = struct.unpack('<%dI' % (len(data) // 4), data)
lines = ['    ' + ', '.join(f'0x{x:08x}u' for x in words[i:i+8]) + ','
         for i in range(0, len(words), 8)]
output.write_text('#pragma once\n#include <cstdint>\n'
    '// Generated from shaders/vulkan/tev.frag by glslangValidator -V --target-env vulkan1.0 -Os.\n'
    'namespace nwii::runtime::gx::vk_shaders {\ninline constexpr uint32_t kTevFrag[] = {\n'
    + '\n'.join(lines) + '\n};\n}\n')
