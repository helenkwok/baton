"""Tests for ifcgen.py (IFC model and IDS file). Run: python -m unittest discover -s tools/pointgen"""
import copy
import json
import os
import re
import tempfile
import unittest
import xml.etree.ElementTree as ET

import ifcgen
import pointgen

HERE = os.path.dirname(os.path.abspath(__file__))
DEMO = os.path.join(HERE, '..', '..', 'points', 'demo-plant.csml.json')
SITE = os.path.join(HERE, '..', '..', 'points', 'site.example.json')
IDS = '{http://standards.buildingsmart.org/IDS}'


def read(*parts):
    with open(os.path.join(*parts), encoding='utf-8') as f:
        return f.read()


class IfcGenTest(unittest.TestCase):
    def generate(self, doc=None):
        out = tempfile.mkdtemp()
        self.addCleanup(lambda: [os.remove(os.path.join(out, n)) for n in os.listdir(out)
                                 if os.path.isfile(os.path.join(out, n))])
        doc_, points = pointgen.load_points(DEMO)
        doc = doc or doc_
        errors = ifcgen.write(doc, points, out, 'demo-plant', pointgen.read_json(SITE), pointgen.topics)
        return out, errors

    def test_guid(self):
        g = ifcgen.guid('element/pump-1')
        self.assertRegex(g, r'^[0-3][0-9A-Za-z_$]{21}$')
        self.assertEqual(g, ifcgen.guid('element/pump-1'))
        self.assertNotEqual(g, ifcgen.guid('element/pump-2'))

    def test_step_strings(self):
        self.assertEqual(ifcgen.step_str("it's"), "'it''s'")
        self.assertEqual(ifcgen.step_str('°C'), "'\\X2\\00B0\\X0\\C'")
        self.assertEqual(ifcgen.dms(-34.93), '(-34,-55,-48,0)')

    def test_model(self):
        out, errors = self.generate()
        self.assertEqual(errors, [])
        ifc = read(out, 'demo-plant.ifc')
        self.assertIn("FILE_SCHEMA(('IFC4X3_ADD2'));", ifc)
        self.assertTrue(ifc.isascii())
        guids = re.findall(r"^#\d+=IFC\w+\('([0-9A-Za-z_$]{22})'", ifc, re.M)
        self.assertEqual(len(guids), len(set(guids)))
        self.assertEqual(len(re.findall(r"IFCPROPERTYSET\('[^']+',\$,'QNXGW_Point_", ifc)), 105)
        self.assertIn("IFCPUMP('", ifc)
        self.assertIn("'pump-1',.ENDSUCTION.);", ifc)
        self.assertEqual(ifc.count("IFCSENSOR('"), 8)
        self.assertEqual(ifc.count('IFCRELFLOWCONTROLELEMENTS('), 4)
        # geometry (geometry.py): a body for every element, walls, the chilled-water loop with its ports in flow order
        # a face set per material of each model (models.py), each styled
        self.assertGreater(ifc.count('IFCTRIANGULATEDFACESET('), ifc.count('IFCSHAPEREPRESENTATION('))
        self.assertEqual(ifc.count('IFCTRIANGULATEDFACESET('), ifc.count('IFCSTYLEDITEM(') + 31)   # openings unstyled
        self.assertEqual(ifc.count("IFCWALL('"), 17)            # the building's outside walls and the plant-room partition
        self.assertEqual(ifc.count("IFCOPENINGELEMENT('"), 31)  # 4 doors, 27 windows (window-to-wall ratio 0.2119)
        self.assertEqual(ifc.count("IFCDOOR('"), 4)
        self.assertEqual(ifc.count('IFCRELFILLSELEMENT('), 31)
        self.assertEqual(ifc.count("IFCROOF('"), 2)
        self.assertEqual(ifc.count("IFCPIPESEGMENT('"), 16)     # chilled water 6, heating hot water 6, water supply 4
        self.assertEqual(ifc.count("IFCPIPEFITTING('"), 8)
        self.assertEqual(ifc.count("IFCDUCTSEGMENT('"), 24)
        self.assertEqual(ifc.count("IFCDISTRIBUTIONPORT('"), 160)
        self.assertEqual(ifc.count('IFCRELCONNECTSPORTS('), 80)
        self.assertEqual(ifc.count("IFCDISTRIBUTIONSYSTEM('"), 5)
        self.assertIn(".WATERSUPPLY.);", ifc)
        self.assertIn("'chiller-1',.AIRCOOLED.);", ifc)
        self.assertIn(".CHILLEDWATER.);", ifc)
        pump = re.search(r"^#\d+=IFCPUMP\('[^']+',\$,'pump-1','[^']*',\$,(#\d+),(#\d+|\$),", ifc, re.M)
        self.assertNotEqual(pump.group(2), '$')
        refs = {int(n) for n in re.findall(r'#(\d+)', ifc.split('DATA;')[1])}
        self.assertEqual(max(refs), len(re.findall(r'^#\d+=', ifc, re.M)))   # no dangling references

    def test_ids(self):
        out, _ = self.generate()
        root = ET.fromstring(read(out, 'demo-plant.ids'))
        specs = root.findall(f'{IDS}specifications/{IDS}specification')
        self.assertEqual(len(specs), 32)
        paths = [v.text for v in root.iter(f'{IDS}simpleValue') if (v.text or '').startswith('/dev/bms/')]
        self.assertEqual(len(paths), 105)
        self.assertTrue(all(s.get('ifcVersion') == 'IFC4X3_ADD2' for s in specs))

    def test_ifcx(self):
        out, _ = self.generate()
        f = json.loads(read(out, 'demo-plant.ifcx'))
        self.assertEqual(f['header']['ifcxVersion'], 'ifcx_alpha')
        used = {k for n in f['data'] for k in n.get('attributes', {})}
        own = {k for k in used if k.startswith('qnxgw::')}
        self.assertEqual(own - set(f['schemas']), set())          # every own attribute has its schema
        points = [n['attributes']['qnxgw::point'] for n in f['data'] if 'qnxgw::point' in n.get('attributes', {})]
        self.assertEqual(len(points), 105)
        self.assertEqual(len({p['path'] for p in points}), 105)
        # IFCX node paths are the UUIDs that the IFC 4.3 GlobalIds encode
        pump = next(n for n in f['data'] if n.get('attributes', {}).get('qnxgw::ifc4', {}).get('predefinedType') == 'ENDSUCTION')
        self.assertEqual(pump['attributes']['qnxgw::ifc4']['globalId'], ifcgen.guid('element/pump-1'))
        self.assertEqual(pump['path'], ifcgen.node_id('element/pump-1'))
        # placed where the point file puts it (layout.py), in its space: translation in the matrix's last row
        self.assertEqual(pump['attributes']['usd::xformop']['transform'][3], [7.0, 5.5, 0.0, 1.0])
        self.assertIn('https://ifcx.dev/@openusd.org/usd@v1.ifcx', [i['uri'] for i in f['imports']])
        for n in f['data']:
            for name in n.get('children', {}):
                self.assertRegex(name, r'^[A-Za-z0-9_]+$')
        # geometry: meshes as in buildingSMART's examples, ports joined both ways, pipes in their system
        meshes = [n['attributes']['usd::usdgeom::mesh'] for n in f['data'] if 'usd::usdgeom::mesh' in n.get('attributes', {})]
        self.assertTrue(all(len(m['faceVertexIndices']) % 3 == 0 and max(m['faceVertexIndices']) < len(m['points'])
                            for m in meshes))
        cls = [n['attributes']['bsi::ifc::class']['code'] for n in f['data'] if 'bsi::ifc::class' in n.get('attributes', {})]
        self.assertEqual(cls.count('IfcWall'), 17)
        self.assertEqual(cls.count('IfcWindow'), 27)
        kids = {name for n in f['data'] for name in n.get('children', {})}
        self.assertTrue({'body_pump', 'body_motor', 'body_status'} <= kids)      # the pump's model, by material
        self.assertEqual(cls.count('IfcPipeSegment'), 16)
        self.assertEqual(cls.count('IfcDuctSegment'), 24)
        self.assertEqual(cls.count('IfcDistributionPort'), 160)
        links = {n['path']: n['attributes']['bsi::ifc::system::connectsto'][0]['ref'] for n in f['data']
                 if 'bsi::ifc::system::connectsto' in n.get('attributes', {})}
        self.assertTrue(all(links[b] == a for a, b in links.items()))

    def test_state_templates(self):
        # the live model for the twin updater (host/bento/streams/twin.yaml): the model unchanged, then one state set
        # per point whose values are tokens
        out, _ = self.generate()
        ifc, live = read(out, 'demo-plant.ifc'), read(out, 'demo-plant-state.ifc.in')
        model = ifc.split('DATA;')[1].split('ENDSEC;')[0]
        self.assertIn(model.rstrip('\n'), live)
        self.assertIn("FILE_NAME('demo-plant-state.ifc','{{time}}'", live)
        self.assertEqual(len(re.findall(r"IFCPROPERTYSET\('[^']+',\$,'QNXGW_State_", live)), 105)
        tokens = re.findall(r'\{\{(\w+) ([^}]+)\}\}', live)
        self.assertEqual(len(tokens), 105 * len(ifcgen.STATE_PROPS))
        self.assertEqual({t[0] for t in tokens}, set(ifcgen.STATE_PROPS))
        self.assertIn("IFCPROPERTYSINGLEVALUE('PresentValue',$,{{PresentValue pump-1/speed}},$);", live)
        guids = re.findall(r"^#\d+=IFC\w+\('([0-9A-Za-z_$]{22})'", live, re.M)
        self.assertEqual(len(guids), len(set(guids)))
        # the state set sits on the same element as the point's link
        sets = dict(re.findall(r"^(#\d+)=IFCPROPERTYSET\('[^']+',\$,'(QNXGW_(?:Point|State)_pump-1/speed)'", live, re.M))
        owner = {name: re.search(rf"IFCRELDEFINESBYPROPERTIES\('[^']+',\$,\$,\$,\((#\d+)\),{ref}\);", live).group(1)
                 for ref, name in sets.items()}
        self.assertEqual(owner['QNXGW_Point_pump-1/speed'], owner['QNXGW_State_pump-1/speed'])
        layer = json.loads(read(out, 'demo-plant-state.ifcx.in'))
        self.assertEqual(set(layer['schemas']), {'qnxgw::state'})
        base = {n['path'] for n in json.loads(read(out, 'demo-plant.ifcx'))['data']
                if 'qnxgw::point' in n.get('attributes', {})}
        self.assertEqual({d['path'] for d in layer['data']}, base)          # one entry per point node of the model
        self.assertEqual({d['type'] for d in layer['data']}, {'real', 'bool'})

    def test_bad_type_rejected(self):
        doc, _ = pointgen.load_points(DEMO)
        doc = copy.deepcopy(doc)
        doc['pump-1']['$extensions'][ifcgen.EXT_IFC]['type'] = 'HEATSENSOR'
        _, errors = self.generate(doc)
        self.assertTrue(any('IfcPump type' in e for e in errors))

    def test_bad_on_rejected(self):
        doc, _ = pointgen.load_points(DEMO)
        doc = copy.deepcopy(doc)
        doc['tank-1']['battery']['$extensions'][ifcgen.EXT_IFC]['on'] = 'nothing'
        _, errors = self.generate(doc)
        self.assertTrue(any('"on" names' in e for e in errors))

    def test_skipped_without_ifc_data(self):
        doc, points = pointgen.load_points(DEMO)
        doc = copy.deepcopy(doc)
        for k, v in doc.items():
            if not k.startswith('$'):
                v['$extensions'].pop(ifcgen.EXT_IFC, None)
        with tempfile.TemporaryDirectory() as out:
            self.assertEqual(ifcgen.write(doc, points, out, 'demo-plant', None, pointgen.topics), [])
            self.assertFalse(os.path.exists(os.path.join(out, 'demo-plant.ifc')))


if __name__ == '__main__':
    unittest.main()
