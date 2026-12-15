#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""M36 typed gameplay graphs -> deterministic Waka source and node source map.

No editor, VM, filesystem imports, or arbitrary source snippets in graph assets.
The generated module uses the same versioned host catalog as text scripts.
"""
import argparse
import hashlib
import heapq
import json
import math
from pathlib import Path
import re
import subprocess
import sys

from sage_bindings import read_json

VERSION = 1
MAX_FUNCTIONS = 64
MAX_NODES = 1024
MAX_PINS = 8192
SCALARS = {'number', 'boolean', 'string', 'f32', 'i32', 'u32', 'u64'}
RECORDS = {t: [{'name': f, 'type': 'number'} for f in fields] for t, fields in
           {'vec2': 'xy', 'vec3': 'xyz', 'vec4': 'xyzw', 'quat': 'xyzw'}.items()}
RESERVED = set('and break continue do else elseif end export false for function if in local nil not or repeat return then true type until while component var const try fail race sync defer'.split())


class GraphError(ValueError):
    def __init__(self, code, message, function=None, node=None, pin=None):
        super().__init__(message)
        self.diagnostic = dict(code=code, message=message, function=function, node=node, pin=pin)


def require(condition, message, **location):
    if not condition:
        raise GraphError('G3601', message, **location)


def keys(obj, allowed, **location):
    require(isinstance(obj, dict) and not set(obj) - set(allowed),
            'unknown fields or invalid object; allowed: ' + ', '.join(sorted(allowed)), **location)


def identity(value):
    require(isinstance(value, str) and bool(re.fullmatch('[0-9a-f]{32}', value)) and value != '0' * 32,
            'expected a nonzero, lowercase 32-hex persistent identity')
    return value


def name(value):
    require(isinstance(value, str) and bool(re.fullmatch('[A-Za-z_][A-Za-z_0-9]{0,63}', value))
            and value not in RESERVED, 'invalid function/parameter name')
    return value


def typename(spec):
    return spec['type'] + ('?' if spec.get('nullable') else '')


def lua_type(value):
    base = value.rstrip('?')
    suffix = '?' if value.endswith('?') else ''
    if base in {'f32', 'i32', 'u32', 'u64'}:
        return 'number' + suffix
    if base in {'number', 'boolean', 'string'}:
        return base + suffix
    if base in RECORDS:
        shape = '{' + ', '.join(f['name'] + ': number' for f in RECORDS[base]) + '}'
        return '(' + shape + ')?' if suffix else shape
    return 'sage.' + base + suffix


def assignable(actual, expected):
    return actual == expected or (expected.endswith('?') and actual == expected[:-1]) or (actual == 'u32' and expected == 'number')


def literal(value, typ, **loc):
    if typ.endswith('?') and value is None:
        return 'nil'
    base = typ.rstrip('?')
    require(base in SCALARS, 'literal requires a scalar type (or a nullable nil)', **loc)
    if base == 'string':
        require(isinstance(value, str) and len(value.encode('utf-8')) <= 65536 and '\0' not in value,
                'string literal must be <=64 KiB and contain no NUL', **loc)
        # JSON \u escapes are not Lua escapes. Encode UTF-8 bytes with decimal
        # escapes, which are unambiguous even when followed by a digit.
        return '"' + ''.join(chr(b) if 32 <= b < 127 and b not in (34, 92)
                             else '\\%03d' % b for b in value.encode('utf-8')) + '"'
    if base == 'boolean':
        require(type(value) is bool, 'boolean literal required', **loc)
        return 'true' if value else 'false'
    require(type(value) in (int, float) and math.isfinite(value), 'finite numeric literal required', **loc)
    if base in {'i32', 'u32', 'u64'}:
        maximum = 0x7fffffff if base == 'i32' else (0xffffffff if base == 'u32' else (1 << 53) - 1)
        require(type(value) is int and (-0x80000000 if base == 'i32' else 0) <= value <= maximum,
                'integer literal outside exact runtime range', **loc)
    if base == 'f32':
        require(abs(value) <= 3.4028234663852886e38, 'f32 literal outside finite runtime range', **loc)
    return repr(value)


def compile_graph(document, contract):
    keys(document, {'version', 'domain', 'id', 'entry', 'functions'})
    require(type(document.get('version')) is int and document['version'] == VERSION,
            'unsupported graph version; explicit migration required')
    require(document.get('domain') == 'gameplay', 'only gameplay execution semantics are implemented')
    graph_id = identity(document.get('id'))
    require(contract.get('contract_version') == 1, 'unsupported host contract version')
    entries = {e['qualified_name']: e for e in contract['entries']}
    bindings = {n: e for n, e in entries.items() if e['kind'] == 'function'}
    records = dict(RECORDS)
    for entry in entries.values():
        if entry['kind'] == 'type' and entry['type_kind'] == 'struct':
            records[entry['qualified_name'].rsplit('.', 1)[1]] = entry['fields']
    referenced = {p['type'] for b in bindings.values() for p in b['parameters']}
    referenced.update(b['returns']['type'] for b in bindings.values())
    supported = SCALARS | set(records) | (referenced - {'void'})

    def valid_type(typ, allow_void=False):
        require(isinstance(typ, str) and (typ.rstrip('?') in supported or (allow_void and typ == 'void')),
                'unsupported pin type: ' + str(typ))
        return typ

    functions = document.get('functions')
    require(isinstance(functions, list) and 0 < len(functions) <= MAX_FUNCTIONS, 'requires 1..64 functions')
    used = {graph_id}

    def claim(value):
        ident = identity(value)
        require(ident not in used, 'duplicate persistent identity: ' + ident)
        used.add(ident)
        require(len(used) <= MAX_PINS + MAX_NODES + MAX_FUNCTIONS + 1, 'graph identity limit exceeded')
        return ident

    funcs, fn_names, node_count, pin_count = {}, set(), 0, 0
    for fn in functions:
        keys(fn, {'id', 'name', 'parameters', 'returns', 'entry', 'nodes'})
        fid = claim(fn.get('id'))
        fname = name(fn.get('name'))
        require(fname not in fn_names, 'duplicate function name: ' + fname, function=fid)
        fn_names.add(fname)
        params = fn.get('parameters', [])
        require(isinstance(params, list) and len(params) <= 16, 'at most 16 parameters', function=fid)
        pnames, pins = set(), {}
        for param in params:
            keys(param, {'id', 'name', 'type'}, function=fid)
            pid = claim(param.get('id'))
            pname = name(param.get('name'))
            require(pname not in pnames, 'duplicate parameter name', function=fid, pin=pid)
            pnames.add(pname)
            pins[pid] = (valid_type(param.get('type')), None)
        nodes = fn.get('nodes')
        require(isinstance(nodes, list) and len(nodes) > 0, 'function requires nodes', function=fid)
        nmap = {}
        for node in nodes:
            require(isinstance(node, dict), 'invalid node', function=fid)
            nid = claim(node.get('id'))
            nmap[nid] = node
            if 'out' in node:
                claim(node['out'])
        node_count += len(nodes)
        pin_count += len(params) + sum('out' in n for n in nodes)
        require(node_count <= MAX_NODES and pin_count <= MAX_PINS, 'graph node/pin capacity exceeded')
        funcs[fid] = dict(source=fn, name=fname, params=params, returns=valid_type(fn.get('returns', 'void'), True),
                          nodes=nmap, pins=pins, calls=set(), effects=set())
    entry = identity(document.get('entry'))
    require(entry in funcs, 'missing graph entry function')
    require(not funcs[entry]['params'], 'spawn entry must have no parameters', function=entry)

    # Acyclic execution edges and dominance ensure a pin has a value on EVERY
    # path to its consumer, including reconverging branches.
    for fid, info in funcs.items():
        nodes = info['nodes']
        root = identity(info['source'].get('entry'))
        require(root in nodes, 'missing function entry node', function=fid)
        predecessors = {nid: set() for nid in nodes}
        successors = {}
        for nid, node in nodes.items():
            loc = dict(function=fid, node=nid)
            op = node.get('op')
            extra = {'literal': {'type', 'value'}, 'call': {'binding'}, 'invoke': {'function'},
                     'compare': {'operator'}, 'record': {'type'}, 'field': {'field'},
                     'is_set': set(), 'assert_set': set(), 'branch': {'then', 'else'}, 'return': set()}
            require(op in extra, 'unknown node operation', **loc)
            allowed = {'id', 'op', 'inputs'} | extra[op]
            if op not in {'branch', 'return'}:
                allowed |= {'out', 'next'}
            keys(node, allowed, **loc)
            edges = [node.get('then'), node.get('else')] if op == 'branch' else ([] if op == 'return' else [node.get('next')])
            for target in edges:
                require(isinstance(target, str) and target in nodes, 'missing execution target', **loc)
                predecessors[target].add(nid)
            successors[nid] = set(edges)
        require(not predecessors[root], 'entry node cannot have predecessors', function=fid, node=root)
        degrees = {nid: len(ps) for nid, ps in predecessors.items()}
        ready = [nid for nid, degree in degrees.items() if degree == 0]
        heapq.heapify(ready)
        order = []
        while ready:
            nid = heapq.heappop(ready)
            order.append(nid)
            for target in sorted(successors[nid]):
                degrees[target] -= 1
                if not degrees[target]:
                    heapq.heappush(ready, target)
        require(len(order) == len(nodes), 'cyclic execution graph', function=fid)
        reachable = {root}
        dominators = {}
        for nid in order:
            loc = dict(function=fid, node=nid)
            require(nid in reachable, 'unreachable node', **loc)
            reachable.update(successors[nid])
            pred = predecessors[nid]
            dominators[nid] = ({nid} | set.intersection(*(dominators[p] for p in pred))) if pred else {nid}
            node = nodes[nid]
            inputs = node.get('inputs', [])
            require(isinstance(inputs, list) and len(inputs) <= 16, 'invalid input pin list', **loc)
            types = []
            for pin in inputs:
                require(isinstance(pin, str) and pin in info['pins'], 'missing input pin', pin=str(pin), **loc)
                typ, producer = info['pins'][pin]
                require(producer is None or producer in dominators[nid] - {nid},
                        'input does not dominate consumer on every path', pin=pin, **loc)
                types.append(typ)
            expected, result = [], 'void'
            op = node['op']
            if op == 'literal':
                result = valid_type(node.get('type'))
                literal(node.get('value'), result, **loc)
            elif op in {'call', 'invoke'}:
                if op == 'call':
                    binding = node.get('binding')
                    require(isinstance(binding, str) and binding in bindings, 'unknown host binding', **loc)
                    desc = bindings[binding]
                    expected = [typename(p) for p in desc['parameters']]
                    result = typename(desc['returns'])
                    info['effects'].add(desc['effect'])
                else:
                    callee = node.get('function')
                    require(isinstance(callee, str) and callee in funcs, 'missing subgraph function', **loc)
                    info['calls'].add(callee)
                    expected = [p['type'] for p in funcs[callee]['params']]
                    result = funcs[callee]['returns']
            elif op == 'compare':
                require(node.get('operator') in {'==', '~=', '<', '<=', '>', '>='}, 'unknown comparison', **loc)
                require(len(types) == 2 and types[0] == types[1], 'comparison needs two equal pin types', **loc)
                if node['operator'] not in {'==', '~='}:
                    require(types[0] in {'number', 'f32', 'i32', 'u32', 'u64', 'string'}, 'ordered comparison requires scalar inputs', **loc)
                expected, result = types, 'boolean'
            elif op == 'record':
                result = node.get('type')
                require(isinstance(result, str) and result in records, 'unknown record type', **loc)
                expected = [f['type'] for f in records[result]]
            elif op == 'field':
                require(len(types) == 1 and types[0] in records, 'field requires a non-null record', **loc)
                fields = {f['name']: f['type'] for f in records[types[0]]}
                require(isinstance(node.get('field'), str) and node['field'] in fields, 'unknown record field', **loc)
                expected, result = types, fields[node['field']]
            elif op in {'is_set', 'assert_set'}:
                require(len(types) == 1 and types[0].endswith('?'), 'operation requires a nullable input', **loc)
                expected, result = types, ('boolean' if op == 'is_set' else types[0][:-1])
            elif op == 'branch':
                expected = ['boolean']
            elif op == 'return':
                expected = [] if info['returns'] == 'void' else [info['returns']]
            require(len(types) == len(expected) and all(assignable(a, b) for a, b in zip(types, expected)),
                    f'pin type/arity mismatch: expected {expected}, got {types}', **loc)
            require(('out' in node) == (result != 'void'), 'value node requires exactly one output; void node has none', **loc)
            if result != 'void':
                valid_type(result)
                info['pins'][node['out']] = (result, nid)
        info['order'] = order

    # Call graph is also acyclic. Callee-first order fixes both declarations and
    # effect propagation; no implicit recursion or domain-dependent execution.
    pending, fn_order = set(funcs), []
    while pending:
        ready = sorted(fid for fid in pending if not (funcs[fid]['calls'] & pending))
        require(bool(ready), 'recursive/cyclic subgraph calls')
        for fid in ready:
            for callee in funcs[fid]['calls']:
                funcs[fid]['effects'].update(funcs[callee]['effects'])
            fn_order.append(fid)
            pending.remove(fid)

    lines, locations = [], []

    def emit(text, fid=None, nid=None, pin=None):
        lines.append(text)
        if fid:
            locations.append(dict(line=len(lines), function=fid, node=nid, pin=pin))

    emit('--!strict')
    emit('-- Generated by sage_graph.py v1. Stable identities are retained in the source map.')
    emit('local sage = require("@sage")')
    emit('local M = {}')
    for fid in fn_order:
        info = funcs[fid]
        if 'suspends' in info['effects']:
            emit('@suspends', fid)
        elif info['effects'] & {'write', 'deferred'}:
            emit('@transacts', fid)
        params = ', '.join('p_' + p['id'] + ': ' + lua_type(p['type']) for p in info['params'])
        ret = '()' if info['returns'] == 'void' else lua_type(info['returns'])
        emit(f'local function f_{fid}({params}): {ret}', fid)
        for pin, (typ, producer) in sorted(info['pins'].items()):
            if producer is not None:
                emit(f'    local p_{pin}: {lua_type(typ)}', fid, producer, pin)
        # Control state is an integer, never an eval'ed source fragment.
        labels = {nid: i + 1 for i, nid in enumerate(sorted(info['nodes']))}
        emit(f'    local node = {labels[info["source"]["entry"]]}', fid)
        emit('    while true do', fid)
        for i, nid in enumerate(sorted(info['nodes'])):
            n = info['nodes'][nid]
            emit(f'        {"if" if i == 0 else "elseif"} node == {labels[nid]} then -- node:{nid}', fid, nid)
            args = ['p_' + p for p in n.get('inputs', [])]
            op = n['op']
            expr = None
            if op == 'literal':
                expr = literal(n.get('value'), n['type'])
            elif op == 'call':
                expr = n['binding'] + '(' + ', '.join(args) + ')'
            elif op == 'invoke':
                expr = 'f_' + n['function'] + '(' + ', '.join(args) + ')'
            elif op == 'compare':
                expr = f'{args[0]} {n["operator"]} {args[1]}'
            elif op == 'record':
                expr = '{' + ', '.join(f['name'] + ' = ' + a for f, a in zip(records[n['type']], args)) + '}'
            elif op == 'field':
                expr = args[0] + '.' + n['field']
            elif op == 'is_set':
                expr = args[0] + ' ~= nil'
            elif op == 'assert_set':
                emit(f'            assert({args[0]} ~= nil, "graph node {nid}: null pin")', fid, nid, n['inputs'][0])
                expr = f'({args[0]} :: {lua_type(info["pins"][n["out"]][0])})'
            if expr is not None:
                emit('            ' + ('p_' + n['out'] + ' = ' if 'out' in n else '') + expr, fid, nid, n.get('out'))
            if op == 'branch':
                emit(f'            if {args[0]} then node = {labels[n["then"]]} else node = {labels[n["else"]]} end', fid, nid)
            elif op == 'return':
                emit('            return' + (' ' + args[0] if args else ''), fid, nid)
            else:
                emit(f'            node = {labels[n["next"]]}', fid, nid)
        emit('        end', fid)
        emit('    end', fid)
        emit('end', fid)
        emit(f'M.{info["name"]} = f_{fid}', fid)
    emit('return M')
    source = '\n'.join(lines) + '\n'
    source_map = dict(version=1, graph=graph_id, graph_sha256=hashlib.sha256(
        json.dumps(document, sort_keys=True, separators=(',', ':'), ensure_ascii=True).encode()).hexdigest(),
        contract_digest_sha256=contract['digest_sha256'],
        source_sha256=hashlib.sha256(source.encode()).hexdigest(), entry=funcs[entry]['name'],
        locations=locations, functions=[dict(id=fid, name=funcs[fid]['name'],
                                           effects=sorted(funcs[fid]['effects'])) for fid in fn_order])
    return source, source_map


def map_line(source_map, line):
    require(type(line) is int and line > 0, 'source line must be positive')
    return next((p for p in source_map['locations'] if p['line'] == line), None)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('graph', type=Path)
    parser.add_argument('--contract', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--map', required=True, type=Path)
    parser.add_argument('--fude', type=Path)
    parser.add_argument('--sage-digest', type=Path)
    parser.add_argument('--container', type=Path)
    args = parser.parse_args()
    try:
        require(args.graph.stat().st_size <= 4 * 1024 * 1024, 'graph document exceeds 4 MiB')
        source, source_map = compile_graph(read_json(args.graph), read_json(args.contract))
        outputs = [args.output, args.map] + ([args.container] if args.container else [])
        inputs = [args.graph, args.contract] + ([args.sage_digest] if args.sage_digest else [])
        require(len({p.resolve() for p in outputs + inputs}) == len(outputs + inputs),
                'output paths must be distinct and must not replace inputs')
        if args.container:
            require(args.fude and args.sage_digest, '--container requires --fude and --sage-digest')
            require(hashlib.sha256(args.sage_digest.read_bytes()).hexdigest() == source_map['contract_digest_sha256'],
                    'host contract and compiler digest differ')
        for path in outputs:
            path.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(source, encoding='utf-8')
        args.map.write_text(json.dumps(source_map, indent=2) + '\n', encoding='utf-8')
        if args.container:
            result = subprocess.run([str(args.fude.resolve()), 'build', str(args.output.resolve()),
                                     '--root', str(args.output.parent.resolve()),
                                     '--root', str(args.sage_digest.parent.resolve()), '--sage-digest', args.sage_digest.name,
                                     '--format=json', '-o', str(args.container.resolve())],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
            if result.returncode:
                detail = result.stdout.decode(errors='replace') + result.stderr.decode(errors='replace')
                location = {}
                try:
                    diagnostic = json.loads(result.stdout)['diagnostics'][0]
                    line = diagnostic['span']['start']['line']
                    mapped = map_line(source_map, line)
                    if mapped:
                        location = {k: mapped[k] for k in ('function', 'node', 'pin')}
                except (ValueError, KeyError, IndexError, TypeError):
                    pass
                raise GraphError('G3602', 'fude rejected generated source: ' + detail, **location)
        return 0
    except GraphError as error:
        print(json.dumps({'version': 1, 'diagnostics': [error.diagnostic]}), file=sys.stderr)
    except (OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError, subprocess.TimeoutExpired) as error:
        print(json.dumps({'version': 1, 'diagnostics': [{'code': 'G3600', 'message': str(error)}]}), file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
