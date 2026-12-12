"""Tests for usdgen.py (the OpenUSD layer of the plant). Run: python -m unittest discover -s tools/pointgen

These check the text pointgen writes; the layer itself is checked with OpenUSD's usdchecker (docs/usd.md)."""
import os
import re
import shutil
import tempfile
import unittest

import ifcgen
import pointgen
import usdgen

HERE = os.path.dirname(os.path.abspath(__file__))
DEMO = os.path.join(HERE, '..', '..', 'points', 'demo-plant.csml.json')


def units(p):
    return p['units_text'] or (pointgen.UNITS.get(p['units']) or (p['units'],))[0] or ''


class UsdGenTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.out = tempfile.mkdtemp()
        cls.doc, cls.points = pointgen.load_points(DEMO)
        errors = usdgen.write(cls.doc, cls.points, cls.out, 'demo-plant', pointgen.ask_roles(cls.doc, cls.points), units)
        assert errors == [], errors
        with open(os.path.join(cls.out, 'demo-plant.usda'), encoding='utf-8') as f:
            cls.text = f.read()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.out)

    def test_header(self):
        self.assertTrue(self.text.startswith('#usda 1.0\n'))
        for s in ('defaultPrim = "Plant"', 'upAxis = "Z"', 'metersPerUnit = 1'):
            self.assertIn(s, self.text)

    def test_balanced(self):
        body = re.sub(r'"(?:[^"\\]|\\.)*"', '""', self.text)
        self.assertEqual(body.count('{'), body.count('}'))
        self.assertEqual(body.count('('), body.count(')'))

    def test_every_point_once(self):
        paths = re.findall(r'string path = "([^"]+)"', self.text)
        self.assertEqual(sorted(paths), sorted(p['path'] for p in self.points))
        for p in self.points:
            a = 'qnxgw:' + usdgen.prim_name(p['point'])
            self.assertIn(f'custom token {a}:quality', self.text)
            self.assertIn(f'custom string {a}:time', self.text)

    def test_types_and_units(self):
        self.assertIn('custom bool qnxgw:supply_fan_command (', self.text)
        self.assertIn('custom double qnxgw:supply_air_temp (', self.text)
        self.assertIn('string units = "°C"', self.text)
        self.assertNotIn('degrees-celsius', self.text)

    def test_alarm_rules(self):
        self.assertRegex(self.text, r'string path = "basement-leak-1/leak";[^}]*string alarmIf = "true"')
        self.assertRegex(self.text, r'string path = "ups-1/alarms";[^}]*string alarmIf = ">0"')

    def test_same_ids_as_ifc(self):
        for key in ('ahu-1', 'pump-1', 'tank-1/level', 'office-1/light'):
            self.assertIn(f'string ifcGlobalId = "{ifcgen.guid("element/" + key)}"', self.text)
        self.assertIn(f'string ifcGlobalId = "{ifcgen.guid("space/plant-room")}"', self.text)

    def test_prim_names(self):
        self.assertEqual(usdgen.prim_name('ahu-1'), 'ahu_1')
        self.assertEqual(usdgen.prim_name('3d'), '_3d')
        self.assertIn('def Xform "light"', self.text)          # office-1/light in the office
        self.assertIn('def Xform "supply_air_temp"', self.text)   # mounted on ahu_1
        self.assertIn('def Xform "qnx_gateway"', self.text)

    def test_positions_from_point_file(self):
        # ahu-1 where the point file puts it; a mounted sensor relative to the pump it sits on; rooms placed
        def translate(prim):
            i = self.text.index(f'def Xform "{prim}"')
            return re.search(r'double3 xformOp:translate = (\([^)]*\))', self.text[i:]).group(1)
        self.assertEqual(translate('ahu_1'), '(2.6, 1.6, 0)')
        self.assertEqual(translate('discharge_pressure'), '(-0.75, 0, 0.45)')
        self.assertEqual(translate('office_1'), '(0, 0, 0)')
        self.assertEqual(translate('basement'), '(8, 18.66, -3)')

    def test_layout_errors_and_fallback(self):
        import copy
        import layout
        doc = copy.deepcopy(self.doc)
        doc['pump-1']['$extensions'][layout.EXT_PLACE] = {'$base': 'Sequence', 'at': [1, 2], 'size': [1, 1, 1],
                                                          'shape': 'box'}
        elements, _ = ifcgen.plan(doc, self.points)
        self.assertTrue(any('pump-1' in e for e in layout.layout(doc, elements)[2]))
        del doc['pump-1']['$extensions'][layout.EXT_PLACE]
        rooms, places, errors = layout.layout(doc, elements)
        self.assertEqual(errors, [])
        self.assertFalse(places['pump-1']['given'])          # laid out automatically
        self.assertEqual(places['pump-1']['shape'], 'cylinder')

    def test_walls_and_pipes(self):
        self.assertEqual(len(re.findall(r'def Xform "wall_(?:south|north|west|east)', self.text)), 17)
        self.assertEqual(len(re.findall(r'def Mesh "wall_', self.text)), 17)       # with holes for doors and windows
        self.assertEqual(len(re.findall(r'def Cylinder "pipe_chw_', self.text)), 6)
        self.assertEqual(len(re.findall(r'def Cylinder "pipe_ws_', self.text)), 4)
        self.assertEqual(len(re.findall(r'def Sphere "bend_chw_', self.text)), 4)
        self.assertEqual(len(re.findall(r'def Cube "duct_', self.text)), 42)
        self.assertIn('def Mesh "roof_office_roof"', self.text)
        self.assertIn('def Mesh "glass"', self.text)
        self.assertIn('def Xform "chilled_water"', self.text)
        # equipment as low-poly models: a Mesh per material, flat, each with a status lamp for usdd
        self.assertEqual(self.text.count('def Mesh "status"'), 27)     # elements (with points), the gateway, the mast
        self.assertGreater(self.text.count('def Mesh "pump"'), 0)
        self.assertEqual(self.text.count('def Mesh '), self.text.count('subdivisionScheme = "none"'))
        self.assertEqual(set(re.findall(r'uniform token axis = "(\w)"', self.text)) - {'Z'}, {'X', 'Y'})
        self.assertIn(f'string ifcGlobalId = "{ifcgen.guid("pipe/chw-return/segment-1")}"', self.text)

    def test_reproducible(self):
        out2 = tempfile.mkdtemp()
        try:
            usdgen.write(self.doc, self.points, out2, 'demo-plant', pointgen.ask_roles(self.doc, self.points), units)
            with open(os.path.join(out2, 'demo-plant.usda'), encoding='utf-8') as f:
                self.assertEqual(f.read(), self.text)
        finally:
            shutil.rmtree(out2)


if __name__ == '__main__':
    unittest.main()
