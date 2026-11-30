"""Synthetic refusal evidence: no GPU, capture build or saved local run required."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from PIL import Image

LIB = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('resident', LIB / 'check-attach-resident.py')
resident = importlib.util.module_from_spec(spec)
spec.loader.exec_module(resident)


def require(ok, reason):
    if not ok:
        raise AssertionError(reason)


class ResidentChecks(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name) / 'resident'
        self.root.mkdir()
        project = self.root.parent / 'project'
        project.mkdir()
        (project / 'late_resources.gd').write_text(
            '_content.draw_texture_rect_region(_detached_size_texture, Rect2(20, 4, 2, 2), Rect2(0, 0, 1, 1))\n'
            '_content.draw_texture_rect_region(_attached_size_texture, Rect2(24, 4, 2, 2), Rect2(0, 0, 1, 1)))\n')

    def evidence(self, index=0):
        records = [dict(rid=rid, family='texture', reason='not-2d-unproven',
                        registry=None, recovered=None, dependents={'items': []})
                   for rid in (101, 102, 103, 104)]
        records[2]['dependents']['items'] = [{'id': 7, 'op': 'canvas_item_add_texture_rect_region'}]
        if index == 2:
            records.append(dict(records[2], rid=105))
        rows = [dict(kind='proxy', op='adopt', id=5, rid='90', target='101',
                     reason='proxy-unresolved', status='unsupported'),
                dict(kind='proxy', op='texture_proxy_update', rid='90', target='102',
                     reason='proxy-unresolved', status='unsupported', frame=11),
                dict(op='shader_set_default_texture_parameter', param='paints', value=0,
                     target='104', id=8)]
        evidence = self.root / 'evidence'
        if index:
            evidence /= f'arm-{index + 1}'
        evidence.mkdir(parents=True)
        (evidence / 'refusals.json').write_text(json.dumps({'records': records, 'counts': {'records_dropped': 0}}))
        (evidence / 'resources.jsonl').write_text(''.join(json.dumps(r) + '\n' for r in rows))
        items = [dict(id=7, parent={'kind': 'canvas', 'id': 1}, material=None,
                      commands=[dict(op='add_texture_rect', tex=5, f=0),
                                dict(op='unsupported', name='canvas_item_add_texture_rect_region', reason='unknown-texture')]),
                 dict(id=9, parent={'kind': 'item', 'id': 7}, material=6,
                      commands=[dict(op='add_texture_rect_region', tex=20, f=4)])]
        if index == 2:
            items[0]['commands'].append(dict(items[0]['commands'][1]))
        else:
            items[0]['commands'].append(dict(op='add_texture_rect_region', tex=21, f=8))
        snapshot = dict(engine={'rendering_method': 'gl_compatibility'},
                        meta=dict(seq=1, encoding='full', frame=10, items=items,
                                  canvases=[dict(id=1)],
                                  materials=[dict(id=6, shader=8, status='unsupported', reason='unknown-texture')],
                                  blocks=[dict(name='cmd_f32'), dict(name='item_f32'), dict(name='canvas_f32')]),
                        blocks=[[4, 4, 2, 2, -1, -1, 2, 2, 24, 4, 2, 2],
                                [1, 0, 0, 1, 0, 0] + [1] * 12 + [1, 0, 0, 1, 380, 80] + [1] * 12,
                                [1, 0, 0, 1, 0, 0, 1, 1, 1, 1]])
        return snapshot

    def context(self, index=0):
        return resident.gl_refusal_context(self.root, index, self.evidence(index), require)

    def images(self, context):
        native = Image.new('RGBA', (400, 100), (1, 2, 3, 255))
        browser = native.copy()
        mask = resident.refusal_mask(context, native.size, require)
        native.paste((255, 0, 0, 255), mask=mask)
        return browser, native

    def test_accept_gl_rounds(self):
        for index in range(3):
            with self.subTest(index=index):
                context = self.context(index)
                browser, native = self.images(context)
                mask = resident.compare_native(browser, native, context, index, require)
                self.assertEqual(sum(bool(v) for v in mask.getdata()), 16 if index == 2 else 12)

    def test_outside_pixel_fails(self):
        context = self.context()
        browser, native = self.images(context)
        browser.putpixel((0, 1), (10, 20, 30, 255))
        with self.assertRaisesRegex(AssertionError, 'differs from native'):
            resident.compare_native(browser, native, context, 0, require)

    def test_empty_native_mask_fails(self):
        context = self.context()
        browser, _ = self.images(context)
        with self.assertRaisesRegex(AssertionError, 'native.*empty'):
            resident.compare_native(browser, browser.copy(), context, 0, require)

    def test_non_refused_item_mask_fails(self):
        context = self.context()
        context['rects'].append((999, [0, 0, 2, 2]))
        with self.assertRaisesRegex(AssertionError, 'non-refused item'):
            resident.refusal_mask(context, (400, 100), require)

    def test_expanded_mask_fails(self):
        context = self.context()
        browser, native = self.images(context)
        mask = resident.refusal_mask(context, native.size, require)
        mask.putpixel((0, 1), 255)
        with patch.object(resident, 'refusal_mask', return_value=mask):
            with self.assertRaisesRegex(AssertionError, 'exceeds refused draw rects'):
                resident.compare_native(browser, native, context, 0, require)

    def test_unexplained_refusal_fails(self):
        snapshot = self.evidence()
        path = self.root / 'evidence/refusals.json'
        data = json.loads(path.read_text())
        data['records'][0]['reason'] = 'no-image'
        path.write_text(json.dumps(data))
        with self.assertRaisesRegex(AssertionError, 'not an unproven'):
            resident.gl_refusal_context(self.root, 0, snapshot, require)

    def test_exact_unsupported_entries(self):
        snapshot = self.evidence()
        (self.root / 'resource-result-0.json').write_text(json.dumps({'rendering_method': 'gl_compatibility'}))
        with patch.object(resident, 'first_snapshot', return_value=snapshot):
            report = {'unsupported': resident.expected_gl_unsupported(self.root, 0, snapshot, require)}
            resident.check_unsupported(self.root, 0, report, True, require)
            for field, value in [('item', 999), ('seq', 2), ('name', 'other'), ('reason', 'other')]:
                with self.subTest(field=field):
                    bad = json.loads(json.dumps(report))
                    bad['unsupported'][0][field] = value
                    with self.assertRaises(AssertionError):
                        resident.check_unsupported(self.root, 0, bad, True, require)
            for entries in [report['unsupported'][:-1], report['unsupported'] * 2]:
                with self.assertRaises(AssertionError):
                    resident.check_unsupported(self.root, 0, {'unsupported': entries}, True, require)

    def test_rd_and_ordinary_require_exact_pixels(self):
        a = Image.new('RGBA', (2, 2), (1, 2, 3, 255))
        resident.compare_native(a, a.copy(), None, 0, require)
        b = a.copy()
        b.putpixel((1, 1), (255, 0, 0, 255))
        with self.assertRaises(AssertionError):
            resident.compare_native(a, b, None, 0, require)
        for rearm in (False, True):
            (self.root / 'resource-result-0.json').write_text(json.dumps({'rendering_method': 'mobile'}))
            resident.check_unsupported(self.root, 0, {'unsupported': []}, rearm, require)
            with self.assertRaises(AssertionError):
                resident.check_unsupported(self.root, 0, {'unsupported': [{'item': 1}]}, rearm, require)


spec = importlib.util.spec_from_file_location('resources', LIB / 'check-late-attach-resources.py')
resources_checker = importlib.util.module_from_spec(spec)
spec.loader.exec_module(resources_checker)


class ResourceChecks(unittest.TestCase):
    def warm(self, complete=True, index=0):
        return dict(schema='render-stream-warm/1', final=True, arm_index=index + 1,
                    census_at_warm=complete, warm_complete=True, fault='none', skipped=None)

    def test_standby_census(self):
        for index in range(3):
            with self.subTest(index=index):
                resources_checker.check_census(dict(census_ns=0, census_slices=0),
                                               self.warm(index=index), index, require)

    def test_same_frame_census(self):
        resources_checker.check_census(dict(census_ns=120, census_slices=2), self.warm(False), 0, require)

    def test_no_first_arm_work_without_standby_proof(self):
        with self.assertRaisesRegex(AssertionError, 'first-arm census'):
            resources_checker.check_census(dict(census_ns=0, census_slices=0), self.warm(False), 0, require)

    def test_first_arm_requires_slices_and_time(self):
        for stats in [dict(census_ns=10, census_slices=0), dict(census_ns=0, census_slices=1)]:
            with self.subTest(stats=stats), self.assertRaises(AssertionError):
                resources_checker.check_census(stats, self.warm(False), 0, require)

    def test_standby_has_no_arm_work(self):
        for stats in [dict(census_ns=10, census_slices=0), dict(census_ns=0, census_slices=1)]:
            with self.subTest(stats=stats), self.assertRaisesRegex(AssertionError, 'standby census'):
                resources_checker.check_census(stats, self.warm(), 0, require)

    def test_rearm_must_reuse_census(self):
        with self.assertRaisesRegex(AssertionError, 'reuse'):
            resources_checker.check_census(dict(census_ns=10, census_slices=1), self.warm(False, 1), 1, require)

    def test_invalid_warm_proof(self):
        for field, value in [('final', False), ('arm_index', 9), ('fault', 'bad'),
                             ('warm_complete', False), ('schema', 'other'), ('census_at_warm', None)]:
            with self.subTest(field=field), self.assertRaises(AssertionError):
                warm = self.warm()
                warm[field] = value
                resources_checker.check_census(dict(census_ns=0, census_slices=0), warm, 0, require)

    def test_exact_gl_refusal_counts(self):
        context = dict(records=[{}, {}, {}, {}])
        stats = dict(textures_refused=4, refused_live=4, refused_not_2d_unproven=4,
                     refused_no_image=0, meshes_refused=0)
        resources_checker.check_refusal_counts(stats, context, 0, require)
        for field, value in [('textures_refused', 3), ('refused_live', 5),
                             ('refused_not_2d_unproven', 0), ('refused_no_image', 1), ('meshes_refused', 1)]:
            with self.subTest(field=field), self.assertRaises(AssertionError):
                resources_checker.check_refusal_counts(dict(stats, **{field: value}), context, 0, require)

    def test_rd_zero_refusals(self):
        stats = dict(textures_refused=0, refused_live=0, refused_not_2d_unproven=0, refused_no_image=0)
        resources_checker.check_refusal_counts(stats, None, 0, require)
        with self.assertRaises(AssertionError):
            resources_checker.check_refusal_counts(dict(stats, refused_live=1), None, 0, require)

    def test_proxy_identity_and_version(self):
        adopt = dict(kind='proxy', op='adopt', rid='91', id=5, version=1, status='unsupported')
        update = dict(adopt, op='texture_proxy_update')
        context = dict(proxy_rows=[adopt, update])
        self.assertEqual(resources_checker.check_proxy_history([adopt, update], context, 0, require), (0, 1))
        for field, value in [('status', 'ok'), ('version', 2), ('id', 6), ('rid', '92')]:
            with self.subTest(field=field), self.assertRaises(AssertionError):
                bad_update = dict(update, **{field: value})
                resources_checker.check_proxy_history([adopt, bad_update],
                                                     dict(proxy_rows=[adopt, bad_update]), 0, require)
        rd_adopt, rd_update = dict(adopt, status='ok'), dict(update, status='ok', version=2)
        self.assertEqual(resources_checker.check_proxy_history([rd_adopt, rd_update], None, 0, require), (0, 1))
        with self.assertRaises(AssertionError):
            resources_checker.check_proxy_history([adopt, update], None, 0, require)

    def test_payload_exceptions_require_exact_refused_proxy(self):
        row = dict(kind='proxy', op='adopt', rid='91', target='92', status='unsupported', reason='proxy-unresolved')
        context = dict(proxy_rows=[row])
        self.assertTrue(resources_checker.refused_proxy_row(row, context))
        self.assertFalse(resources_checker.refused_proxy_row(row, None))
        for field, value in [('target', '99'), ('rid', '99'), ('kind', 'image'), ('reason', 'no-image'),
                             ('status', 'refused'), ('op', 'texture_proxy_update')]:
            with self.subTest(field=field):
                self.assertFalse(resources_checker.refused_proxy_row(dict(row, **{field: value}), context))


if __name__ == '__main__':
    unittest.main()
