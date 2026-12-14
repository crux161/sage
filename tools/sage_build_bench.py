#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Declared synthetic M34 content workflow benchmark; no production-project claim."""
import argparse
import hashlib
import json
import platform
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import sage_build as b


def generate(root, count, shader):
    root.mkdir(parents=True)
    assets = []
    raw = struct.pack('<9f3H', 0, 0, 0, 100, 0, 0, 0, 100, 0, 0, 1, 2)
    (root / 'triangle.bin').write_bytes(raw)
    gltf = {'asset': {'version': '2.0'}, 'buffers': [{'uri': 'triangle.bin', 'byteLength': len(raw)}],
            'bufferViews': [{'buffer': 0, 'byteLength': 36}, {'buffer': 0, 'byteOffset': 36, 'byteLength': 6}],
            'accessors': [{'bufferView': 0, 'componentType': 5126, 'count': 3, 'type': 'VEC3', 'min': [0, 0, 0], 'max': [100, 100, 0]},
                          {'bufferView': 1, 'componentType': 5123, 'count': 3, 'type': 'SCALAR'}],
            'meshes': [{'primitives': [{'attributes': {'POSITION': 0}, 'indices': 1}]}]}
    (root / 'triangle.gltf').write_bytes(b.canonical(gltf))
    # Uncompressed 16x16 TGA: native texture codec/mip path, generated in memory.
    header = struct.pack('<BBBHHBHHHHBB', 0, 0, 2, 0, 0, 0, 0, 0, 16, 16, 32, 0x28)
    (root / 'texture.tga').write_bytes(header + bytes([50, 100, 200, 255]) * 256)
    (root / 'common.glsl').write_text('const float X = 0.;\n')
    (root / 'main.vert').write_text('#version 450\n#extension GL_GOOGLE_include_directive : require\n#include "common.glsl"\nvoid main(){gl_Position=vec4(X,0,0,1);}\n')
    for i in range(count):
        item = {'id': f'{i+1:032x}', 'path': f'assets/{i:05d}', 'importer': 'blob', 'source': f'blob-{i:05d}.bin'}
        # Most sources are independent, with a small declared reverse closure.
        if i % 128 == 127:
            item.update(importer='mesh', source='triangle.gltf', settings=dict(b.MESH_SETTINGS, units_to_meters=.01))
        elif i % 512 == 510:
            item.update(importer='texture', source='texture.tga', settings={'color': 'preserve-encoded', 'mips': 'encoded-box'})
        elif shader and i % 512 == 509:
            item.update(importer='shader', source='main.vert', settings={'stage': 'vert'})
        elif i % 2:
            item.update(importer='schema', source=f'tuning-{i:05d}.ini')
            (root / item['source']).write_text(f'[Tuning]\ncount = {i}u\nspeed = 1.5\nlabel = "asset-{i}"\n')
        else:
            (root / item['source']).write_bytes(hashlib.shake_256(f'm34-{i}'.encode()).digest(65536))
        if i in (1, 3):
            item['depends'] = [f'{(1 if i == 1 else 2):032x}']
        assets.append(item)
    manifest = {'version': 1, 'target': 'desktop-vulkan', 'assets': assets}
    (root / 'manifest.json').write_bytes(b.canonical(manifest))
    return manifest


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True, help='new or empty evidence directory')
    p.add_argument('--packer', type=Path, required=True)
    p.add_argument('--glslc', type=Path)
    p.add_argument('--assets', type=int, default=4096)
    p.add_argument('--jobs', type=int, default=8)
    args = p.parse_args()
    out = args.out.resolve()
    if (out.exists() and any(out.iterdir())) or args.assets < 512:
        p.error('--out must be empty; --assets must be at least 512')
    out.mkdir(parents=True, exist_ok=True)
    packer = args.packer.resolve()
    glslc = args.glslc.resolve() if args.glslc else None
    project = out / 'project-a'
    manifest = generate(project, args.assets, bool(glslc))
    lock = out / 'toolchain.lock.json'
    b.atomic_write(lock, b.canonical(b.pin(packer, glslc, 'm34-declared-fixture')))
    results = {}

    def execute(label, root, cache, previous=None):
        cmd = [sys.executable, '-B', str(Path(b.__file__).resolve()), 'build', str(root / 'manifest.json'),
               '--lock', str(lock), '--packer', str(packer), '--cache', str(out / cache), '--jobs', str(args.jobs),
               '--output', str(out / (label + '.sagepack')), '--receipt', str(out / (label + '-receipt.json')),
               '--report', str(out / (label + '-report.json'))]
        if glslc:
            cmd += ['--glslc', str(glslc)]
        if previous:
            cmd += ['--previous', str(out / (previous + '-receipt.json'))]
        start = time.monotonic()
        with (out / (label + '.log')).open('w') as log:
            subprocess.run(cmd, check=True, stdout=log, stderr=subprocess.STDOUT)
        results[label] = {'wall_seconds': time.monotonic() - start, **b.read_json(out / (label + '-report.json'))}
        print(label, results[label]['wall_seconds'], results[label]['counts'], flush=True)
        return b.read_json(out / (label + '-receipt.json'))

    cold = execute('cold', project, 'cache-a')
    warm = execute('warm', project, 'cache-a', 'cold')
    if cold != warm:
        raise RuntimeError('warm receipt differs')
    clone = out / 'project-b'
    shutil.copytree(project, clone)
    other = execute('independent-root', clone, 'cache-b')
    if cold != other:
        raise RuntimeError('independent clean root/cache receipt differs')
    (project / 'blob-00000.bin').write_bytes(b'edited\n' + (project / 'blob-00000.bin').read_bytes()[7:])
    edited = execute('single-source', project, 'cache-a', 'cold')
    changed = [a['recipe']['id'] for a, c in zip(edited['assets'], cold['assets']) if a['key'] != c['key']]
    if changed != [f'{i:032x}' for i in (1, 2, 4)] or results['single-source']['counts']['cooked'] != 3:
        raise RuntimeError('source edit invalidated unexpected dependency closure')
    kinds = {k: sum(a['importer'] == k for a in manifest['assets']) for k in b.TYPES}
    summary = {'version': 1, 'fixture': 'synthetic-mixed-content-v1', 'assets': args.assets, 'kinds': kinds,
               'unique_source_bytes': sum(f.stat().st_size for f in project.iterdir() if f.name != 'manifest.json'),
               'jobs': args.jobs, 'host': {'system': platform.system(), 'release': platform.release(), 'machine': platform.machine()},
               'toolchain': b.read_json(lock), 'matching_pack_sha256': cold['pack']['sha256'], 'pack_bytes': cold['pack']['bytes'],
               'independent_roots_match': True, 'two_physical_machines_tested': False, 'edited_closure': changed,
               'results': {k: {field: v[field] for field in ('wall_seconds', 'seconds', 'counts')} for k, v in results.items()}}
    b.atomic_write(out / 'summary.json', b.canonical(summary))


if __name__ == '__main__':
    main()
