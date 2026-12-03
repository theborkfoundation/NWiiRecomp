#!/usr/bin/env python3
"""Compile the Vulkan vertex/TEV shaders and embed their Vulkan 1.0 SPIR-V."""
import struct
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent.parent
vert_shader = root / 'nWiiRuntime/shaders/vulkan/triangle.vert'
frag_shader = root / 'nWiiRuntime/shaders/vulkan/tev.frag'
output = root / 'nWiiRuntime/include/runtime/gx/vulkan_tev_spirv.h'

VARIANTS = [
    ('kTriangleUnlitVert', vert_shader, ['-DFAST_UNLIT=1']),
    ('kTevFrag', frag_shader, []),
    ('kTevNoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1']),
    ('kTevSt1NoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFIXED_STAGES=1']),
    ('kTevSt2NoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFIXED_STAGES=2']),
    ('kTevFast1Tex0NoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFAST_PATH=1']),
    ('kTevFast1Tex0AtFrag', frag_shader, ['-DFAST_PATH=1']),
    ('kTevFast1SolidNoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFAST_PATH=2']),
    ('kTevFast2TintMap0NoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFAST_PATH=3', '-DS1_MAP=0', '-DS1_TC=0']),
    ('kTevFast2TintMap1NoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFAST_PATH=3', '-DS1_MAP=1', '-DS1_TC=1']),
    ('kTevFast2TintMap1AtFrag', frag_shader, ['-DFAST_PATH=3', '-DS1_MAP=1', '-DS1_TC=1']),
    ('kTevFast4YuvNoAtFrag', frag_shader, ['-DNO_ALPHA_TEST=1', '-DFAST_PATH=4']),
]

sections = [
    '#pragma once',
    '#include <cstdint>',
    '// Generated from shaders/vulkan/{triangle.vert,tev.frag} by glslangValidator -V --target-env vulkan1.0 -Os.',
    'namespace nwii::runtime::gx::vk_shaders {',
]

with tempfile.TemporaryDirectory(prefix='nwii-tev-') as directory:
    for idx, (symbol, shader, defs) in enumerate(VARIANTS):
        spv = Path(directory) / f'{idx}_{symbol}.spv'
        subprocess.run(
            ['glslangValidator', '-V', '--target-env', 'vulkan1.0', '-Os', *defs, str(shader), '-o', str(spv)],
            check=True,
        )
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.0', str(spv)], check=True)
        data = spv.read_bytes()
        words = struct.unpack('<%dI' % (len(data) // 4), data)
        lines = ['    ' + ', '.join(f'0x{x:08x}u' for x in words[i:i+8]) + ','
                 for i in range(0, len(words), 8)]
        sections.append(f'inline constexpr uint32_t {symbol}[] = {{')
        sections.extend(lines)
        sections.append('};')

sections.append('}')
output.write_text('\n'.join(sections) + '\n')
