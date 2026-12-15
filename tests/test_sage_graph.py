# SPDX-License-Identifier: Apache-2.0
"""M36 graph schema, dataflow, reproducibility, bindings and VM parity gates."""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import sage_bindings as bindings
import sage_graph as graph


def fixture():
    return bindings.read_json(ROOT / 'resources/examples/branching_gameplay.graph.json')


def uid(n):
    return f'{n:032x}'


class GraphTests(unittest.TestCase):
    def setUp(self):
        self.document = fixture()
        self.contract = bindings.read_json(ROOT / 'docs/reference/SAGE_BINDINGS.json')

    def compile(self, document=None):
        return graph.compile_graph(document if document is not None else self.document, self.contract)

    def test_stable_identity_determinism_and_effect_propagation(self):
        source, locations = self.compile()
        changed = copy.deepcopy(self.document)
        changed['functions'].reverse()
        for fn in changed['functions']:
            fn['nodes'].reverse()
        source2, locations2 = self.compile(changed)
        self.assertEqual(source, source2)
        self.assertEqual(locations['locations'], locations2['locations'])
        self.assertEqual(hashlib.sha256(source.encode()).hexdigest(), locations['source_sha256'])
        main = next(f for f in locations['functions'] if f['name'] == 'run')
        self.assertEqual(main['effects'], ['deferred', 'read', 'suspends'])
        node = next(p for p in locations['locations'] if p['node'] == uid(1008) and p['pin'] is None)
        self.assertEqual(graph.map_line(locations, node['line'])['node'], uid(1008))

    def test_rename_retains_function_node_and_pin_identities(self):
        _, before = self.compile()
        self.document['functions'][1]['name'] = 'show_stage'
        _, after = self.compile()
        self.assertEqual(before['locations'], after['locations'])
        self.assertNotEqual(before['source_sha256'], after['source_sha256'])

    def test_versions_domains_unknown_fields_and_duplicate_ids(self):
        variants = []
        for key, value in [('version', 2), ('version', True), ('domain', 'material'), ('surprise', 1)]:
            doc = fixture(); doc[key] = value; variants.append(doc)
        doc = fixture(); doc['functions'][1]['id'] = doc['functions'][0]['id']; variants.append(doc)
        doc = fixture(); doc['functions'][0]['nodes'][1]['out'] = uid(2001); variants.append(doc)
        for doc in variants:
            with self.subTest(doc=doc), self.assertRaises(graph.GraphError):
                self.compile(doc)

    def test_cycles_recursion_unreachable_and_missing_targets(self):
        doc = fixture(); doc['functions'][0]['nodes'][2]['next'] = uid(1002)
        with self.assertRaisesRegex(graph.GraphError, 'cyclic'):
            self.compile(doc)
        doc = fixture(); doc['functions'][1]['nodes'][0] = {
            'id': uid(1101), 'op': 'invoke', 'function': uid(10), 'next': uid(1102)}
        with self.assertRaisesRegex(graph.GraphError, 'cyclic'):
            self.compile(doc)
        doc = fixture(); doc['functions'][0]['nodes'].append({'id': uid(5000), 'op': 'return'})
        with self.assertRaisesRegex(graph.GraphError, 'unreachable'):
            self.compile(doc)
        doc = fixture(); doc['functions'][0]['nodes'][0]['next'] = uid(9999)
        with self.assertRaisesRegex(graph.GraphError, 'target'):
            self.compile(doc)

    def test_pin_types_and_branch_dominance_with_readable_identity(self):
        self.document['functions'][0]['nodes'][13]['inputs'][0] = uid(2009)
        with self.assertRaisesRegex(graph.GraphError, 'dominate') as error:
            self.compile()
        self.assertEqual(error.exception.diagnostic['node'], uid(1014))
        self.assertEqual(error.exception.diagnostic['pin'], uid(2009))
        doc = fixture(); doc['functions'][0]['nodes'][0].update(type='boolean', value=True)
        with self.assertRaisesRegex(graph.GraphError, 'type/arity'):
            self.compile(doc)
        doc = fixture(); doc['functions'][0]['nodes'][1]['binding'] = 'sage.arbitrary.eval'
        with self.assertRaisesRegex(graph.GraphError, 'unknown host'):
            self.compile(doc)

    def test_nullable_values_numeric_bounds_and_unicode_literals(self):
        self.assertEqual(graph.literal(None, 'Entity?'), 'nil')
        self.assertEqual(graph.literal(True, 'boolean'), 'true')
        self.assertIn('\\195\\169', graph.literal('é', 'string'))
        for value, typ in [(1 << 53, 'u64'), (-1, 'u32'), (True, 'number'),
                           (float('nan'), 'number'), (float('inf'), 'number'), ('\0', 'string'),
                           (3.5e38, 'f32'), (1 << 31, 'i32')]:
            with self.subTest(value=value, typ=typ), self.assertRaises(graph.GraphError):
                graph.literal(value, typ)
        doc = fixture(); doc['functions'][0]['nodes'][10]['type'] = 'Entity'
        with self.assertRaises(graph.GraphError):
            self.compile(doc)

    def test_duplicate_json_keys_and_runtime_capacity(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'bad.json'; path.write_text('{"version":1,"version":2}')
            with self.assertRaisesRegex(ValueError, 'duplicate JSON key'):
                bindings.read_json(path)
        self.document['functions'][0]['parameters'] = [
            {'id': uid(9000+i), 'name': f'p{i}', 'type': 'number'} for i in range(17)]
        with self.assertRaisesRegex(graph.GraphError, 'at most 16'):
            self.compile()

    def test_catalog_carries_structured_signatures_and_layout_independent_fields(self):
        entries = {e['qualified_name']: e for e in self.contract['entries']}
        self.assertEqual(entries['sage.ecs.Transform']['fields'][0], {'name': 'position', 'type': 'vec3', 'c_type': 'WakaVec3'})
        self.assertEqual(entries['sage.ecs.set_transform']['parameters'][1]['type'], 'Transform')
        self.assertEqual(entries['sage.ecs.set_transform']['undo'], 'sage_waka_ecs_undo_transform')
        self.assertEqual(entries['sage.ecs.get_transform']['returns'], {'type': 'Transform', 'nullable': True})
        self.assertEqual(entries['sage.phys.await_overlap']['module_version'], 2)
        self.assertEqual(entries['sage.phys.await_overlap']['returns']['type'], 'void')
        if os.environ.get('SAGE_SYMBOLS'):
            current = bindings.catalog(bindings.read_json(os.environ['SAGE_SYMBOLS']))
            self.assertEqual(current, self.contract)

    @unittest.skipUnless(os.environ.get('SAGE_FUDE') and os.environ.get('SAGE_M36_RUNNER'),
                         'set SAGE_FUDE, SAGE_DIGEST and SAGE_M36_RUNNER for VM parity')
    def test_packaged_text_and_graph_run_the_same_branching_feature(self):
        fude = Path(os.environ['SAGE_FUDE']).resolve()
        digest = Path(os.environ['SAGE_DIGEST']).resolve()
        runner = Path(os.environ['SAGE_M36_RUNNER']).resolve()
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            source, source_map = self.compile()
            (tmp / 'graph.waka').write_text(source)
            (tmp / 'text.waka').write_text((ROOT / 'resources/examples/branching_gameplay.waka').read_text())
            for mode in ('graph', 'text'):
                cmd = [str(fude), 'build', str(tmp / (mode + '.waka')), '--root', str(tmp),
                       '--root', str(digest.parent), '--sage-digest', digest.name,
                       '-o', str(tmp / (mode + '.wak')), '--format=json']
                result = subprocess.run(cmd, capture_output=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())
                container = (tmp / (mode + '.wak')).read_bytes()
                self.assertEqual(container[:8], b'SAGEWAK1')
                result = subprocess.run([str(runner), str(tmp / (mode + '.wak'))], capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
            # The public compiler CLI consumes the contract and digest together.
            cli = subprocess.run([sys.executable, '-B', str(ROOT / 'tools/sage_graph.py'),
                str(ROOT / 'resources/examples/branching_gameplay.graph.json'), '--contract',
                str(ROOT / 'docs/reference/SAGE_BINDINGS.json'), '--output', str(tmp / 'cli.waka'),
                '--map', str(tmp / 'cli.map.json'), '--fude', str(fude), '--sage-digest', str(digest),
                '--container', str(tmp / 'cli.wak')], capture_output=True, timeout=30)
            self.assertEqual(cli.returncode, 0, cli.stderr.decode())
            self.assertEqual((tmp / 'cli.waka').read_text(), source)
            self.assertEqual(json.loads((tmp / 'cli.map.json').read_text()), source_map)
            # Unused vector kinds need no sage.digest export: their structural
            # annotations still compile against a catalog using only vec3/quat.
            doc = fixture()
            for offset, typ in enumerate(('vec2', 'vec4')):
                fields = graph.RECORDS[typ]
                nodes = []
                base = 4000 + offset * 100
                for i, field in enumerate(fields):
                    nodes.append({'id': uid(base+i), 'op': 'literal', 'type': 'number', 'value': i,
                                  'out': uid(base+40+i), 'next': uid(base+i+1)})
                nodes += [{'id': uid(base+len(fields)), 'op': 'record', 'type': typ,
                           'inputs': [uid(base+40+i) for i in range(len(fields))],
                           'out': uid(base+80), 'next': uid(base+len(fields)+1)},
                          {'id': uid(base+len(fields)+1), 'op': 'return', 'inputs': [uid(base+80)]}]
                doc['functions'].append({'id': uid(base+90), 'name': 'make_' + typ,
                    'parameters': [], 'returns': typ, 'entry': uid(base), 'nodes': nodes})
            vector_source, _ = self.compile(doc)
            (tmp / 'vectors.waka').write_text(vector_source)
            result = subprocess.run([str(fude), 'build', str(tmp / 'vectors.waka'), '--root', str(tmp),
                '--root', str(digest.parent), '--sage-digest', digest.name, '-o', str(tmp / 'vectors.wak'),
                '--format=json'], capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())


if __name__ == '__main__':
    unittest.main()
