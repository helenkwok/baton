"""OpenUSD layer of the plant for the gateway's points (used by pointgen.py).

Writes <site-name>.usda: each room as a floor slab with walls, each piece of equipment as its low-poly model
(models.py: a Mesh per material, with a "status" lamp) where the point file places it (layout.py; schematic rows where it does not), sensors and actuators mounted on the equipment
they serve as its children, the pipe runs (geometry.py) as cylinders with a sphere at each bend, and every point as an
attribute of its prim. Walls and pipes carry no points, so gateway/usdd leaves them as they are. Each point attribute has no value here: its
customData names the /dev/bms path, units and alarm rule, and gateway/usdd fills in values, quality and a status
colour in a live layer on the gateway. Prims carry the same element GlobalIds as the IFC 4.3 model (ifcgen.py).

Stage: Z up, metres. Only the Python standard library is used.

SPDX-License-Identifier: Apache-2.0
"""
import os
import re

import geometry
import ifcgen
import layout
import models

GREY = (0.62, 0.62, 0.62)
WALL, WALL_OPACITY = (0.85, 0.85, 0.82), 0.4
PIPE = (0.15, 0.45, 0.80)
ROOF = (0.52, 0.33, 0.27)
FLOOR = {'plant-room': (0.80, 0.80, 0.78), 'office-1': (0.85, 0.82, 0.74), 'basement': (0.70, 0.70, 0.72),
         'site': (0.55, 0.68, 0.50)}
SITE_FLOOR_DROP = 0.06          # the site's ground lies just below the building's floors


def prim_name(name):
    """A valid USD prim name (identifier) for a point-file name."""
    n = re.sub(r'[^A-Za-z0-9_]', '_', name)
    return n if not n[0].isdigit() else '_' + n


def _f(x):
    s = f'{x:.4f}'.rstrip('0').rstrip('.')
    return '0' if s in ('', '-0') else s


def _v(t):
    return '(' + ', '.join(_f(x) for x in t) + ')'


def _q(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def _point_attrs(p, roles, ind, unit_text):
    """Attribute declarations for one point: the value (typed, unauthored) and its quality and time."""
    a = prim_name(p['point'])
    t = 'bool' if p['type'] == 'bool' else 'double'
    cd = [f'string path = {_q(p["path"])}', f'string displayName = {_q(p["display"])}',
          f'string units = {_q(unit_text(p))}', f'bool writable = {int(bool(p["writable"]))}']
    for r in roles.get(p['path'], []):
        if r.startswith('alarm-if='):
            cd.append(f'string alarmIf = {_q(r[len("alarm-if="):])}')
    cds = '; '.join(cd)
    return [f'{ind}custom {t} qnxgw:{a} (',
            f'{ind}    customData = {{ {cds} }}',
            f'{ind})',
            f'{ind}custom token qnxgw:{a}:quality',
            f'{ind}custom string qnxgw:{a}:time']


def _mesh(name, mesh, rgb, ind, extra=()):
    """A flat Mesh prim (no subdivision) with one display colour."""
    pts, tris = mesh
    lo = tuple(min(v[i] for v in pts) for i in range(3))
    hi = tuple(max(v[i] for v in pts) for i in range(3))
    return [f'{ind}def Mesh {_q(name)}', f'{ind}{{', f'{ind}    uniform token subdivisionScheme = "none"',
            f'{ind}    float3[] extent = [{_v(lo)}, {_v(hi)}]',
            f'{ind}    point3f[] points = [' + ', '.join(_v(v) for v in pts) + ']',
            f'{ind}    int[] faceVertexCounts = [' + ', '.join('3' for _ in tris) + ']',
            f'{ind}    int[] faceVertexIndices = [' + ', '.join(f'{a}, {b}, {c}' for a, b, c in tris) + ']',
            f'{ind}    color3f[] primvars:displayColor = [{_v(rgb)}]'] + [ind + '    ' + e for e in extra] + [f'{ind}}}']


def _body(meshes, ind):
    """The element's model (models.py) as an Xform "body" with a Mesh per material, flat (no subdivision); the
    "status" mesh is the lamp gateway/usdd colours."""
    lines = [f'{ind}def Xform "body"', f'{ind}{{']
    for mat, (pts, tris) in meshes.items():
        if mat in models.TRANSPARENCY:
            lines += _mesh(mat, (pts, tris), models.MATERIALS[mat], ind + '    ',
                           [f'float[] primvars:displayOpacity = [{_f(1 - models.TRANSPARENCY[mat])}]'])
            continue
        lo = tuple(min(v[i] for v in pts) for i in range(3))
        hi = tuple(max(v[i] for v in pts) for i in range(3))
        lines += [f'{ind}    def Mesh {_q(mat)}', f'{ind}    {{',
                  f'{ind}        uniform token subdivisionScheme = "none"',
                  f'{ind}        float3[] extent = [{_v(lo)}, {_v(hi)}]',
                  f'{ind}        point3f[] points = [' + ', '.join(_v(v) for v in pts) + ']',
                  f'{ind}        int[] faceVertexCounts = [' + ', '.join('3' for _ in tris) + ']',
                  f'{ind}        int[] faceVertexIndices = [' + ', '.join(f'{a}, {b}, {c}' for a, b, c in tris) + ']',
                  f'{ind}        color3f[] primvars:displayColor = [{_v(models.MATERIALS[mat])}]', f'{ind}    }}']
    return lines + [f'{ind}}}']


def _gid(name, gid, ind):
    return f'{ind}    customData = {{ string displayName = {_q(name)}; string ifcGlobalId = {_q(gid)} }}'


def _walls(walls, ind):
    """The walls of a room: a Mesh each, with holes for its doors and windows (geometry.py)."""
    if not walls:
        return []
    L = [f'{ind}def Xform "walls"', f'{ind}{{']
    for wl in walls:
        name = 'wall_' + prim_name(wl['key'].split('/wall-', 1)[1])
        L += [f'{ind}    def Xform {_q(name)} (', _gid(f'Wall ({wl["side"]})', ifcgen.guid('wall/' + wl['key']),
                                                     ind + '    '), f'{ind}    )', f'{ind}    {{',
              f'{ind}        double3 xformOp:translate = {_v(wl["at"])}',
              f'{ind}        uniform token[] xformOpOrder = ["xformOp:translate"]']
        L += _mesh(name, wl['mesh'], WALL, ind + '        ', [f'float[] primvars:displayOpacity = [{_f(WALL_OPACITY)}]'])
        L.append(f'{ind}    }}')
    return L + [f'{ind}}}']


def _fixtures(fixtures, ind):
    """Things without points in a room (doors, windows, terminals, boards, the site's fence and trees)."""
    if not fixtures:
        return []
    L = [f'{ind}def Xform "fixtures"', f'{ind}{{']
    for k, f in fixtures:
        name = prim_name(k.replace('/', '_'))
        L += [f'{ind}    def Xform {_q(name)} (',
              f'{ind}        customData = {{ string displayName = {_q(f["display"])}; '
              f'string ifcClass = {_q(f["entity"] + "." + f["type"])}; '
              f'string ifcGlobalId = {_q(ifcgen.guid("fixture/" + k))} }}',
              f'{ind}    )', f'{ind}    {{', f'{ind}        double3 xformOp:translate = {_v(f["at"])}',
              f'{ind}        uniform token[] xformOpOrder = ["xformOp:translate"]']
        L += _body(f['bodies'], ind + '        ')
        L.append(f'{ind}    }}')
    return L + [f'{ind}}}']


def _roofs(roofs, ind):
    L = []
    for rf in roofs:
        name = 'roof_' + prim_name(rf['name'])
        L += [f'{ind}def Xform {_q(name)} (', _gid(rf['name'], ifcgen.guid(rf['key']), ind), f'{ind})', f'{ind}{{',
              f'{ind}    double3 xformOp:translate = {_v(rf["at"])}', f'{ind}    uniform token[] xformOpOrder = ["xformOp:translate"]']
        L += _mesh(name, rf['mesh'], ROOF, ind + '    ')
        L.append(f'{ind}}}')
    return L


def _pipes(runs, ind):
    """The runs in one room, grouped by system: pipes as a Cylinder per segment and a Sphere per bend, ducts as a
    Cube per part (named pipe_*, bend_* and duct_*)."""
    L = []
    for system in dict.fromkeys(r['system'] for r in runs):
        name, gid = geometry.SYSTEMS[system][1], ifcgen.guid('system/' + system)
        L += [f'{ind}def Xform {_q(prim_name(system))} (', _gid(name, gid, ind), f'{ind})', f'{ind}{{']
        for run in (r for r in runs if r['system'] == system):
            for part in run['parts']:
                a, b = part['start'], part['end']
                mid = tuple((x + y) / 2 for x, y in zip(a, b))
                if run['kind'] == 'duct':
                    size = geometry.part_size(part, run)
                    prim = 'duct_' + prim_name(part['key'].replace('/', '_'))
                    L += [f'{ind}    def Cube {_q(prim)} (', _gid(part['key'], ifcgen.guid('pipe/' + part['key']), ind + '    '),
                          f'{ind}    )', f'{ind}    {{', f'{ind}        double size = 1',
                          f'{ind}        float3 xformOp:scale = {_v(size)}',
                          f'{ind}        double3 xformOp:translate = {_v(mid)}',
                          f'{ind}        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                          f'{ind}        color3f[] primvars:displayColor = [{_v(models.MATERIALS["duct"])}]', f'{ind}    }}']
                    continue
                kind = 'Cylinder' if part['kind'] == 'segment' else 'Sphere'
                prim = ('pipe_' if kind == 'Cylinder' else 'bend_') + prim_name(part['key'].replace('/', '_'))
                L += [f'{ind}    def {kind} {_q(prim)} (', _gid(part['key'], ifcgen.guid('pipe/' + part['key']), ind + '    '),
                      f'{ind}    )', f'{ind}    {{', f'{ind}        double radius = {_f(run["radius"])}']
                if kind == 'Cylinder':
                    L += [f'{ind}        double height = {_f(max(abs(x - y) for x, y in zip(a, b)))}',
                          f'{ind}        uniform token axis = "{part["axis"]}"']
                L += [f'{ind}        double3 xformOp:translate = {_v(mid)}',
                      f'{ind}        uniform token[] xformOpOrder = ["xformOp:translate"]',
                      f'{ind}        color3f[] primvars:displayColor = [{_v(PIPE)}]', f'{ind}    }}']
        L.append(f'{ind}}}')
    return L


def _element(key, name, v, place, at, ind, ctx, kids):
    roles, unit_text, elements, places, geo = ctx
    cls = v['entity'] + (f'.{v["type"]}' if v.get('type') else '')
    gid = ifcgen.guid('site') if key == layout.SITE_FEEDS else ifcgen.guid('element/' + key)
    lines = [f'{ind}def Xform {_q(name)} (',
             f'{ind}    customData = {{ string bmsName = {_q(key)}; string displayName = {_q(v["display"])}; '
             f'string ifcClass = {_q(cls)}; string ifcGlobalId = {_q(gid)} }}',
             f'{ind})', f'{ind}{{',
             f'{ind}    double3 xformOp:translate = {_v(at)}',
             f'{ind}    uniform token[] xformOpOrder = ["xformOp:translate"]',
             f'{ind}    custom token qnxgw:status']
    for p in v['points']:
        lines += _point_attrs(p, roles, ind + '    ', unit_text)
    lines += _body(models.by_material(geo['models'][key]), ind + '    ')
    for k in kids.get(key, []):
        rel = tuple(a - b for a, b in zip(places[k]['at'], place['at']))   # children are placed relative to it
        lines += _element(k, prim_name(k.split('/', 1)[-1]), elements[k], places[k], rel, ind + '    ', ctx, {})
    lines.append(f'{ind}}}')
    return lines


def write_usda(doc, points, elements, path, title, roles, unit_text):
    rooms, places, errors = layout.layout(doc, elements)
    if errors:
        return errors
    geo, errors = geometry.build(doc, rooms, places, elements)
    if errors:
        return errors
    kids = {}
    for k, v in elements.items():
        if v['entity'] not in ('IfcSite', 'IfcSpace'):
            parent = layout.mounted_on(k, v, elements)
            if parent:
                kids.setdefault(parent, []).append(k)
    ctx = (roles, unit_text, elements, places, geo)
    L = ['#usda 1.0', '(',
         '    defaultPrim = "Plant"',
         f'    doc = {_q("Generated by tools/pointgen (usdgen.py) from the point file: " + title + ". Point attributes carry no values here; gateway/usdd adds them in a live layer.")}',
         '    metersPerUnit = 1', '    upAxis = "Z"', ')', '',
         'def Xform "Plant" (', '    kind = "assembly"',
         f'    customData = {{ string displayName = {_q(title)}; string ifcGlobalId = {_q(ifcgen.guid("site"))}; '
         f'string pointRoot = "/dev/bms" }}', ')', '{']
    space_gid = {'plant-room': ifcgen.guid('space/plant-room'), 'basement': ifcgen.guid('storey/basement'),
                 'site': ifcgen.guid('site')}
    dspaces = ifcgen.doc_spaces(doc)
    for room, r in rooms.items():
        w, d = r['size']
        drop = SITE_FLOOR_DROP if room == 'site' else 0.0
        disp = {'plant-room': 'Plant room', 'basement': 'Basement', 'site': 'Site'}.get(room) or \
            (dspaces[room][1] if room in dspaces else elements.get(room, {}).get('display', room))
        gid = space_gid.get(room) or ifcgen.guid('space/' + room)
        L += [f'    def Xform {_q(prim_name(room))} (',
              f'        customData = {{ string displayName = {_q(disp)}; string ifcGlobalId = {_q(gid)} }}',
              '    )', '    {',
              f'        double3 xformOp:translate = {_v(r["origin"])}',
              '        uniform token[] xformOpOrder = ["xformOp:translate"]',
              '        def Cube "floor"', '        {', '            double size = 1',
              f'            float3 xformOp:scale = {_v((w, d, 0.05))}',
              f'            double3 xformOp:translate = {_v((w / 2, d / 2, -0.025 - drop))}',
              '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
              f'            color3f[] primvars:displayColor = [{_v(FLOOR.get(room) or (FLOOR["office-1"] if room.startswith("office") else GREY))}]', '        }']
        L += _walls([wl for wl in geo['walls'] if wl['room'] == room], '        ')
        L += _roofs([rf for rf in geo['roofs'] if rf['room'] == room], '        ')
        L += _fixtures([(k, f) for k, f in geo['fixtures'].items() if f['room'] == room], '        ')
        L += _pipes([r for r in geo['runs'] if r['room'] == room], '        ')
        used = set()
        for k, p in places.items():
            if p['room'] != room or (k in elements and layout.mounted_on(k, elements[k], elements)):
                continue
            if k == layout.GATEWAY:
                v = {'entity': 'IfcCommunicationsAppliance', 'type': 'GATEWAY',
                     'display': 'QNX building gateway (QNX 8.0, Raspberry Pi 4)', 'points': []}
                name = 'qnx_gateway'
            elif k == layout.SITE_FEEDS:
                v = dict(elements[k], entity='IfcSite', type=None)
                name = 'site_feeds'
            else:
                v = elements[k]
                # "office-1/light" in the office is "light"; the full name only if the short one is taken
                name = prim_name(k.split('/', 1)[-1])
                if name in used:
                    name = prim_name(k)
            used.add(name)
            L += _element(k, name, v, p, p['at'], '        ', ctx, kids)
        L.append('    }')
    L.append('}')
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(L) + '\n')
    return []


def write(doc, points, out, site_name, roles, unit_text):
    """Write <site_name>.usda; returns the point file errors. Skipped when no equipment has IFC data."""
    if not any(isinstance(v, dict) and ifcgen.EXT_IFC in v.get('$extensions', {}) for k, v in doc.items()
               if not k.startswith('$')):
        return []
    elements, errors = ifcgen.plan(doc, points)
    if errors:
        return errors
    title = doc.get('$displayName', site_name)
    return write_usda(doc, points, elements, os.path.join(out, f'{site_name}.usda'), title, roles, unit_text)
