# SPDX-License-Identifier: Apache-2.0
"""M34 integration gates use the actual native cooker, never a codec mock."""
import copy
import importlib.util
import json
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'tools/sage_build.py'
spec = importlib.util.spec_from_file_location('sage_build', DRIVER)
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)
PACKER = Path(os.environ.get('SAGE_PACK_EXE', ROOT / 'build/sage_pack')).resolve()
GLSLC = shutil.which('glslc')


def asset(i, source, importer='blob', depends=(), settings=None):
    return {'id': f'{i:032x}', 'path': f'assets/{i}', 'importer': importer, 'source': source,
            'depends': [f'{d:032x}' for d in depends], 'settings': settings or {}}


def triangle(root):
    raw = struct.pack('<9f3H', 0, 0, 0, 100, 0, 0, 0, 100, 0, 0, 1, 2)
    (root / 'triangle.bin').write_bytes(raw)
    doc = {'asset': {'version': '2.0'}, 'buffers': [{'uri': 'triangle.bin', 'byteLength': len(raw)}],
           'bufferViews': [{'buffer': 0, 'byteOffset': 0, 'byteLength': 36}, {'buffer': 0, 'byteOffset': 36, 'byteLength': 6}],
           'accessors': [{'bufferView': 0, 'componentType': 5126, 'count': 3, 'type': 'VEC3', 'min': [0, 0, 0], 'max': [100, 100, 0]},
                         {'bufferView': 1, 'componentType': 5123, 'count': 3, 'type': 'SCALAR'}],
           'meshes': [{'primitives': [{'attributes': {'POSITION': 0}, 'indices': 1}]}]}
    (root / 'triangle.gltf').write_text(json.dumps(doc))
    return doc


class PlanTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        (self.root / 'a').write_bytes(b'abcd')
        (self.root / 'b').write_bytes(b'other')
        self.lock = {'name': 'test-lock'}
        self.manifest = {'version': 1, 'target': 'desktop-vulkan', 'assets': [asset(1, 'a'), asset(2, 'b', depends=[1]), asset(3, 'b')]}

    def plan(self):
        return b.build_plan(self.manifest, self.root, self.lock)

    def test_content_keys_ignore_mtime_and_checkout_root(self):
        before = self.plan()
        os.utime(self.root / 'a', (42, 42))
        self.assertEqual(before, self.plan())
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp).resolve()
            shutil.copyfile(self.root / 'a', target / 'a')
            shutil.copyfile(self.root / 'b', target / 'b')
            self.assertEqual(before, b.build_plan(self.manifest, target, self.lock))
        stat = (self.root / 'a').stat()
        (self.root / 'a').write_bytes(b'ABCD')
        os.utime(self.root / 'a', ns=(stat.st_atime_ns, stat.st_mtime_ns))
        after = self.plan()
        self.assertNotEqual(before['assets'][0]['key'], after['assets'][0]['key'])
        self.assertNotEqual(before['assets'][1]['key'], after['assets'][1]['key'])
        self.assertEqual(before['assets'][2], after['assets'][2])
        reasons = b.explanations(after, before)
        self.assertEqual(reasons[f'{1:032x}'], ['input: a'])
        self.assertEqual(reasons[f'{2:032x}'], ['dependency: ' + f'{1:032x}'])

    def test_identity_rename_settings_target_and_toolchain(self):
        before = self.plan()
        self.manifest['assets'][0]['path'] = 'renamed/asset'
        after = self.plan()
        self.assertEqual(after['assets'][0]['recipe']['id'], before['assets'][0]['recipe']['id'])
        self.assertNotEqual(after['assets'][0]['key'], before['assets'][0]['key'])
        self.manifest['target'] = 'kumo'
        target = self.plan()
        self.assertTrue(all(a['key'] != c['key'] for a, c in zip(after['assets'], target['assets'])))
        self.lock['name'] = 'new-toolchain'
        self.assertNotEqual(target, self.plan())

    def test_missing_refs_cycles_and_duplicates(self):
        for mutation in ('missing', 'cycle', 'id', 'path'):
            with self.subTest(mutation=mutation):
                manifest = copy.deepcopy(self.manifest)
                if mutation == 'missing':
                    manifest['assets'][0]['depends'] = [f'{99:032x}']
                elif mutation == 'cycle':
                    manifest['assets'][0]['depends'] = [f'{2:032x}']
                else:
                    manifest['assets'][1][mutation] = manifest['assets'][0][mutation]
                with self.assertRaises(b.BuildError):
                    b.build_plan(manifest, self.root, self.lock)

    def test_paths_and_source_validators_fail_closed(self):
        for source in ('../a', '/a', 'x/../../a', 'a\\b', './a', 'x//a', 'missing', 'a\n'):
            self.manifest['assets'][0]['source'] = source
            with self.subTest(source=source), self.assertRaises(b.BuildError):
                self.plan()
        self.manifest['assets'][0]['source'] = 'a'
        self.manifest['assets'][0]['validators'] = {'source_sha256': '0' * 64}
        with self.assertRaisesRegex(b.BuildError, 'digest validator'):
            self.plan()
        self.manifest['assets'][0]['validators'] = {'min_source_bytes': 5}
        with self.assertRaisesRegex(b.BuildError, 'size validator'):
            self.plan()

    def test_shader_dependency_closure_and_macro_rejection(self):
        (self.root / 'main.vert').write_text('#version 450\n#include "common.glsl"\nvoid main(){}\n')
        (self.root / 'common.glsl').write_text('#include "nested.glsl"\n')
        (self.root / 'nested.glsl').write_text('const float x = 1.;\n')
        self.manifest['assets'] = [asset(1, 'main.vert', 'shader', settings={'stage': 'vert'})]
        self.assertEqual(set(self.plan()['assets'][0]['recipe']['inputs']), {'main.vert', 'common.glsl', 'nested.glsl'})
        (self.root / 'common.glsl').write_text('#include NAME\n')
        with self.assertRaisesRegex(b.BuildError, 'literal quoted'):
            self.plan()

    def test_gltf_dependencies_units_skeleton_and_missing_image(self):
        doc = triangle(self.root)
        settings = dict(b.MESH_SETTINGS, units_to_meters=.01)
        self.manifest['assets'] = [asset(1, 'triangle.gltf', 'mesh', settings=settings)]
        self.assertEqual(set(self.plan()['assets'][0]['recipe']['inputs']), {'triangle.gltf', 'triangle.bin'})
        doc['skins'] = [{'joints': [0]}]
        (self.root / 'triangle.gltf').write_text(json.dumps(doc))
        with self.assertRaisesRegex(b.BuildError, 'skeleton'):
            self.plan()
        del doc['skins']
        doc['images'] = [{'uri': 'missing.png'}]
        (self.root / 'triangle.gltf').write_text(json.dumps(doc))
        with self.assertRaisesRegex(b.BuildError, 'missing.*missing.png'):
            self.plan()

    def test_deep_graph_and_symlink_input_spelling(self):
        self.manifest['assets'] = [asset(i, 'a', depends=[i-1] if i > 1 else []) for i in range(1, 2001)]
        self.assertEqual(len(self.plan()['assets']), 2000)
        (self.root / 'alias.glsl').symlink_to('a')
        (self.root / 'main.vert').write_text('#include "alias.glsl"\n')
        self.manifest['assets'] = [asset(1, 'main.vert', 'shader', settings={'stage': 'vert'})]
        self.assertIn('alias.glsl', self.plan()['assets'][0]['recipe']['inputs'])


@unittest.skipUnless(PACKER.is_file(), 'build sage_pack and set SAGE_PACK_EXE')
class NativeBuildTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='sage-m34-test-')
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name).resolve()
        self.project = self.base / 'project'
        self.project.mkdir()
        (self.project / 'a').write_bytes(b'payload\x00' * 8192)
        (self.project / 'b').write_text('[Tuning]\nspeed = 1.5\ncount = 9u\n')
        self.manifest = {'version': 1, 'target': 'desktop-vulkan', 'assets': [asset(1, 'a'), asset(2, 'b', 'schema', [1]), asset(3, 'a')]}
        self.manifest_path = self.project / 'manifest.json'
        self.save()
        self.lock = self.base / 'lock.json'
        b.atomic_write(self.lock, b.canonical(b.pin(PACKER, Path(GLSLC) if GLSLC else None, 'test-pinned')))

    def save(self):
        self.manifest_path.write_text(json.dumps(self.manifest))

    def command(self, name='build', cache='cache', **kw):
        cmd = [sys.executable, '-B', str(DRIVER), name, str(self.manifest_path), '--lock', str(self.lock), '--packer', str(PACKER)]
        if GLSLC:
            cmd += ['--glslc', GLSLC]
        if name == 'build':
            cmd += ['--cache', str(self.base / cache), '--jobs', '3', '--output', str(self.base / (cache + '.sagepack')),
                    '--receipt', str(self.base / (cache + '-receipt.json')), '--report', str(self.base / (cache + '-report.json'))]
        for key, value in kw.items():
            if value is not False:
                cmd.append('--' + key.replace('_', '-'))
                if value is not True:
                    cmd.append(str(value))
        return cmd

    def run_build(self, cache='cache', expected=0, **kw):
        result = subprocess.run(self.command(cache=cache, **kw), capture_output=True, text=True, timeout=90)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        if expected:
            return result
        return b.read_json(self.base / (cache + '-receipt.json')), b.read_json(self.base / (cache + '-report.json'))

    def test_cold_warm_closure_and_two_roots_byte_identity(self):
        first, report = self.run_build()
        self.assertEqual(report['counts']['cooked'], 3)
        second, report = self.run_build(cache_only=True)
        self.assertEqual(first, second)
        self.assertEqual(report['counts']['local-hit'], 3)
        # Another independently empty cache and project root, same pinned binaries.
        clone = self.base / 'other-machine-root'
        shutil.copytree(self.project, clone)
        self.manifest_path = clone / 'manifest.json'
        clean, _ = self.run_build('clean')
        self.assertEqual(first, clean)
        self.assertEqual((self.base / 'cache.sagepack').read_bytes(), (self.base / 'clean.sagepack').read_bytes())
        # Only asset 2 changes; the two blobs stay cached.
        (clone / 'b').write_text('[Tuning]\nspeed = 7.5\ncount = 9u\n')
        changed, report = self.run_build('clean', previous=self.base / 'cache-receipt.json')
        self.assertEqual(report['counts'], {'cooked': 1, 'local-hit': 2, 'shared-hit': 0})
        self.assertNotEqual(changed['pack'], first['pack'])

    def test_shared_offline_corruption_and_incomplete_entry_recovery(self):
        first, _ = self.run_build(shared_cache=self.base / 'shared')
        if os.name == 'posix':
            # A peer in the configured build group can traverse entries and read
            # both files; this catches mkdtemp/mkstemp's otherwise private modes.
            job = first['assets'][0]
            entry = b.Cache(self.base / 'shared').entry(job['key'])
            self.assertEqual(entry.stat().st_mode & 0o050, 0o050)
            self.assertEqual(entry.parent.stat().st_mode & 0o2070, 0o2070)
            for name in ('record.json', 'artifact.sagepack'):
                self.assertTrue((entry / name).stat().st_mode & 0o040)
        second, report = self.run_build('fresh', shared_cache=self.base / 'shared', cache_only=True)
        self.assertEqual(first, second)
        self.assertEqual(report['counts']['shared-hit'], 3)
        damaged = next((self.base / 'fresh/entries').glob('*/*/artifact.sagepack'))
        damaged.write_bytes(b'broken')
        _, report = self.run_build('fresh', offline=True, shared_cache=self.base / 'shared')
        self.assertEqual(report['counts']['cooked'], 1)
        self.assertTrue(list((self.base / 'fresh/entries').glob('*/corrupt-*')))
        # A killed writer may leave a staging directory; it never counts as a hit.
        job = first['assets'][0]
        entry = b.Cache(self.base / 'fresh').entry(job['key'])
        shutil.rmtree(entry)
        entry.mkdir()
        (entry / 'artifact.sagepack').write_bytes(b'partial')
        _, report = self.run_build('fresh', offline=True)
        self.assertEqual(report['counts']['cooked'], 1)
        result = self.run_build('missing', expected=1, cache_only=True, offline=True)
        self.assertIn('cache-only miss', result.stderr)

    def test_concurrent_builders_and_distributed_shards(self):
        if GLSLC:
            (self.project / 'main.vert').write_text('#version 450\nvoid main(){gl_Position=vec4(0,0,0,1);}\n')
            self.manifest['assets'].append(asset(4, 'main.vert', 'shader', settings={'stage': 'vert'}))
            self.save()
        commands = [self.command(cache='left', shared_cache=self.base / 'shared'),
                    self.command(cache='right', shared_cache=self.base / 'shared')]
        processes = [subprocess.Popen(c, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for c in commands]
        for proc in processes:
            out, err = proc.communicate(timeout=90)
            self.assertEqual(proc.returncode, 0, out + err)
        self.assertEqual((self.base / 'left.sagepack').read_bytes(), (self.base / 'right.sagepack').read_bytes())
        for i in range(2):
            self.run_build(f'worker-{i}', shared_cache=self.base / 'distributed', cook_only=True, shard=f'{i}/2')
        receipt, report = self.run_build('coordinator', shared_cache=self.base / 'distributed', cache_only=True)
        self.assertEqual(report['counts']['shared-hit'], len(self.manifest['assets']))
        self.assertEqual(receipt['pack'], b.read_json(self.base / 'left-receipt.json')['pack'])

    def test_shared_unavailable_and_nonreproducible_writers(self):
        shared = self.base / 'not-a-directory'
        shared.write_text('unavailable')
        first, report = self.run_build(shared_cache=shared)
        self.assertTrue(report['warnings'])
        original_job = first['assets'][0]
        # Another valid pack with the same identity but different content cannot
        # replace the first writer's result under the original recipe key.
        (self.project / 'a').write_bytes(b'different payload')
        other, _ = self.run_build('other')
        artifact = b.Cache(self.base / 'other').entry(other['assets'][0]['key']) / 'artifact.sagepack'
        with self.assertRaisesRegex(b.BuildError, 'nonreproducible'):
            b.Cache(self.base / 'cache').publish(original_job, artifact)

    def test_source_snapshot_drift_timeout_and_protected_outputs(self):
        plan = b.build_plan(self.manifest, self.project, b.read_json(self.lock))
        (self.project / 'a').write_bytes(b'changed after planning')
        with self.assertRaisesRegex(b.BuildError, 'source changed'):
            b.cook(plan['assets'][0], self.project, PACKER, GLSLC, 30, self.base)
        result = self.run_build('timeout', expected=1, timeout=.00001)
        self.assertIn('worker timeout', result.stderr)
        self.assertFalse((self.base / 'timeout.sagepack').exists())
        before = (self.project / 'a').read_bytes()
        self.assertIn('cannot overwrite', self.run_build(expected=1, output=self.project / 'a').stderr)
        self.assertEqual(before, (self.project / 'a').read_bytes())

    def test_rename_keeps_guid_native_validation_and_rejects_duplicates(self):
        first, _ = self.run_build()
        self.manifest['assets'][0]['path'] = 'renamed/blob'
        self.save()
        after, _ = self.run_build()
        self.assertEqual(first['assets'][0]['recipe']['id'], after['assets'][0]['recipe']['id'])
        pack = self.base / 'cache.sagepack'
        self.assertEqual(subprocess.run([PACKER, '--validate', pack]).returncode, 0)
        # Native merge cannot silently produce duplicate paths or identities.
        cmd = [PACKER, '--output', self.base / 'bad.sagepack', '--cooked', pack, '--cooked', pack]
        self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)
        self.assertFalse((self.base / 'bad.sagepack').exists())

    def test_native_corrupt_bounds_codecs_hashes_and_truncations(self):
        self.manifest['assets'] = [asset(1, 'a')]
        self.save()
        self.run_build()
        raw = bytearray((self.base / 'cache.sagepack').read_bytes())
        cases = [raw[:n] for n in (0, 63, 64, 72, len(raw)-1)]
        # Header TOC/trailer/count/size corruptions, payload and trailer identity.
        for offset in (8, 12, 16, 24, 28, 32, 40, 44, 48, 52, 56, 72, 104, 120, 136, 140):
            changed = raw[:]
            changed[offset] ^= 0x7f
            cases.append(changed)
        # Mutate every byte of the first chunk descriptor independently.
        for offset in range(120, 144):
            changed = raw[:]
            changed[offset] ^= 0xff
            cases.append(changed)
        for i, changed in enumerate(cases):
            bad = self.base / 'corrupt.sagepack'
            bad.write_bytes(changed)
            result = subprocess.run([PACKER, '--validate', bad], capture_output=True, timeout=10)
            self.assertNotEqual(result.returncode, 0, f'accepted mutation {i}')
            self.assertGreaterEqual(result.returncode, 0, f'crashed on mutation {i}')

    def test_mesh_conversion_and_shader_include_iteration(self):
        triangle(self.project)
        self.manifest['assets'] = [asset(1, 'triangle.gltf', 'mesh', settings=dict(b.MESH_SETTINGS, units_to_meters=.01))]
        if GLSLC:
            (self.project / 'main.vert').write_text('#version 450\n#extension GL_GOOGLE_include_directive : require\n#include "common.glsl"\nvoid main(){gl_Position=vec4(X,0,0,1);}\n')
            (self.project / 'common.glsl').write_text('const float X=0.;\n')
            self.manifest['assets'].append(asset(2, 'main.vert', 'shader', settings={'stage': 'vert'}))
        self.save()
        first, _ = self.run_build()
        self.assertTrue(first['pack']['bytes'] > 0)
        self.manifest['assets'][0]['settings']['units_to_meters'] = 1
        self.save()
        second, report = self.run_build()
        self.assertNotEqual(first['artifacts'][0]['sha256'], second['artifacts'][0]['sha256'])
        self.assertEqual(report['counts']['cooked'], 1)
        if GLSLC:
            (self.project / 'common.glsl').write_text('const float X=1.;\n')
            _, report = self.run_build()
            self.assertEqual(report['counts']['cooked'], 1)
            self.assertEqual(report['counts']['local-hit'], 1)

    @unittest.skipUnless(os.name == 'posix', 'POSIX process-group cancellation gate')
    def test_interrupted_build_preserves_output_and_recovers(self):
        self.run_build()
        before = (self.base / 'cache.sagepack').read_bytes()
        # Many real jobs ensure cancellation intersects native workers. Wait for
        # the first immutable entry, then signal the coordinator and its children.
        self.manifest['assets'] = [asset(i, 'a') for i in range(10, 210)]
        self.save()
        proc = subprocess.Popen(self.command(cache='cancel', output=self.base / 'cache.sagepack'), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and proc.poll() is None:
            if list((self.base / 'cancel/entries').glob('*/*/record.json')):
                break
            time.sleep(.02)
        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=15)
        self.assertEqual(proc.returncode, 130, out + err)
        self.assertFalse((self.base / 'cancel.sagepack').exists())
        self.assertEqual(before, (self.base / 'cache.sagepack').read_bytes())
        # Resume a bounded subset; previously completed entries remain valid.
        self.manifest['assets'] = self.manifest['assets'][:8]
        self.save()
        _, report = self.run_build('cancel')
        self.assertGreater(report['counts']['local-hit'], 0)

    def test_tool_drift_and_artifact_validator_do_not_replace_output(self):
        self.run_build()
        before = (self.base / 'cache.sagepack').read_bytes()
        lock = b.read_json(self.lock)
        lock['packer_sha256'] = '0' * 64
        b.atomic_write(self.lock, b.canonical(lock))
        self.assertIn('pinned toolchain differs', self.run_build(expected=1).stderr)
        b.atomic_write(self.lock, b.canonical(b.pin(PACKER, Path(GLSLC) if GLSLC else None, 'test-pinned')))
        self.manifest['assets'][0]['validators'] = {'max_artifact_bytes': 1}
        self.save()
        self.assertIn('artifact size validator', self.run_build(expected=1).stderr)
        self.assertEqual(before, (self.base / 'cache.sagepack').read_bytes())


if __name__ == '__main__':
    unittest.main()
