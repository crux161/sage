# SPDX-License-Identifier: Apache-2.0
"""Generated Odin declarations: reproducibility, fail-closed types, native ABI."""
import copy
import os
from pathlib import Path
import subprocess
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import sage_bindings as bindings


class OdinTests(unittest.TestCase):
    def setUp(self):
        self.catalog = bindings.read_json(ROOT / 'docs/reference/SAGE_BINDINGS.json')

    def test_generated_file_covers_every_c_symbol_and_is_current(self):
        text = bindings.odin(self.catalog)
        self.assertEqual(text, (ROOT / 'bindings/odin/sage.odin').read_text())
        functions = [e for e in self.catalog['entries'] if e['kind'] == 'function']
        self.assertEqual(sum('    @(link_name=' in line for line in text.splitlines()),
                         len(functions) + len({e['undo'] for e in functions if e.get('undo')}))
        for entry in functions:
            self.assertIn('@(link_name="' + entry['origin']['c_symbol'] + '")', text)
        self.assertIn('arg_out_present: ^c.int', text)
        self.assertIn('arg_out_wait: ^Wait', text)
        self.assertIn('arg_entity: Entity', text)
        self.assertIn('arg_transform: ^Transform', text)
        self.assertNotIn('-> bool', text)  # SAGE boolean ABI uses C int.

    def test_unsupported_native_types_do_not_emit_guessed_abis(self):
        bad = copy.deepcopy(self.catalog)
        fn = next(e for e in bad['entries'] if e['kind'] == 'function')
        fn['c_parameters'][0]['type'] = 'MysteryType'
        with self.assertRaisesRegex(ValueError, 'unsupported Odin C type'):
            bindings.odin(bad)

    @unittest.skipUnless(os.environ.get('SAGE_ODIN') and os.environ.get('SAGE_ODIN_FIXTURE'),
                         'Odin native compiler/fixture not configured')
    def test_native_compiler_layout_and_live_c_calls(self):
        odin = Path(os.environ['SAGE_ODIN']).resolve()
        fixture = Path(os.environ['SAGE_ODIN_FIXTURE']).resolve()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); (root / 'sage').mkdir()
            shutil.copy2(fixture, root / fixture.name)
            (root / 'sage/sage.odin').write_text(bindings.odin(self.catalog, '../' + fixture.name))
            code = '''package main
import sage "sage"
foreign import fixture "LIBRARY"
foreign fixture {
    @(link_name="sage_m36_odin_create") create :: proc "c" () -> rawptr ---
    @(link_name="sage_m36_odin_destroy") destroy :: proc "c" (host: rawptr) ---
    @(link_name="sage_m36_odin_entity") entity :: proc "c" (host: rawptr) -> u32 ---
    @(link_name="sage_m36_odin_layout") layout :: proc "c" (index: u32) -> uintptr ---
}
main :: proc() {
    assert(size_of(sage.Transform) == layout(0))
    assert(offset_of(sage.Transform, rotation) == layout(1))
    assert(offset_of(sage.Transform, scale) == layout(2))
    assert(size_of(sage.RayHit) == layout(3))
    assert(offset_of(sage.RayHit, fraction) == layout(4))
    assert(offset_of(sage.RayHit, material_tag) == layout(5))
    assert(size_of(sage.Guid) == layout(6))
    assert(size_of(sage.Entity) == layout(7))
    assert(size_of(sage.Bind_Status) == layout(8))
    host := create()
    assert(host != nil)
    defer destroy(host)
    actor := entity(host)
    present: i32
    alive: i32
    step: f64
    assert(sage.time_fixed_step(host, &step) == sage.OK && step > 0)
    assert(sage.ecs_entity_alive(host, actor, &alive) == sage.OK && alive == 1)
    transform: sage.Transform
    assert(sage.ecs_get_transform(host, actor, &transform, &present) == sage.OK && present == 1)
    assert(transform.position.x == 1 && transform.rotation.w == 1)
    transform.position = {9,8,7}
    assert(sage.ecs_set_transform(host, actor, &transform) == sage.OK)
    transform = {}
    assert(sage.ecs_get_transform(host, actor, &transform, &present) == sage.OK)
    assert(transform.position.x == 9 && transform.position.y == 8 && transform.position.z == 7)
    guid: sage.Guid
    assert(sage.ecs_entity_guid(host, actor, &guid, &present) == sage.OK && present == 1)
    assert(guid.lo == 0xfedcba9876543210 && guid.hi == 0x123456789abcdef0)
    resolved: sage.Entity
    assert(sage.ecs_find_by_guid(host, guid, &resolved, &present) == sage.OK && resolved == actor)
    ray: sage.RayHit
    origin := sage.Vec3{0,0,0}
    direction := sage.Vec3{0,0,1}
    assert(sage.phys_raycast(host, origin, direction, 100, &ray, &present) == sage.OK && present == 0)
}
'''.replace('LIBRARY', fixture.name)
            (root / 'smoke.odin').write_text(code)
            env = dict(os.environ)
            env['DYLD_LIBRARY_PATH'] = str(root)
            env['LD_LIBRARY_PATH'] = str(root)
            result = subprocess.run([str(odin), 'run', str(root / 'smoke.odin'), '-file',
                                     '-out:' + str(root / 'smoke')], capture_output=True, timeout=60, env=env)
            self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())


if __name__ == '__main__':
    unittest.main()
