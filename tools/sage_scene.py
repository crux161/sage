#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""M35 deterministic prefab/variant compiler. Authoring JSON -> SAGEWRL1.

Stable targets are (instance-ID route, entity ID, component ID, field ID).
Layers apply base -> local definitions -> nested-instance edits -> variant edits.
Deleting an edited target is a conflict, never an implicit dropped override.
"""
import argparse
import copy
import hashlib
import json
import math
from pathlib import Path
import re
import struct
import sys
import zlib

BUILTIN_HI = 0x5341474553434e31
BUILTINS = {'transform': 1, 'meta': 2, 'position': 11, 'rotation': 12, 'scale': 13, 'parent': 21, 'label': 22}
TYPES = {'u32': 1, 'i32': 2, 'f32': 3, 'u64': 5, 'bool': 6, 'i64': 7, 'f64': 8,
         'vec2': 9, 'vec3': 10, 'vec4': 11, 'quat': 12, 'rgb': 13, 'rgba': 14,
         'enum': 15, 'flags': 16, 'guid': 17, 'asset': 18, 'text': 1000, 'ref': 1001}
ZERO = '0' * 32


class SceneError(ValueError):
    pass


def ident(value, nullable=False):
    if isinstance(value, str) and value in BUILTINS:
        return f'{BUILTIN_HI:016x}{BUILTINS[value]:016x}'
    if not isinstance(value, str) or not re.fullmatch('[0-9a-f]{32}', value) or (value == ZERO and not nullable):
        raise SceneError(f'expected persistent 32-hex identity, got {value!r}')
    return value


def guid_bytes(value):
    n = int(ident(value, True), 16)
    return struct.pack('<QQ', n & ((1 << 64) - 1), n >> 64)


def keys(obj, allowed):
    if not isinstance(obj, dict) or set(obj) - set(allowed):
        raise SceneError('unknown fields or invalid object; expected ' + ', '.join(sorted(allowed)))


def selector(value):
    keys(value, {'path', 'entity'})
    path = value.get('path', [])
    if not isinstance(path, list):
        raise SceneError('instance path must be a list of persistent IDs')
    return tuple(ident(p) for p in path), ident(value.get('entity'))


def target_id(target):
    route, entity = target
    if not route:
        return entity
    data = b'SAGE-PREFAB-ENTITY-v1\0' + b''.join(bytes.fromhex(p) for p in route + (entity,))
    return hashlib.sha256(data).digest()[:16].hex()


def encode_value(type_name, value, entities):
    if type_name not in TYPES:
        raise SceneError('unknown field type: ' + str(type_name))
    t = TYPES[type_name]
    try:
        if t in (1, 2, 5, 7, 15, 16):
            if type(value) is not int:
                raise SceneError('integer field requires an integer')
            data = struct.pack({1: '<I', 2: '<i', 5: '<Q', 7: '<q', 15: '<I', 16: '<I'}[t], value)
        elif t == 6:
            if type(value) is not bool:
                raise SceneError('boolean field requires true/false')
            data = struct.pack('<I', value)
        elif t in (3, 8):
            if type(value) not in (int, float) or not math.isfinite(value):
                raise SceneError('finite numeric field required')
            data = struct.pack('<f' if t == 3 else '<d', value)
        elif 9 <= t <= 14:
            count = {9: 2, 10: 3, 11: 4, 12: 4, 13: 3, 14: 4}[t]
            if not isinstance(value, list) or len(value) != count or any(type(v) not in (int, float) or not math.isfinite(v) for v in value):
                raise SceneError('invalid finite vector/quaternion')
            if t == 12 and sum(v*v for v in value) < 1e-12:
                raise SceneError('zero quaternion')
            data = struct.pack('<' + 'f' * count, *value)
        elif t in (17, 18):
            if isinstance(value, dict):
                target = selector(value)
                if target not in entities:
                    raise SceneError('missing parent/entity target: ' + str(target))
                value = target_id(target)
            data = guid_bytes(value)
        elif t == 1000:
            if not isinstance(value, str) or '\0' in value:
                raise SceneError('text must not contain NUL')
            data = value.encode('utf-8') + b'\0'
        else:
            keys(value, {'world', 'entity', 'path'})
            world = ident(value.get('world', ZERO), True)
            if world != ZERO:
                if value.get('path'):
                    raise SceneError('external reference needs a compiled entity ID, not a local path')
                entity = ident(value.get('entity'), True)
            elif value.get('entity') == ZERO and not value.get('path'):
                entity = ZERO
            else:
                target = selector({k: v for k, v in value.items() if k != 'world'})
                if target not in entities:
                    raise SceneError('missing local reference: ' + str(target))
                entity = target_id(target)
            data = guid_bytes(world) + guid_bytes(entity)
    except (struct.error, OverflowError) as exc:
        raise SceneError('field value exceeds its wire type') from exc
    if len(data) > 64:
        raise SceneError('inline field exceeds 64 bytes')
    if t in (3, 8) and not math.isfinite(struct.unpack('<f' if t == 3 else '<d', data)[0]):
        raise SceneError('numeric conversion overflow')
    if 9 <= t <= 14 and any(not math.isfinite(v) for v in struct.unpack('<' + 'f' * (len(data)//4), data)):
        raise SceneError('vector conversion overflow')
    return t, data


class Compiler:
    def __init__(self, library, max_entities=8192):
        keys(library, {'version', 'prefabs'})
        if library.get('version') != 1 or not isinstance(library.get('prefabs'), list):
            raise SceneError('unsupported prefab library')
        self.assets = {}
        self.max_entities = max_entities
        for prefab in library['prefabs']:
            keys(prefab, {'id', 'base', 'entities', 'instances', 'overrides'})
            name = ident(prefab.get('id'))
            if name in self.assets:
                raise SceneError('duplicate prefab: ' + name)
            self.assets[name] = prefab

    def apply(self, entities, patches):
        if not isinstance(patches, list):
            raise SceneError('overrides must be a list')
        seen = set()
        for patch in patches:
            keys(patch, {'path', 'entity', 'component', 'field', 'type', 'value', 'op'})
            target = selector({k: v for k, v in patch.items() if k in {'path', 'entity'}})
            if target not in entities:
                raise SceneError('override target removed or missing: ' + str(target))
            op = patch.get('op', 'set')
            c = ident(patch['component']) if 'component' in patch else ZERO
            f = ident(patch['field']) if 'field' in patch else ZERO
            key = (target, c, f)
            if key in seen:
                raise SceneError('duplicate override in one layer: ' + str(key))
            seen.add(key)
            if op == 'delete_entity':
                if c != ZERO or f != ZERO:
                    raise SceneError('entity deletion has no field target')
                del entities[target]
            elif op == 'delete_component':
                if c not in entities[target] or f != ZERO or c == ident('meta'):
                    raise SceneError('invalid component deletion')
                del entities[target][c]
            elif op == 'set':
                if c not in entities[target] or f not in entities[target][c]['fields']:
                    raise SceneError('override field removed or missing: ' + str(key))
                old = entities[target][c]['fields'][f]
                if old['type'] != patch.get('type'):
                    raise SceneError('override type changed; migrate the authoring asset')
                entities[target][c]['fields'][f] = {'type': patch['type'], 'value': copy.deepcopy(patch['value'])}
            else:
                raise SceneError('unknown override operation: ' + str(op))

    def prefix(self, entities, instance):
        result = {}
        for (route, entity), components in entities.items():
            components = copy.deepcopy(components)
            for component in components.values():
                for field in component['fields'].values():
                    value = field['value']
                    if isinstance(value, dict) and field['type'] in {'guid', 'ref'} and value.get('world', ZERO) == ZERO:
                        value['path'] = [instance] + value.get('path', [])
            result[((instance,) + route, entity)] = components
        return result

    def expand(self, name, stack=()):
        name = ident(name)
        if name in stack or len(stack) >= 64:
            raise SceneError('prefab dependency cycle/depth: ' + name)
        if name not in self.assets:
            raise SceneError('missing prefab: ' + name)
        prefab = self.assets[name]
        entities = self.expand(prefab['base'], stack + (name,)) if prefab.get('base') else {}
        for entity in prefab.get('entities', []):
            keys(entity, {'id', 'components', 'label', 'parent'})
            target = ((), ident(entity.get('id')))
            if target in entities:
                raise SceneError('entity redefinition; use stable field overrides')
            components = {ident('meta'): {'version': 1, 'fields': {
                ident('label'): {'type': 'text', 'value': entity.get('label', '')},
                ident('parent'): {'type': 'guid', 'value': entity.get('parent', ZERO)}}}}
            for component in entity.get('components', []):
                keys(component, {'id', 'version', 'fields'})
                c = ident(component.get('id'))
                version = component.get('version', 1)
                if c in components or type(version) is not int or not 1 <= version <= 0xffffffff:
                    raise SceneError('duplicate component or invalid version')
                fields = {}
                for field in component.get('fields', []):
                    keys(field, {'id', 'type', 'value'})
                    f = ident(field.get('id'))
                    if f in fields:
                        raise SceneError('duplicate field')
                    if field.get('type') not in {'ref', 'guid'} or not isinstance(field.get('value'), dict):
                        encode_value(field.get('type'), field.get('value'), {})
                    fields[f] = {'type': field.get('type'), 'value': copy.deepcopy(field.get('value'))}
                components[c] = {'version': version, 'fields': fields}
            entities[target] = components
            if len(entities) > self.max_entities:
                raise SceneError("expanded entity quota exceeded")
        instances = set()
        for instance in prefab.get('instances', []):
            keys(instance, {'id', 'prefab', 'overrides', 'parent'})
            i = ident(instance.get('id'))
            if i in instances:
                raise SceneError('duplicate instance identity')
            instances.add(i)
            child = self.expand(instance.get('prefab'), stack + (name,))
            self.apply(child, instance.get('overrides', []))
            child = self.prefix(child, i)
            if 'parent' in instance:
                mount = instance['parent']
                selector(mount)
                for components in child.values():
                    parent = components[ident('meta')]['fields'][ident('parent')]
                    if parent['value'] == ZERO:
                        parent['value'] = copy.deepcopy(mount)
            if set(entities) & set(child):
                raise SceneError('nested instance identity collision')
            entities.update(child)
            if len(entities) > self.max_entities:
                raise SceneError('expanded entity quota exceeded')
        self.apply(entities, prefab.get('overrides', []))
        if len(entities) > self.max_entities:
            raise SceneError('expanded entity quota exceeded')
        return entities


def compile_library(library, root, asset_id=None, max_records=16384):
    entities = Compiler(library).expand(root)
    parents = {}
    for target, components in entities.items():
        parent = components[ident('meta')]['fields'][ident('parent')]['value']
        if parent != ZERO:
            if not isinstance(parent, dict):
                raise SceneError('non-null parents require an entity/path selector')
            parent_target = selector(parent)
            if parent_target not in entities:
                raise SceneError('missing parent target')
            parents[target] = parent_target
        transform = components.get(ident('transform'))
        if transform:
            expected = {ident('position'): 'vec3', ident('rotation'): 'quat', ident('scale'): 'vec3'}
            if transform['version'] != 1 or any(f not in expected or data['type'] != expected[f] for f, data in transform['fields'].items()):
                raise SceneError('invalid builtin transform schema')
    done = set()
    for target in parents:
        chain = set()
        while target in parents and target not in done:
            if target in chain:
                raise SceneError('entity parent cycle')
            chain.add(target)
            target = parents[target]
        done.update(chain)
    records = []
    actor_ids = set()
    for target in sorted(entities):
        eid = target_id(target)
        if eid in actor_ids:
            raise SceneError('compiled entity identity collision')
        actor_ids.add(eid)
        records.append((eid, ZERO, ZERO, 0, b''))
        for c, component in sorted(entities[target].items()):
            records.append((eid, c, ZERO, 0, struct.pack('<I', component['version'])))
            for f, field in sorted(component['fields'].items()):
                t, data = encode_value(field['type'], field['value'], entities)
                records.append((eid, c, f, t, data))
    if len(records) > max_records:
        raise SceneError('cooked record quota exceeded')
    records.sort(key=lambda r: r[:3])
    body = bytearray()
    for entity, c, f, t, value in records:
        body += guid_bytes(entity) + guid_bytes(c) + guid_bytes(f) + struct.pack('<II', t, len(value)) + value.ljust(64, b'\0') + b'\0' * 8
    header = bytearray(64)
    struct.pack_into('<8sIIQII', header, 0, b'SAGEWRL1', 1, len(records), 64 + len(body), zlib.crc32(body), 1)
    header[32:48] = guid_bytes(asset_id or root)
    struct.pack_into('<I', header, 48, zlib.crc32(header[:48]))
    mapping = [{'path': list(route), 'source_entity': e, 'entity': target_id((route, e))} for route, e in sorted(entities)]
    return bytes(header + body), mapping


def read_library(path):
    def unique(pairs):
        out = {}
        for k, v in pairs:
            if k in out:
                raise SceneError('duplicate JSON key: ' + k)
            out[k] = v
        return out
    return json.loads(Path(path).read_text(encoding='utf-8'), object_pairs_hook=unique,
                      parse_constant=lambda v: (_ for _ in ()).throw(SceneError('nonfinite JSON: ' + v)))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('library', type=Path)
    p.add_argument('--root', required=True)
    p.add_argument('--asset-id')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--index', type=Path)
    args = p.parse_args()
    try:
        data, mapping = compile_library(read_library(args.library), args.root, args.asset_id)
        from sage_build import atomic_write, canonical
        if args.output.resolve() == args.library.resolve() or (args.index and args.index.resolve() in {args.library.resolve(), args.output.resolve()}):
            raise SceneError('outputs must differ from inputs and each other')
        atomic_write(args.output, data)
        if args.index:
            atomic_write(args.index, canonical(mapping))
        return 0
    except (ValueError, OSError, TypeError, KeyError) as exc:
        print('sage_scene: ' + str(exc), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
