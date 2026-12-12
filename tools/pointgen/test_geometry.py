"""Tests for geometry.py (walls, pipe runs, bodies). Run: python -m unittest discover -s tools/pointgen"""
import copy
import math
import os
import unittest

import geometry
import ifcgen
import layout
import models
import pointgen

HERE = os.path.dirname(os.path.abspath(__file__))
DEMO = os.path.join(HERE, '..', '..', 'points', 'demo-plant.csml.json')


def volume(mesh):
    """Signed volume of a triangle mesh: positive when it is closed and its faces point outwards."""
    pts, tris = mesh
    v = 0.0
    for a, b, c in tris:
        (ax, ay, az), (bx, by, bz), (cx, cy, cz) = pts[a], pts[b], pts[c]
        v += (ax * (by * cz - bz * cy) - ay * (bx * cz - bz * cx) + az * (bx * cy - by * cx)) / 6
    return v


def closed(mesh):
    """Every edge used once in each direction: closed, and the faces wound the same way."""
    edges = {}
    for t in mesh[1]:
        for i in range(3):
            e = (t[i], t[(i + 1) % 3])
            edges[e] = edges.get(e, 0) + 1
    return all(n == 1 and edges.get((b, a)) == 1 for (a, b), n in edges.items())


def demo(doc=None):
    doc_, points = pointgen.load_points(DEMO)
    doc = doc or doc_
    elements, errors = ifcgen.plan(doc, points)
    assert errors == [], errors
    rooms, places, errors = layout.layout(doc, elements)
    assert errors == [], errors
    return geometry.build(doc, rooms, places, elements)


class MeshTest(unittest.TestCase):
    def test_box(self):
        m = geometry.box_mesh(2, 3, 4)
        self.assertTrue(closed(m))
        self.assertAlmostEqual(volume(m), 24)

    def test_cylinder_along_each_axis(self):
        for axis in ('X', 'Y', 'Z'):
            m = geometry.along(geometry.cylinder_mesh(0.5, 2), axis)
            self.assertTrue(closed(m), axis)
            v = volume(m)
            self.assertGreater(v, 0, axis)                                   # outward after the turn too
            self.assertAlmostEqual(v, math.pi * 0.25 * 2, delta=0.05)     # 16 sides: within 3 %
            ext = [max(p[i] for p in m[0]) for i in range(3)]
            self.assertAlmostEqual(ext['XYZ'.index(axis)], 2)

    def test_sphere(self):
        m = geometry.sphere_mesh(1)
        self.assertTrue(closed(m))
        self.assertGreater(volume(m), 3)


class BuildTest(unittest.TestCase):
    def test_demo(self):
        geo, errors = demo()
        self.assertEqual(errors, [])
        self.assertEqual(len(geo['walls']), 17)          # the building's outside, the partition, the basement
        self.assertEqual([r['name'] for r in geo['runs']],
                         ['chw-supply', 'chw-return', 'hhw-supply', 'hhw-return', 'ws-main', 'ws-suction', 'ws-discharge', 'ws-to-tank',
                          'sa-north', 'sa-core', 'sa-south', 'sa-west', 'sa-east', 'ra-core'])
        parts = [p for r in geo['runs'] if r['kind'] == 'pipe' for p in r['parts']]
        self.assertEqual(sum(p['kind'] == 'segment' for p in parts), 16)
        self.assertEqual(sum(p['kind'] == 'bend' for p in parts), 8)
        self.assertEqual(set(geo['systems']), {'chilled-water', 'heating-hot-water', 'water-supply', 'supply-air', 'return-air'})
        self.assertNotIn(layout.SITE_FEEDS, geo['bodies'])
        self.assertIn(layout.SITE_FEEDS, geo['models'])
        self.assertIn('pump-1', geo['bodies'])

    def test_models(self):
        geo, _ = demo()
        doc, points = pointgen.load_points(DEMO)
        elements, _ = ifcgen.plan(doc, points)
        rooms, places, _ = layout.layout(doc, elements)
        for k, parts in geo['models'].items():
            w, d, h = places[k]['size']
            self.assertEqual([p['mat'] for p in parts].count(models.LAMP), 1, k)      # one lamp for usdd
            self.assertTrue(all(p['mat'] in models.MATERIALS for p in parts), k)
            for p in parts:
                m = models.part_mesh(p)
                self.assertTrue(closed(m), (k, p))
                self.assertGreater(volume(m), 0, (k, p))                       # faces outward
                for x, y, z in m[0]:                                           # inside the element's box
                    self.assertTrue(abs(x) <= w / 2 + 0.03 and abs(y) <= d / 2 + 0.03 and -0.03 <= z <= h + 0.03,
                                    (k, p['mat'], (x, y, z), (w, d, h)))
            for mat, mesh in geo['bodies'].get(k, {}).items():
                self.assertTrue(closed(mesh), (k, mat))

    def test_nozzles_meet_the_pipes(self):
        geo, _ = demo()
        # the pump has a nozzle (a cylinder along X) reaching each pipe end on its east and west faces
        stubs = [p for p in geo['models']['pump-1'] if p['prim'] == 'cylinder' and p['axis'] == 'X']
        reach = sorted(round(p['centre'][0] + s * p['length'] / 2, 3) for p in stubs for s in (-1, 1))
        self.assertIn(-0.35, reach)
        self.assertIn(0.35, reach)

    def test_flow_chain(self):
        geo, _ = demo()
        for run in geo['runs']:
            pairs = geometry.connections(run)
            self.assertEqual(len(pairs), len(run['parts']) + 1)
            self.assertEqual(pairs[0][0][0], run['from'])
            self.assertEqual(pairs[-1][1][0], run['to'])
            for (_, a), (_, b) in pairs:
                self.assertEqual(a, b)                     # joined ports are at the same point

    def test_walls_outside_floor(self):
        geo, _ = demo()
        south = next(w for w in geo['walls'] if w['key'] == 'plant-room/wall-south')
        self.assertLessEqual(south['at'][1] + south['size'][1] / 2, 1e-9)

    def errors(self, change):
        doc, _ = pointgen.load_points(DEMO)
        doc = copy.deepcopy(doc)
        change(doc['$extensions'][layout.EXT_PLACE])
        return demo(doc)[1]

    def test_bad_runs(self):
        def diagonal(e):
            e['pipes'][0]['path'][1] = [6.45, 2.5, 0.375]
        self.assertTrue(any('along one axis' in m for m in self.errors(diagonal)))

        def far(e):
            e['pipes'][0]['path'] = [[5.85, 2.0, 0.375], [6.2, 2.0, 0.375]]
        self.assertTrue(any('must touch its body' in m for m in self.errors(far)))

        def unknown(e):
            e['pipes'][0]['from'] = 'pump-9'
        self.assertTrue(any('"from" naming an element' in m for m in self.errors(unknown)))

        def straight(e):
            e['pipes'][1]['path'].insert(2, [5.0, 3.4, 0.6])
        self.assertTrue(any('join them' in m for m in self.errors(straight)))

        def walls(e):
            e['walls'] = {'height': -1}
        self.assertTrue(any('"walls"' in m for m in self.errors(walls)))


if __name__ == '__main__':
    unittest.main()
