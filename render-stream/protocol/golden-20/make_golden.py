#!/usr/bin/env python3
"""Independent GOM1 bodies and /20 variant/resource vectors; never rewrites older suites."""
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('golden19', HERE.parent / 'golden-19/make_golden.py')
g19 = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = g19
spec.loader.exec_module(g19)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def header(w=16, h=16, cell=2, flags=0):
    return b'GOM1\r\n\x1a\n' + struct.pack('<IIBB', w, h, cell, flags)


def write(name, data):
    p = HERE / name
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data)
    return dict(file=name, sha256=sha(data))


def recording(version=20, opacity=True, carry=None, mutate=None, release=False, hint=False, hint_bad=False):
    source = (HERE.parent / 'golden-19/full.rs19').read_bytes()
    records = g19.g16.records(source, source[:8])
    session, sb = g19.unpack(records[0])
    session['protocol'] = f'render-stream/{version}'
    tx, tb = g19.unpack(records[1])
    ref = dict(hash=sha(header(flags=1)), payload_bytes=18)
    variant = dict(encoding='block', hash='11'*32, payload_bytes=200, format='DXT5', params=None)
    if opacity:
        variant['opacity'] = ref
    tx['textures'][0]['variants'] = [variant]
    if mutate:
        mutate(variant, tx)
    body = [g19.pack(session, sb)]
    if hint:
        texture = tx['textures'][0]
        hinted = copy.deepcopy(variant)
        if hint_bad:
            hinted['opacity']['hash'] = '33'*32
        meta = dict(type='resource_hint', hash=texture['hash'], kind='texture',
                    format=texture['format'], source_format=texture['source_format'],
                    width=texture['width'], height=texture['height'], mipmaps=texture['mipmaps'],
                    payload_bytes=texture['payload_bytes'], variants=[hinted], path=None,
                    cause='warm', priority=0, blocks=[])
        body.append(g19.pack(meta))
    if carry is not None:
        meta = dict(type='resource', hash=ref['hash'], bytes=len(carry),
                    blocks=[dict(name='payload', type='u8', count=len(carry))])
        body.append(g19.pack(meta, [carry]))
    body.append(g19.pack(tx, tb))
    if release:
        tx2 = copy.deepcopy(tx)
        tx2['seq'] = tx2['frame'] = 2
        tx2['textures'][0]['version'] += 1
        tx2['textures'][0]['variants'] = []
        body.append(g19.pack(tx2, tb))
    end, eb = g19.unpack(g19.g16.end_record(body, 2 if release else 1, 2 if release else 1))
    end['stats']['resource_records'] = int(carry is not None)
    end['stats']['resource_bytes'] = len(carry) if carry is not None else 0
    return (b'GRSK' if version == 20 else b'GRSJ') + b'\r\n\x1a\n' + b''.join(body) + g19.pack(end, eb)


def main():
    index = dict(schema='render-stream-20-golden-index/1', protocol='render-stream/20',
                 valid=[], invalid=[], opacity_payloads=[], payload_invalid=[])
    good = header(flags=1)
    mixed = header() + b'\x03' + b'\x01' + b'\x00'*7
    for name, data, fields in [
        ('opaque', good, dict(width=16, height=16, cell_log2=2, flags=1)),
        ('zero', header(flags=2), dict(width=16, height=16, cell_log2=2, flags=2)),
        ('mixed', mixed, dict(width=16, height=16, cell_log2=2, flags=0)),
        ('classes', header(97, 1) + b'\xc9' + b'\x01' + b'\x00'*7,
         dict(width=97, height=1, cell_log2=2, flags=0)),
    ]:
        index['opacity_payloads'].append(write(f'payloads/{name}.gom1', data) | fields)
    for cell in range(4):
        data = header(3, 5, cell) + b'\x03' + b'\x01' + bytes(((32 >> cell)**2)//8-1)
        index['opacity_payloads'].append(write(f'payloads/cell{cell}.gom1', data)
            | dict(width=3, height=5, cell_log2=cell, flags=0))
    bad = [
        ('magic', b'BADMAGIC' + good[8:], 'opacity-magic'),
        ('short-magic', good[:6] + b'\0', 'opacity-magic'),
        ('header', good[:17], 'opacity-length'),
        ('width', header(w=0), 'opacity-dimensions'),
        ('height', header(h=0), 'opacity-dimensions'),
        ('cell', header(cell=4), 'opacity-cell'),
        ('flags-both', header(flags=3), 'opacity-flags'),
        ('flags-unknown', header(flags=4), 'opacity-flags'),
        ('whole-tail', good + b'\0', 'opacity-length'),
        ('table', header(), 'opacity-length'),
        ('mask-short', mixed[:-1], 'opacity-length'),
        ('mask-tail', mixed + b'\0', 'opacity-length'),
        ('class-padding', header() + b'\x04', 'opacity-padding'),
        ('cell-padding', header(1, 1) + b'\x03\x02' + b'\0'*7, 'opacity-padding'),
        ('huge-table', header(0xffffffff, 0xffffffff), 'opacity-length'),
    ]
    for name, data, error in bad:
        index['payload_invalid'].append(write(f'invalid/{name}.gom1', data) | dict(error=error))
    for name, kwargs in [
        ('without-opacity', dict(opacity=False)),
        ('with-opacity', {}),
        ('inline-opacity', dict(carry=good)),
        ('release-opacity', dict(carry=good, release=True)),
        ('hint-opacity', dict(hint=True)),
    ]:
        index['valid'].append(write(f'{name}.rs20', recording(**kwargs)))
    invalid = [
        ('opacity-at-19', dict(version=19), 'meta-schema', 19),
        ('hint-at-19', dict(version=19, hint=True), 'meta-schema', 19),
        ('hint-mismatch', dict(hint=True, hint_bad=True), 'hint-meta', 20),
        ('non-block', dict(mutate=lambda v,t: v.update(encoding='uastc')), 'meta-schema', 20),
        ('null-opacity', dict(mutate=lambda v,t: v.update(opacity=None)), 'meta-schema', 20),
        ('bad-hash', dict(mutate=lambda v,t: v['opacity'].update(hash='A'*64)), 'meta-schema', 20),
        ('zero-bytes', dict(mutate=lambda v,t: v['opacity'].update(payload_bytes=0)), 'meta-schema', 20),
        ('wrong-order', dict(mutate=lambda v,t: v.update(opacity=dict(payload_bytes=18,hash='22'*32))), 'meta-schema', 20),
        ('outer-order', dict(mutate=lambda v,t: (v.update(extra=v.pop('params')), v.update(params=v.pop('extra')))), 'meta-schema', 20),
        ('wrong-shape', dict(carry=good, mutate=lambda v,t: t['textures'][0].update(width=15)), 'resource-payload', 20),
        ('wrong-length', dict(carry=good, mutate=lambda v,t: v['opacity'].update(payload_bytes=19)), 'resource-payload', 20),
        ('wrong-digest', dict(carry=header(flags=2)), 'resource-hash', 20),
    ]
    for name, kwargs, error, version in invalid:
        index['invalid'].append(write(f'invalid/{name}.rs{version}', recording(**kwargs))
                                | dict(error=error, version=version))
    (HERE/'index.json').write_text(json.dumps(index, indent=2)+'\n')


if __name__ == '__main__':
    main()
