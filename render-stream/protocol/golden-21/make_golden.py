#!/usr/bin/env python3
"""Deterministic /21 advisory previews; does not rewrite any earlier vector."""
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('preview_g19', HERE.parent / 'golden-19/make_golden.py')
g = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = g
spec.loader.exec_module(g)


def recording(version=21, grant=True, size=(1, 1), bad=None, hinted=False, replace=False, region=None, page=64, region_max=32):
    src = (HERE.parent / 'golden-19/full.rs19').read_bytes()
    records = g.g16.records(src, src[:8])
    s, sb = g.unpack(records[0])
    s['protocol'] = f'render-stream/{version}'
    if grant:
        s = {k: v for k, v in s.items() if k != 'blocks'} | {'loading_previews': dict(page=page, region=region_max), 'blocks': s['blocks']}
    t, tb = g.unpack(records[1])
    tex = t['textures'][0]
    h = tex['hash']
    if bad == 'inline-threshold':
        s['resources']['inline_max_bytes'] = tex['payload_bytes']
        s['resources']['delivery'] = 'mixed'
    # The first transaction is empty for inline delivery: no missing inline resources precede the preview.
    if bad == 'inline-delivery': s['resources']['delivery'] = 'inline'
    w, height = size
    p = dict(type='loading_preview', hash=h, region=region, width=w, height=height,
             blocks=[dict(name='rgba8', type='u8', count=w*height*4)])
    if region == 'edge': p['region'] = [tex['width']-1, tex['height']-1, 1, 1]
    if bad == 'region-outside': p['region'] = [tex['width'], 0, 1, 1]
    if bad == 'region-override':
        t['textures'][0] = {k:v for k,v in tex.items() if k != 'canvas'} | {'size_override':[1,1], 'canvas':tex['canvas']}
        p['region'] = [1, 0, 1, 1]
    if bad == 'region-huge': p['region'] = [9007199254740991, 0, 1, 1]
    if bad == 'region-fraction': p['region'] = [0, 0, 1.5, 1]
    if bad == 'region-negative': p['region'] = [-1, 0, 1, 1]
    if bad == 'region-empty': p['region'] = [0, 0, 0, 1]
    if bad == 'grant-true': s['loading_previews'] = True
    if bad == 'grant-order': s['loading_previews'] = dict(region=32, page=64)
    if bad == 'grant-extra': s['loading_previews']['extra'] = 1
    if bad == 'grant-page': s['loading_previews']['page'] = 8
    if bad == 'grant-region': s['loading_previews']['region'] = 64
    if bad == 'unknown': p['hash'] = 'aa'*32
    if bad == 'variant':
        tex['variants'] = [dict(encoding='uastc', hash='aa'*32, payload_bytes=200, format=None, params='basisu-1.60-uastc')]
        p['hash'] = 'aa'*32
    if bad == 'length': p['blocks'][0]['count'] -= 1
    if bad == 'block-name': p['blocks'][0]['name'] = 'payload'
    if bad == 'block-type': p['blocks'][0]['type'] = 'f32'
    if bad == 'hash': p['hash'] = 'A'*64
    if bad == 'width-zero': p['width'] = 0
    if bad == 'height-large': p['height'] = 65
    if bad == 'fraction': p['width'] = 1.5
    if bad == 'extra': p['extra'] = 1
    if bad == 'order': p = dict(type='loading_preview', width=w, hash=h, height=height, blocks=p['blocks'])
    if bad == 'grant-false': s['loading_previews'] = False
    if bad == 'grant-null': s['loading_previews'] = None
    body = [g.pack(s, sb)]
    if hinted or bad in ('inline-delivery', 'inline-threshold'):
        hint = dict(type='resource_hint', hash=h, kind='texture', format=tex['format'],
                    source_format=tex['source_format'], width=tex['width'], height=tex['height'],
                    mipmaps=tex['mipmaps'], payload_bytes=tex['payload_bytes'], variants=[],
                    path=None, cause='warm', priority=0, blocks=[])
        if bad not in ('inline-delivery', 'inline-threshold'): body.append(g.pack(hint))
        if bad in ('inline-delivery', 'inline-threshold'):
            # Name an image on an inline session by carrying its actual resource first.
            # Reuse golden-19's inline session and transaction/resource sequence.
            ins = (HERE.parent/'golden-19/inline.rs19').read_bytes()
            ir = g.g16.records(ins, ins[:8])
            si, _ = g.unpack(ir[0])
            s['resources'] = si['resources']
            if bad == 'inline-threshold':
                s['resources']['delivery'] = 'mixed'
                s['resources']['fetch'] = 'directory'
                s['resources']['inline_max_bytes'] = tex['payload_bytes']
            body[0] = g.pack(s, sb)
            for r in ir[1:-1]: body.append(r)
            im, _ = g.unpack(ir[-2]); p['hash'] = im['textures'][0]['hash']
        elif hinted:
            body.append(g.pack(p, [bytes([3, 5, 7, 11])*(w*height)]))
    if bad not in ('inline-delivery', 'inline-threshold'): body.append(g.pack(t, tb))
    count = p['blocks'][0]['count']
    payload = bytes([1, 2, 3, 4])*(w*height)
    if bad == 'length': payload = payload[:-1]
    if bad == 'block-type': payload *= 4
    body.append(g.pack(p, [payload]))
    if replace:
        body.append(g.pack(p, [bytes([9, 8, 7, 6])*(w*height)]))
    end = g.g16.end_record(body, 1, 1)
    if bad == 'inline-delivery':
        e, eb = g.unpack(end)
        # End is not reached by this invalid vector.
        end = g.pack(e, eb)
    return (b'GRSL' if version == 21 else b'GRSK') + b'\r\n\x1a\n' + b''.join(body) + end


def main():
    index = dict(schema='render-stream-21-golden-index/1', protocol='render-stream/21', valid=[], invalid=[])
    def write(name, data, fields, kind):
        path = HERE/name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        index[kind].append(dict(file=name, sha256=hashlib.sha256(data).hexdigest()) | fields)
    for name, kw in [('one', {}), ('edge64', dict(size=(64,64))), ('nonsquare', dict(size=(3,2))),
                     ('hinted', dict(hinted=True)), ('replacement', dict(replace=True))]:
        write(name+'.rs21', recording(**kw), {}, 'valid')
    for page in [16,32,64]:
        for rm in [0,16,32]:
            write(f'grant-{page}-{rm}.rs21', recording(page=page, region_max=rm, size=(page,page)), {}, 'valid')
            if rm:
                for name, size in [('one',(1,1)),('max',(rm,rm)),('nonsquare',(3,2))]:
                    write(f'region-{page}-{rm}-{name}.rs21', recording(page=page, region_max=rm, size=size, region=[0,0,1,1]), {}, 'valid')
    write('region-edge.rs21', recording(region='edge'), {}, 'valid')
    for name, kw, code, v in [
        ('page-size',dict(page=16,size=(17,1)),'preview-size',21),
        ('region-size',dict(region=[0,0,1,1],region_max=16,size=(17,1)),'preview-size',21),
        ('region-disabled',dict(region=[0,0,1,1],region_max=0),'preview-size',21),
        ('region-huge',dict(bad='region-huge'),'preview-region',21),
        ('region-outside',dict(bad='region-outside'),'preview-region',21),
        ('region-override',dict(bad='region-override'),'preview-region',21),
        ('length',dict(bad='length'),'preview-length',21),
        ('unknown',dict(bad='unknown'),'preview-unknown',21),
        ('inline-threshold',dict(bad='inline-threshold'),'preview-inline',21),
        ('inline-delivery',dict(bad='inline-delivery'),'preview-inline',21),
        ('ungranted',dict(grant=False),'meta-schema',21),
        ('session-below21',dict(version=20),'meta-schema',20),
        ('record-below21',dict(version=20,grant=False),'meta-schema',20),
    ] + [(b,dict(bad=b),'meta-schema',21) for b in ['grant-true','grant-order','grant-extra','grant-page','grant-region','region-fraction','region-negative','region-empty','block-name','block-type','hash','width-zero','height-large','fraction','extra','order','grant-false','grant-null']]:
        write(f'invalid/{name}.rs{v}',recording(**kw),dict(error=code,version=v),'invalid')
    (HERE/'index.json').write_text(json.dumps(index,indent=2)+'\n')

if __name__ == '__main__':
    main()
