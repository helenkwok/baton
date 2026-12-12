"""Shapes of the plant for the generated models (IFC 4.3, IFCX, OpenUSD): the building's walls with their doors and
windows, roofs, the pipe and duct runs of the distribution systems, things without points (fixtures: doors, windows,
air terminals, switchboards, the site's fence and trees, ...) and a low-poly model of each element (models.py).
Used by ifcgen.py and usdgen.py, so the formats agree.

Point file, in the document's $extensions.io.github.helenkwok.place (next to "rooms", see layout.py):
  "rooms": { "<room>": { "origin", "size", "open": true, "glazing": 0.21, "space": {"name", "storey"} } }
      open: an open-plan zone, no wall where it meets another open zone; glazing: window-to-wall ratio of its
      outside walls (windows drawn evenly, sill 0.9 m, head 2.4 m); space: an IfcSpace for a room without points
  "walls": { "height": 3.05, "thickness": 0.3 }
      outside walls go around the building outside the floors; where an enclosed room meets another room, one
      partition fills the gap between their floors
  "doors": [ { "name", "room", "side": "south|north|west|east", "at": <metres along the side>, "width", "height",
               "style": "glass" } ]
  "roofs": [ { "name", "room", "kind": "gable|flat", "covers": [x0, y0, x1, y1], "base": <z>, "overhang",
               "pitch": <rise per run>, "thickness" } ]
  "fixtures": [ { "name", "entity", "type", "display", "room", "at", "size", "turn": 90 } ]
  "pipes": [ { "name", "system", "room", "diameter", "from", "to", "path": [[x, y, z], ...] } ]
  "ducts": [ { "name", "system", "room", "size": [w, h], "from", "to", "path": [...] } ]
      a run from one element or fixture to another, flow in the order of its path: points in the coordinates of
      "room" (the ends may be in other rooms), each leg along one axis; a bend at every corner. The ends must touch
      the two bodies.

The layout, walls and routes of the demo are schematic: drawn, not surveyed.
Meshes are triangle meshes (points, triangles as 0-based index triples) in the owner's own coordinates (the centre of
the base at the origin, Z up, metres): the same mesh goes to IFC 4.3 (IfcTriangulatedFaceSet, as the Reference View
asks), IFCX (usd::usdgeom::mesh) and USD Mesh prims. Bodies of elements and fixtures are their models, one mesh per
material.

SPDX-License-Identifier: Apache-2.0
"""
import math

import layout
import models

# system name -> (IFC predefined type, long name); "pipes" carry water, "ducts" air
SYSTEMS = {'chilled-water': ('CHILLEDWATER', 'Chilled water'), 'heating-hot-water': ('HEATING', 'Heating hot water'),
           'water-supply': ('WATERSUPPLY', 'Water supply'),
           'supply-air': ('SUPPLYAIR', 'Supply air'), 'return-air': ('RETURNAIR', 'Return air')}
RUN_KIND = {'chilled-water': 'pipe', 'heating-hot-water': 'pipe', 'water-supply': 'pipe', 'supply-air': 'duct', 'return-air': 'duct'}
WALL_DEFAULT = {'height': 3.05, 'thickness': 0.3}
SILL, HEAD = 0.9, 2.4            # windows
CYL_SIDES = 16
TOUCH = 0.02          # how far a run's end may be from the body of the element it connects to (metres)
GAP_MAX = 0.35        # rooms this close (or touching) are neighbours
SIDES = ('south', 'north', 'west', 'east')


def _r(x):
    v = round(x, 4)
    return 0.0 if v == 0 else v


def box_mesh(w, d, h):
    p = [(-w / 2, -d / 2, 0), (w / 2, -d / 2, 0), (w / 2, d / 2, 0), (-w / 2, d / 2, 0),
         (-w / 2, -d / 2, h), (w / 2, -d / 2, h), (w / 2, d / 2, h), (-w / 2, d / 2, h)]
    t = [(0, 2, 1), (0, 3, 2), (4, 5, 6), (4, 6, 7), (0, 1, 5), (0, 5, 4), (1, 2, 6), (1, 6, 5),
         (2, 3, 7), (2, 7, 6), (3, 0, 4), (3, 4, 7)]
    return [tuple(_r(c) for c in v) for v in p], t


def cylinder_mesh(r, h, n=CYL_SIDES):
    """Along +Z from the origin."""
    ring = [(r * math.cos(2 * math.pi * i / n), r * math.sin(2 * math.pi * i / n)) for i in range(n)]
    p = [(x, y, 0) for x, y in ring] + [(x, y, h) for x, y in ring] + [(0, 0, 0), (0, 0, h)]
    b, top = 2 * n, 2 * n + 1
    t = []
    for i in range(n):
        j = (i + 1) % n
        t += [(i, j, n + j), (i, n + j, n + i), (b, j, i), (top, n + i, n + j)]
    return [tuple(_r(c) for c in v) for v in p], t


def sphere_mesh(r, lat=6, lon=12):
    p = [(0, 0, -r)]
    for i in range(1, lat):
        a = math.pi * i / lat - math.pi / 2
        p += [(r * math.cos(a) * math.cos(2 * math.pi * j / lon), r * math.cos(a) * math.sin(2 * math.pi * j / lon),
               r * math.sin(a)) for j in range(lon)]
    p.append((0, 0, r))
    top = len(p) - 1
    t = [(0, 1 + (j + 1) % lon, 1 + j) for j in range(lon)]
    for i in range(lat - 2):
        a, b = 1 + i * lon, 1 + (i + 1) * lon
        for j in range(lon):
            k = (j + 1) % lon
            t += [(a + j, a + k, b + k), (a + j, b + k, b + j)]
    last = 1 + (lat - 2) * lon
    t += [(top, last + j, last + (j + 1) % lon) for j in range(lon)]
    return [tuple(_r(c) for c in v) for v in p], t


def gable_mesh(w, d, rise):
    """A gable roof as one closed solid: a rectangle w x d at z 0 and a ridge along X at height rise."""
    p = [(-w / 2, -d / 2, 0), (w / 2, -d / 2, 0), (w / 2, d / 2, 0), (-w / 2, d / 2, 0), (-w / 2, 0, rise), (w / 2, 0, rise)]
    t = [(0, 2, 1), (0, 3, 2),                       # bottom, facing down
         (0, 1, 5), (0, 5, 4), (2, 3, 4), (2, 4, 5),  # the two slopes
         (3, 0, 4), (1, 2, 5)]                        # the gable ends
    return [tuple(_r(c) for c in v) for v in p], t


def along(mesh, axis):
    """A mesh built along +Z turned to run along +X or +Y (a cyclic swap of the axes: a rotation, so the faces
    keep their outward winding)."""
    pts, tris = mesh
    if axis == 'X':
        pts = [(z, x, y) for x, y, z in pts]
    elif axis == 'Y':
        pts = [(y, z, x) for x, y, z in pts]
    return pts, tris


def moved(mesh, dx, dy, dz):
    return [(_r(x + dx), _r(y + dy), _r(z + dz)) for x, y, z in mesh[0]], mesh[1]


def body_mesh(place):
    w, d, h = place['size']
    return box_mesh(w, d, h) if place['shape'] == 'box' else cylinder_mesh(w / 2, h)


def _vec(v):
    return isinstance(v, list) and len(v) == 3 and all(isinstance(x, (int, float)) and not isinstance(x, bool) for x in v)


def _num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _near_body(pt, place):
    """Distance from a point to an element's body (its bounding box), both in the room's coordinates."""
    (cx, cy, z0), (w, d, h) = place['at'], place['size']
    lo, hi = (cx - w / 2, cy - d / 2, z0), (cx + w / 2, cy + d / 2, z0 + h)
    return math.sqrt(sum(max(lo[i] - pt[i], 0, pt[i] - hi[i]) ** 2 for i in range(3)))


def _side_line(r, side):
    """A side of a room's floor in world coordinates: (fixed axis 0=x/1=y, its value, along-axis start, length)."""
    (ox, oy, _), (w, d) = r['origin'], r['size']
    return {'south': (1, oy, ox, w), 'north': (1, oy + d, ox, w), 'west': (0, ox, oy, d), 'east': (0, ox + w, oy, d)}[side]


OPPOSITE = {'south': 'north', 'north': 'south', 'west': 'east', 'east': 'west'}


def _subtract(a, b, cuts):
    """[a, b] without the intervals in cuts."""
    out = [(a, b)]
    for c0, c1 in cuts:
        nxt = []
        for x0, x1 in out:
            if c1 <= x0 or c0 >= x1:
                nxt.append((x0, x1))
                continue
            if c0 > x0:
                nxt.append((x0, c0))
            if c1 < x1:
                nxt.append((c1, x1))
        out = nxt
    return [(x0, x1) for x0, x1 in out if x1 - x0 > 0.01]


def _walls(rooms, flags, h, T, errors):
    """The building's walls: outside walls (thickness T, outside the floors) and partitions where an enclosed room
    meets another. Each wall: {'key', 'room', 'side', 'axis' (its length along X or Y), 'at' (centre of its base,
    the room's coordinates), 'size', 'u0' (where it starts along the side, room coordinates), 'shared'}."""
    names = [n for n in rooms if n != 'site']
    walls = []
    lookup = {}                      # (room, side) -> [wall]
    for i, n in enumerate(names):
        r = rooms[n]
        for side in SIDES:
            fixed, val, start, length = _side_line(r, side)
            outward = -1.0 if side in ('south', 'west') else 1.0
            cuts, shared = [], []
            for j, m in enumerate(names):
                if m == n or abs(rooms[m]['origin'][2] - r['origin'][2]) > 1e-6:
                    continue
                f2, val2, start2, len2 = _side_line(rooms[m], OPPOSITE[side])
                gap = (val2 - val) * outward
                if not (-1e-6 <= gap <= GAP_MAX):
                    continue
                a, b = max(start, start2), min(start + length, start2 + len2)
                if b - a <= 0.01:
                    continue
                cuts.append((a, b))
                if i < j and not (flags[n].get('open') and flags[m].get('open')):
                    shared.append((a, b, gap, m))
            pieces = [(a, b, T, False) for a, b in _subtract(start, start + length, cuts)]
            pieces += [(a, b, max(gap, 0.1), True) for a, b, gap, _ in shared]
            pieces.sort()
            # a room in line with this side (an open zone next to it) continues the wall: no corner at that end
            inline = [(s2, s2 + l2) for m in names if m != n and abs(rooms[m]['origin'][2] - r['origin'][2]) < 1e-6
                      for f2, v2, s2, l2 in [_side_line(rooms[m], side)] if abs(v2 - val) < 1e-6]
            for k, (a, b, t, is_shared) in enumerate(pieces):
                ext0 = t if (not is_shared and abs(a - start) < 1e-6 and
                             not any(abs(e1 - start) < 1e-6 for _, e1 in inline)) else 0.0
                ext1 = t if (not is_shared and abs(b - start - length) < 1e-6 and
                             not any(abs(e0 - start - length) < 1e-6 for e0, _ in inline)) else 0.0
                a0, b0 = a - ext0, b + ext1
                mid = (a0 + b0) / 2 - (r['origin'][0] if fixed == 1 else r['origin'][1])
                across = val + outward * t / 2 - (r['origin'][1] if fixed == 1 else r['origin'][0])
                key = f'{n}/wall-{side}' + (f'-{k + 1}' if len(pieces) > 1 else '')
                if fixed == 1:
                    at, size, axis = (mid, across, 0.0), (b0 - a0, t, h), 'X'
                else:
                    at, size, axis = (across, mid, 0.0), (t, b0 - a0, h), 'Y'
                wl = {'key': key, 'room': n, 'side': side, 'axis': axis, 'at': at, 'size': size, 'shared': is_shared,
                      'u0': a0 - (r['origin'][0] if fixed == 1 else r['origin'][1]), 'openings': []}
                walls.append(wl)
                lookup.setdefault((n, side), []).append(wl)
                if is_shared:
                    m = next(s[3] for s in shared if s[0] == a and s[1] == b)
                    lookup.setdefault((m, OPPOSITE[side]), []).append(wl)
    return walls, lookup


def _wall_mesh(wl):
    """The wall's mesh in its own coordinates, with holes for its openings: whole-height pieces between them, and
    the parts below and above each."""
    L, t, h = (wl['size'][0], wl['size'][1], wl['size'][2]) if wl['axis'] == 'X' else \
        (wl['size'][1], wl['size'][0], wl['size'][2])
    ops = sorted((o['u'] - o['w'] / 2, o['u'] + o['w'] / 2, o['z0'], o['z1']) for o in wl['openings'])
    boxes = []                     # (u centre, z bottom, length, height), u from the wall's centre
    x = -L / 2
    for u0, u1, z0, z1 in ops:
        if u0 - x > 0.005:
            boxes.append(((x + u0) / 2, 0.0, u0 - x, h))
        if z0 > 0.005:
            boxes.append(((u0 + u1) / 2, 0.0, u1 - u0, z0))
        if h - z1 > 0.005:
            boxes.append(((u0 + u1) / 2, z1, u1 - u0, h - z1))
        x = u1
    if L / 2 - x > 0.005:
        boxes.append(((x + L / 2) / 2, 0.0, L / 2 - x, h))
    meshes = []
    for u, z, ln, ht in boxes:
        if wl['axis'] == 'X':
            meshes.append(moved(box_mesh(ln, t, ht), u, 0, z))
        else:
            meshes.append(moved(box_mesh(t, ln, ht), 0, u, z))
    return models.merge(meshes)


def _check_run(where, run, rooms, places, kinds, errors):
    name, system, room = run.get('name'), run.get('system'), run.get('room')
    frm, to, path = run.get('from'), run.get('to'), run.get('path')
    bad = []
    if system not in SYSTEMS or RUN_KIND[system] != kinds:
        bad.append(f'"system" one of {sorted(s for s in SYSTEMS if RUN_KIND[s] == kinds)}')
    if room not in rooms:
        bad.append('"room" that is a room of the layout')
    if kinds == 'pipe':
        dia = run.get('diameter')
        if not _num(dia) or dia <= 0:
            bad.append('a positive "diameter" (metres)')
    else:
        sz = run.get('size')
        if not (isinstance(sz, list) and len(sz) == 2 and all(_num(x) and x > 0 for x in sz)):
            bad.append('a "size" [width, height] (metres)')
    for end, k in (('from', frm), ('to', to)):
        if k not in places or k == layout.SITE_FEEDS:
            bad.append(f'"{end}" naming an element or fixture')
    if not isinstance(path, list) or len(path) < 2 or not all(_vec(v) for v in path):
        bad.append('a "path" of at least two [x, y, z] points')
    if bad:
        errors.append(f'{where}: needs ' + ', '.join(bad))
        return False
    return True


def _in(place, rooms, frame):
    """A place moved into another room's coordinates."""
    o, f = rooms[place['room']]['origin'], rooms[frame]['origin']
    return dict(place, at=tuple(a + b - c for a, b, c in zip(place['at'], o, f)))


def _runs(top, rooms, places, errors):
    runs, names = [], set()
    for list_name, kinds in (('pipes', 'pipe'), ('ducts', 'duct')):
        items = top.get(list_name, [])
        if not isinstance(items, list):
            errors.append(f'document: {layout.EXT_PLACE} "{list_name}" must be a list')
            continue
        for i, run in enumerate(items):
            where = f'document {list_name}[{i}]'
            if not isinstance(run, dict):
                errors.append(f'{where}: must be an object')
                continue
            name = run.get('name')
            if not isinstance(name, str) or not name or name in names:
                errors.append(f'{where}: needs a unique "name"')
                continue
            names.add(name)
            where = f'{kinds} run {name!r}'
            if not _check_run(where, run, rooms, places, kinds, errors):
                continue
            room, frm, to = run['room'], run['from'], run['to']
            pts = [tuple(float(c) for c in v) for v in run['path']]
            legs, ok = [], True
            for a, b in zip(pts, pts[1:]):
                mv = [j for j in range(3) if abs(a[j] - b[j]) > 1e-9]
                if len(mv) != 1:
                    errors.append(f'{where}: leg {a} -> {b} must run along one axis (x, y or z)')
                    ok = False
                    break
                legs.append((a, b, 'XYZ'[mv[0]]))
            for j in range(len(legs) - 1):
                if legs[j][2] == legs[j + 1][2]:
                    errors.append(f'{where}: two legs in a row along {legs[j][2]}: join them into one')
                    ok = False
            if ok:
                for end, k, pt in (('start', frm, pts[0]), ('end', to, pts[-1])):
                    gap = _near_body(pt, _in(places[k], rooms, room))
                    if gap > TOUCH:
                        errors.append(f'{where}: the {end} {pt} is {gap:.2f} m from {k}; it must touch its body')
                        ok = False
            if not ok:
                continue
            parts = []
            for j, (a, b, axis) in enumerate(legs):
                parts.append({'key': f'{name}/segment-{j + 1}', 'kind': 'segment', 'start': a, 'end': b, 'axis': axis})
                if j < len(legs) - 1:
                    parts.append({'key': f'{name}/bend-{j + 1}', 'kind': 'bend', 'start': b, 'end': b, 'axis': None,
                                  'axes': (axis, legs[j + 1][2])})
            r = {'name': name, 'system': run['system'], 'kind': kinds, 'room': room, 'from': frm, 'to': to,
                 'parts': parts}
            if kinds == 'pipe':
                r['radius'] = float(run['diameter']) / 2
            else:
                r['section'] = (float(run['size'][0]), float(run['size'][1]))
            runs.append(r)
    return runs


def _front(place, rooms):
    depth = rooms[place['room']]['size'][1]
    return 1.0 if place['at'][1] < depth / 2 else -1.0       # facing into the room, away from the nearer wall


def build(doc, rooms, places, elements):
    """Walls, openings, roofs, fixtures, runs and models; returns (geo, errors).
    geo['walls']: [{'key', 'room', 'side', 'axis', 'at' (centre of base, room coordinates), 'size', 'shared',
        'openings', 'mesh'}]
    geo['fixtures']: {key: {'entity', 'type', 'display', 'room', 'at', 'size', 'parts', 'bodies', 'wall' (doors and
        windows: the wall key), 'opening': (centre of base, size) of the hole}}
    geo['roofs']: [{'key', 'name', 'kind', 'room', 'at', 'size', 'mesh'}]
    geo['runs']: [{'name', 'system', 'kind': 'pipe'|'duct', 'room', 'radius' | 'section', 'from', 'to', 'parts'}],
        each part {'key', 'kind': 'segment'|'bend', 'start', 'end' (room coordinates; equal for a bend), 'axis'}
    geo['models']: {element key: parts (models.py)}, the site's feed mast included;
    geo['bodies']: {element key: {material: mesh}} of the same models, without the mast (the site has no body);
    geo['systems']: {name: (IFC type, long name)} of the systems in use."""
    errors = []
    top = layout._ext(doc) or {}
    wall = dict(WALL_DEFAULT)
    wv = top.get('walls')
    if wv is not None:
        if not isinstance(wv, dict) or any(not _num(wv.get(k, 1)) or wv.get(k, 1) <= 0 for k in ('height', 'thickness')):
            errors.append(f'document: {layout.EXT_PLACE} "walls" needs a positive "height" and "thickness" (metres)')
        else:
            wall.update({k: float(v) for k, v in wv.items() if k in wall})
    h, T = wall['height'], wall['thickness']
    flags = {n: ((top.get('rooms') or {}).get(n) or {}) for n in rooms}
    walls, lookup = _walls(rooms, flags, h, T, errors)

    # fixtures from the point file
    fixtures = {}
    for i, f in enumerate(top.get('fixtures', []) or []):
        where = f'document fixtures[{i}]'
        name = f.get('name') if isinstance(f, dict) else None
        if not isinstance(name, str) or not name or name in fixtures or name in places:
            errors.append(f'{where}: needs a unique "name"')
            continue
        if f.get('room') not in rooms or not _vec(f.get('at')) or not _vec(f.get('size')) or \
                not isinstance(f.get('entity'), str) or not f['entity'].startswith('Ifc'):
            errors.append(f'{where}: needs "entity", "room" (of the layout), "at" [x, y, z] and "size" [w, d, h]')
            continue
        fixtures[name] = {'entity': f['entity'], 'type': f.get('type') or 'NOTDEFINED', 'display': f.get('display') or name,
                          'room': f['room'], 'at': tuple(float(x) for x in f['at']),
                          'size': tuple(float(x) for x in f['size']), 'shape': 'box', 'turn': f.get('turn', 0),
                          'style': f.get('style')}

    # doors (point file) and windows (glazing ratio) in the walls
    def opening(n, side, u, w, z0, z1, kind, style, name):
        for wl in lookup.get((n, side), []):
            r = rooms[n]
            if wl['room'] != n:              # a partition made by the neighbour: its coordinates are the neighbour's
                o, o2 = r['origin'], rooms[wl['room']]['origin']
                u_w = u + ((o[0] - o2[0]) if wl['axis'] == 'X' else (o[1] - o2[1]))
            else:
                u_w = u
            L = wl['size'][0] if wl['axis'] == 'X' else wl['size'][1]
            if wl['u0'] + 0.05 <= u_w - w / 2 and u_w + w / 2 <= wl['u0'] + L - 0.05:
                c = u_w - wl['u0'] - L / 2
                wl['openings'].append({'u': c, 'w': w, 'z0': z0, 'z1': z1, 'name': name})
                t = wl['size'][1] if wl['axis'] == 'X' else wl['size'][0]
                ax, ay, _ = wl['at']
                at = (ax + c, ay, z0) if wl['axis'] == 'X' else (ax, ay + c, z0)
                size = (w, t, z1 - z0)
                fixtures[name] = {'entity': 'IfcDoor' if kind == 'door' else 'IfcWindow',
                                  'type': 'DOOR' if kind == 'door' else 'WINDOW',
                                  'display': ('Door' if kind == 'door' else 'Window') + f' ({wl["room"]}, {wl["side"]})',
                                  'room': wl['room'], 'at': at, 'size': size, 'shape': 'box',
                                  'turn': 0 if wl['axis'] == 'X' else 90, 'style': style, 'wall': wl['key']}
                return True
        return False

    doors = top.get('doors', []) or []
    for i, dr in enumerate(doors):
        where = f'document doors[{i}]'
        if not isinstance(dr, dict) or dr.get('room') not in rooms or dr.get('side') not in SIDES or \
                not all(_num(dr.get(k)) for k in ('at', 'width', 'height')) or not isinstance(dr.get('name'), str):
            errors.append(f'{where}: needs "name", "room", "side", "at", "width" and "height"')
            continue
        if not opening(dr['room'], dr['side'], float(dr['at']), float(dr['width']), 0.0, float(dr['height']), 'door',
                       dr.get('style'), dr['name']):
            errors.append(f'{where}: no wall of {dr["room"]} ({dr["side"]}) has room for it')
    door_spans = {}
    for wl in walls:
        door_spans[wl['key']] = [(o['u'] - o['w'] / 2 - 0.4, o['u'] + o['w'] / 2 + 0.4) for o in wl['openings']]
    for wl in walls:
        g = flags.get(wl['room'], {}).get('glazing')
        if wl['shared'] or not _num(g) or g <= 0:
            continue
        L = wl['size'][0] if wl['axis'] == 'X' else wl['size'][1]
        inner = L - 2 * T if L > 4 * T else L
        n = max(1, round(inner / 3.0))
        width = min(g * inner * h / (HEAD - SILL) / n, inner / n - 0.5)
        for i in range(n):
            c = -inner / 2 + inner * (i + 0.5) / n
            if any(a < c + width / 2 and c - width / 2 < b for a, b in door_spans[wl['key']]):
                continue
            wl['openings'].append({'u': c, 'w': width, 'z0': SILL, 'z1': HEAD, 'name': f'{wl["key"]}/window-{i + 1}'})
            ax, ay, _ = wl['at']
            t = wl['size'][1] if wl['axis'] == 'X' else wl['size'][0]
            fixtures[f'{wl["key"]}/window-{i + 1}'] = {
                'entity': 'IfcWindow', 'type': 'WINDOW', 'display': f'Window ({wl["room"]}, {wl["side"]})',
                'room': wl['room'], 'at': (ax + c, ay, SILL) if wl['axis'] == 'X' else (ax, ay + c, SILL),
                'size': (width, t, HEAD - SILL), 'shape': 'box', 'turn': 0 if wl['axis'] == 'X' else 90,
                'style': None, 'wall': wl['key']}
    for wl in walls:
        wl['mesh'] = _wall_mesh(wl)

    # roofs
    roofs = []
    for i, rf in enumerate(top.get('roofs', []) or []):
        where = f'document roofs[{i}]'
        cv = rf.get('covers') if isinstance(rf, dict) else None
        if not isinstance(rf, dict) or rf.get('room') not in rooms or rf.get('kind') not in ('gable', 'flat') or \
                not (isinstance(cv, list) and len(cv) == 4 and all(_num(x) for x in cv)) or not _num(rf.get('base')):
            errors.append(f'{where}: needs "name", "room", "kind" gable|flat, "covers" [x0, y0, x1, y1] and "base"')
            continue
        o = float(rf.get('overhang', 0.0))
        x0, y0, x1, y1 = cv
        w, d = x1 - x0 + 2 * o, y1 - y0 + 2 * o
        if rf['kind'] == 'gable':
            rise = d / 2 * float(rf.get('pitch', 1 / 3))
            mesh, size = gable_mesh(w, d, rise), (w, d, rise)
            mesh = moved(mesh, 0, 0, 0)
        else:
            th = float(rf.get('thickness', 0.25))
            mesh, size = box_mesh(w, d, th), (w, d, th)
        roofs.append({'key': f'roof/{rf.get("name", i)}', 'name': rf.get('name', f'roof-{i + 1}'), 'kind': rf['kind'],
                      'room': rf['room'], 'at': ((x0 + x1) / 2, (y0 + y1) / 2, float(rf['base'])), 'size': size,
                      'mesh': mesh})

    allp = dict(places)
    allp.update(fixtures)
    runs = _runs(top, rooms, allp, errors)

    # where the pipe runs end on elements and fixtures, in their own coordinates: the models grow a nozzle there
    ends = {}
    for run in runs:
        if run['kind'] != 'pipe':
            continue
        first, last = run['parts'][0], run['parts'][-1]
        for k, pt, axis in ((run['from'], first['start'], first['axis']), (run['to'], last['end'], last['axis'])):
            p = _in(allp[k], rooms, run['room'])
            ends.setdefault(k, []).append((tuple(a - b for a, b in zip(pt, p['at'])), axis, run['radius']))
    models_, bodies = {}, {}
    for k, p in places.items():
        entity, ptype = ('IfcCommunicationsAppliance', 'GATEWAY') if k == layout.GATEWAY else \
            ('IfcSite', None) if k == layout.SITE_FEEDS else (elements[k]['entity'], elements[k]['type'])
        models_[k] = models.parts(entity, ptype, p, _front(p, rooms), ends.get(k, ()))
        if k != layout.SITE_FEEDS:
            bodies[k] = models.by_material(models_[k])
    for k, f in fixtures.items():
        place = dict(f)
        if f['turn'] == 90:                      # built along X, then turned a quarter about Z
            place['size'] = (f['size'][1], f['size'][0], f['size'][2])
        loc = [(models.unturn(e[0]) if f['turn'] == 90 else e[0], models.unturn_axis(e[1]) if f['turn'] == 90 else e[1],
                e[2]) for e in ends.get(k, ())]
        ps = models.fixture_parts(f['entity'], f['type'], place, _front(f, rooms) if f['turn'] == 0 else 1.0, loc,
                                  f.get('style'))
        f['parts'] = models.turn(ps) if f['turn'] == 90 else ps
        f['bodies'] = models.by_material(f['parts'])
    used = {r['system'] for r in runs}
    return {'walls': walls, 'fixtures': fixtures, 'roofs': roofs, 'runs': runs, 'models': models_, 'bodies': bodies,
            'wall': wall, 'systems': {s: SYSTEMS[s] for s in SYSTEMS if s in used}}, errors


def part_origin(part):
    """Where a run part's own coordinates start (room coordinates): the lower end of a segment, a bend's centre."""
    a, b = part['start'], part['end']
    return tuple(min(x, y) for x, y in zip(a, b))


def duct_dims(axis, section):
    """A duct leg's box (x, y, z sizes) for its axis and section [width, height]: the height stays vertical."""
    w, ht = section
    return {'X': (None, w, ht), 'Y': (w, None, ht), 'Z': (w, ht, None)}[axis]


def part_size(part, run):
    """A duct part's box size (x, y, z): a leg along its axis; a bend the box covering both legs' sections."""
    if part['kind'] == 'segment':
        length = max(abs(x - y) for x, y in zip(part['start'], part['end']))
        d = list(duct_dims(part['axis'], run['section']))
        d['XYZ'.index(part['axis'])] = length
        return tuple(d)
    a, b = (duct_dims(ax, run['section']) for ax in part['axes'])
    return tuple(max(x or 0, y or 0) for x, y in zip(a, b))


def part_mesh(part, run_or_radius):
    """A run part's mesh in its own coordinates (part_origin): pipes as cylinders and spheres, ducts as boxes."""
    if isinstance(run_or_radius, dict) and run_or_radius.get('kind') == 'duct':
        sx, sy, sz = part_size(part, run_or_radius)
        if part['kind'] == 'bend':
            return moved(box_mesh(sx, sy, sz), 0, 0, -sz / 2)
        m = box_mesh(sx, sy, sz)
        # own coordinates start at the lower end of the leg, on its centre line
        return moved(m, sx / 2 if part['axis'] == 'X' else 0, sy / 2 if part['axis'] == 'Y' else 0,
                     0 if part['axis'] == 'Z' else -sz / 2)
    radius = run_or_radius['radius'] if isinstance(run_or_radius, dict) else run_or_radius
    if part['kind'] == 'bend':
        return sphere_mesh(radius)
    length = max(abs(x - y) for x, y in zip(part['start'], part['end']))
    return along(cylinder_mesh(radius, length), part['axis'])


def connections(run):
    """The run's flow, port to port: [(upstream owner, its port point), (downstream owner, its port point)] pairs.
    Owners are element keys or run part keys; points in room coordinates."""
    ends = [(run['from'], run['parts'][0]['start'])]
    for p in run['parts']:
        ends += [(p['key'], p['start']), (p['key'], p['end'])]
    ends.append((run['to'], run['parts'][-1]['end']))
    return [(ends[i], ends[i + 1]) for i in range(0, len(ends), 2)]
