"""Parametric low-poly models of the plant's equipment, by code (used by geometry.py).

Each element gets a model built from its IFC class and predefined type, sized to its place (layout.py): boxes,
cylinders and spheres, each with a material. Every part stays inside the element's bounding box, so the layout and
the pipe routes (which touch the box) still hold. Where a pipe run ends on an element, the model grows a nozzle with a
flange out to the pipe's end, so the pipe visibly connects.

Coordinates: the element's own (the centre of its base at the origin, Z up, metres). "front" is the side facing into
the room along Y (+1 or -1): wall-mounted things face away from their wall.

The same parts become IFC 4.3 triangulated face sets and IFCX meshes (one per material, ifcgen.py) and USD Mesh prims
(usdgen.py), so the three formats show the same model. The "status" part is a small lamp that gateway/usdd colours
by the element's status.

SPDX-License-Identifier: Apache-2.0
"""
import math

# material -> sRGB colour (0..1): muted, so the status colours stand out
MATERIALS = {
    'casing': (0.80, 0.82, 0.84), 'panel': (0.66, 0.70, 0.74), 'frame': (0.34, 0.37, 0.41),
    'dark': (0.15, 0.16, 0.18), 'metal': (0.60, 0.63, 0.66), 'pump': (0.72, 0.24, 0.20),
    'motor': (0.25, 0.41, 0.58), 'meter': (0.22, 0.46, 0.66), 'screen': (0.10, 0.32, 0.38),
    'accent': (0.93, 0.64, 0.16), 'white': (0.92, 0.92, 0.90), 'light': (1.00, 0.93, 0.72),
    'concrete': (0.60, 0.60, 0.58), 'tank': (0.83, 0.86, 0.82), 'status': (0.62, 0.62, 0.62),
    'glass': (0.55, 0.74, 0.86), 'wood': (0.62, 0.47, 0.32), 'leaf': (0.33, 0.52, 0.30), 'bark': (0.40, 0.30, 0.22),
    'paving': (0.56, 0.56, 0.54), 'fence': (0.32, 0.36, 0.34), 'duct': (0.72, 0.75, 0.78),
}
TRANSPARENCY = {'glass': 0.65}        # the rest are opaque
LAMP = 'status'


def _r(x):
    v = round(x, 4)
    return 0.0 if v == 0 else v


# ---- meshes of the three primitives, centred on the origin ----

def _box(w, d, h):
    p = [(-w / 2, -d / 2, -h / 2), (w / 2, -d / 2, -h / 2), (w / 2, d / 2, -h / 2), (-w / 2, d / 2, -h / 2),
         (-w / 2, -d / 2, h / 2), (w / 2, -d / 2, h / 2), (w / 2, d / 2, h / 2), (-w / 2, d / 2, h / 2)]
    t = [(0, 2, 1), (0, 3, 2), (4, 5, 6), (4, 6, 7), (0, 1, 5), (0, 5, 4), (1, 2, 6), (1, 6, 5),
         (2, 3, 7), (2, 7, 6), (3, 0, 4), (3, 4, 7)]
    return p, t


def _cyl(r, length, axis, n):
    ring = [(r * math.cos(2 * math.pi * i / n), r * math.sin(2 * math.pi * i / n)) for i in range(n)]
    lo, hi = -length / 2, length / 2
    p = [(x, y, lo) for x, y in ring] + [(x, y, hi) for x, y in ring] + [(0, 0, lo), (0, 0, hi)]
    b, top = 2 * n, 2 * n + 1
    t = []
    for i in range(n):
        j = (i + 1) % n
        t += [(i, j, n + j), (i, n + j, n + i), (b, j, i), (top, n + i, n + j)]
    if axis == 'X':                       # cyclic swaps of the axes: rotations, so the faces stay outward
        p = [(z, x, y) for x, y, z in p]
    elif axis == 'Y':
        p = [(y, z, x) for x, y, z in p]
    return p, t


def _sphere(r, lat=4, lon=8):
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
    return p, t


def part_mesh(part):
    """The part's triangle mesh in the element's coordinates."""
    k = part['prim']
    if k == 'box':
        pts, tris = _box(*part['size'])
    elif k == 'cylinder':
        pts, tris = _cyl(part['radius'], part['length'], part['axis'], part.get('sides', 12))
    else:
        pts, tris = _sphere(part['radius'])
    cx, cy, cz = part['centre']
    return [(_r(x + cx), _r(y + cy), _r(z + cz)) for x, y, z in pts], tris


def merge(meshes):
    pts, tris = [], []
    for p, t in meshes:
        n = len(pts)
        pts += p
        tris += [(a + n, b + n, c + n) for a, b, c in t]
    return pts, tris


def by_material(parts):
    """{material: one mesh of all its parts}, in the order the materials first appear."""
    out = {}
    for p in parts:
        out.setdefault(p['mat'], []).append(part_mesh(p))
    return {m: merge(ms) for m, ms in out.items()}


def turn(parts):
    """The parts turned a quarter anticlockwise about Z: (x, y) -> (-y, x); X-axis cylinders become Y and back."""
    out = []
    for p in parts:
        q = dict(p)
        x, y, z = p['centre']
        q['centre'] = (-y, x, z)
        if p['prim'] == 'box':
            w, d, h = p['size']
            q['size'] = (d, w, h)
        elif p['prim'] == 'cylinder':
            q['axis'] = {'X': 'Y', 'Y': 'X'}.get(p['axis'], p['axis'])
        out.append(q)
    return out


def unturn(pt):
    """A point turned a quarter clockwise about Z (the inverse of turn)."""
    x, y, z = pt
    return (y, -x, z)


def unturn_axis(axis):
    return {'X': 'Y', 'Y': 'X'}.get(axis, axis)


# ---- the builders ----

def box(mat, cx, cy, cz, w, d, h):
    return {'prim': 'box', 'mat': mat, 'centre': (cx, cy, cz), 'size': (w, d, h)}


def cyl(mat, cx, cy, cz, r, length, axis='Z', sides=12):
    return {'prim': 'cylinder', 'mat': mat, 'centre': (cx, cy, cz), 'radius': r, 'length': length, 'axis': axis,
            'sides': sides}


def ball(mat, cx, cy, cz, r):
    return {'prim': 'sphere', 'mat': mat, 'centre': (cx, cy, cz), 'radius': r}


def lamp(x, y, z, r):
    return ball(LAMP, x, y, z, r)


def nozzles(ends, depth, h, mat='metal', flange=True):
    """A stub from each pipe end into the body along the pipe, with a flange at the end.
    ends: [(point, axis, radius)] in the element's coordinates; depth(point, axis) -> stub length; h: the height."""
    out = []
    for pt, axis, r in ends:
        i = 'XYZ'.index(axis)
        inward = 1.0 if pt[i] < (0, 0, h / 2)[i] else -1.0          # towards the middle of the body
        length = max(0.04, depth(pt, axis))
        c = list(pt)
        c[i] += inward * length / 2
        out.append(cyl(mat, *c, r * 1.15, length, axis))
        if flange:
            c = list(pt)
            c[i] += inward * 0.015
            out.append(cyl(mat, *c, r * 1.9, 0.03, axis))
    return out


def air_handler(w, d, h, front, ends):
    collar, base = min(0.22, h * 0.12), 0.1
    hc = h - base - collar
    cz = base + hc / 2
    f = front
    P = [box('frame', 0, y, base / 2, w, 0.1, base) for y in (-(d / 2 - 0.05), d / 2 - 0.05)]
    P.append(box('casing', 0, 0, cz, w - 0.06, d - 0.06, hc))
    for i in range(5):                                       # section joints, the ends included
        x = -w / 2 + 0.02 + (w - 0.04) * i / 4
        P.append(box('frame', x, 0, cz, 0.04, d - 0.02, hc))
    sec = (w - 0.04) / 4
    for i in (0, 2):                                         # access doors on the front: filter and fan sections
        x = -w / 2 + 0.02 + sec * (i + 0.5)
        P.append(box('panel', x, f * (d / 2 - 0.025), cz, sec - 0.2, 0.03, hc - 0.3))
        P.append(box('accent', x + sec / 2 - 0.2, f * (d / 2 - 0.01), cz, 0.03, 0.02, 0.18))
    fx = -w / 2 + 0.02 + sec * 2.5                           # fan section: the fan bell behind a grille
    P.append(cyl('dark', fx, f * (d / 2 - 0.02), cz, min(hc, sec) * 0.32, 0.04, 'Y', 16))
    for j in range(5):                                       # intake louvres at the west end
        P.append(box('frame', -w / 2 + 0.015, 0, base + 0.2 + j * (hc - 0.4) / 4, 0.03, d * 0.6, 0.04))
    for x in (-w / 4, w / 4):                                # duct collars on the roof: return and supply
        P.append(box('metal', x, 0, h - collar / 2, w * 0.22, d * 0.55, collar))
    P += nozzles(ends, lambda pt, ax: 0.14, h)
    P.append(lamp(w / 2 - 0.12, f * (d / 2 - 0.12), h - collar + 0.05, 0.05))
    return P


def pump(w, d, h, front, ends):
    zc = ends[0][0][2] if ends else h * 0.5
    rv = min(0.22, zc - 0.1, h * 0.32)
    rm = rv * 0.68
    P = [box('concrete', 0, 0, 0.04, w * 0.9, d * 0.8, 0.08), box('frame', 0, 0, 0.105, w * 0.85, d * 0.55, 0.05)]
    P.append(cyl('pump', 0, -d * 0.06, zc, rv, d * 0.26, 'Y', 16))                  # volute
    my = d / 2 - 0.04 - d * 0.19
    P.append(cyl('motor', 0, my, zc, rm, d * 0.38, 'Y', 12))                       # motor
    for k in (-1, 0, 1):
        P.append(cyl('motor', 0, my + k * d * 0.1, zc, rm * 1.1, 0.025, 'Y', 12))  # cooling fins
    P.append(cyl('dark', 0, d / 2 - 0.02, zc, rm * 0.9, 0.04, 'Y', 12))            # fan cowl
    P.append(box('frame', 0, my, (0.13 + zc - rm) / 2, rm * 1.2, d * 0.3, zc - rm - 0.13))  # pedestal
    P.append(box('dark', 0, my, zc + rm + 0.04, 0.12, 0.1, 0.08))                  # terminal box
    P += nozzles(ends, lambda pt, ax: abs(pt['XYZ'.index(ax)]) - rv * 0.5, h, 'pump')
    P.append(lamp(0, my, zc + rm + 0.11, min(0.035, h - zc - rm - 0.11)))
    return P


def inline_meter(w, d, h, front, ends):
    zc = ends[0][0][2] if ends else h / 2
    r = ends[0][2] if ends else min(d, h) * 0.15
    P = nozzles(ends, lambda pt, ax: abs(pt['XYZ'.index(ax)]), h) if ends else \
        [cyl('metal', 0, 0, zc, r * 1.15, w, 'X')]
    P.append(cyl('meter', 0, 0, zc, min(r * 1.7, d / 2 - 0.01), w * 0.42, 'X', 12))
    top = min(h, zc + r * 1.7 + 0.16)
    P.append(cyl('metal', 0, 0, (zc + top - 0.1) / 2, 0.025, top - 0.1 - zc, 'Z', 8))
    P.append(box('meter', 0, 0, top - 0.05, 0.16, min(0.12, d - 0.02), 0.1))
    P.append(box('screen', 0, front * (min(0.12, d - 0.02) / 2 + 0.003), top - 0.05, 0.09, 0.006, 0.05))
    P.append(lamp(0.065, 0, top - 0.015, 0.012))
    return P


def cabinet(w, d, h, front, ends, kind):
    """Wall boxes and floor cabinets: the energy meters, the controller, the UPS."""
    f = front
    back = d * (0.75 if kind != 'ups' else 0.9)
    y0 = -f * (d - back) / 2                                  # the body against the wall, its door to the front
    mat = 'dark' if kind == 'ups' else 'white'
    plinth = 0.08 if kind == 'ups' else 0.0
    P = [box(mat, 0, y0, plinth + (h - plinth) / 2, w, back, h - plinth)]
    if plinth:
        P.append(box('frame', 0, y0, plinth / 2, w * 0.96, back * 0.96, plinth))
    fy = y0 + f * (back / 2 + 0.01)
    P.append(box('panel' if kind != 'ups' else 'frame', 0, fy, plinth + (h - plinth) / 2, w * 0.9, 0.02,
                 (h - plinth) * 0.92))
    sy = fy + f * 0.012
    P.append(box('screen', 0, sy, h * 0.72, w * 0.5, 0.008, h * 0.12))              # display
    if kind == 'ups':
        for j in range(5):                                                          # vents
            P.append(box('dark', 0, sy, plinth + 0.1 + j * 0.07, w * 0.6, 0.008, 0.03))
    else:
        for x in (-w * 0.12, w * 0.12):                                             # buttons
            P.append(box('accent' if kind == 'controller' else 'frame', x, sy, h * 0.55, w * 0.08, 0.008, h * 0.04))
        P.append(cyl('frame', -w * 0.25, y0, 0.02, min(w, back) * 0.08, 0.04, 'Z', 8))   # cable glands
        P.append(cyl('frame', w * 0.25, y0, 0.02, min(w, back) * 0.08, 0.04, 'Z', 8))
    P.append(lamp(w * 0.32, sy, h * 0.86, min(0.02, w * 0.05)))
    return P


def tank(w, d, h, front, ends):
    R = w / 2
    P = [cyl('concrete', 0, 0, 0.075, R, 0.15, 'Z', 20)]
    shell = h - 0.15 - 0.3
    P.append(cyl('tank', 0, 0, 0.15 + shell / 2, R * 0.95, shell, 'Z', 20))
    for k in (0.2, 0.55, 0.9):                                                      # hoops
        P.append(cyl('frame', 0, 0, 0.15 + shell * k, R * 0.97, 0.05, 'Z', 20))
    P.append(cyl('tank', 0, 0, 0.15 + shell + 0.05, R * 0.97, 0.1, 'Z', 20))       # roof, stepped
    P.append(cyl('tank', 0, 0, 0.15 + shell + 0.15, R * 0.6, 0.1, 'Z', 16))
    P.append(cyl('frame', R * 0.3, 0, 0.15 + shell + 0.225, 0.25, 0.05, 'Z', 10))  # hatch
    ly = -front * (R - 0.04)                                                        # ladder on the front
    for x in (-0.2, 0.2):
        P.append(box('metal', x, ly, h * 0.5 - 0.05, 0.04, 0.04, h - 0.25))
    for j in range(int((h - 0.6) / 0.3)):
        P.append(box('metal', 0, ly, 0.45 + j * 0.3, 0.4, 0.03, 0.03))
    P.append(lamp(-R * 0.3, 0, 0.15 + shell + 0.25, 0.05))
    return P


def sensor(w, d, h, front, ptype):
    f = front
    P = []
    if ptype == 'MOISTURESENSOR':                                                   # a puck on the floor
        P += [cyl('white', 0, 0, h * 0.15, w * 0.45, h * 0.3, 'Z', 12), cyl('dark', 0, 0, h * 0.32, w * 0.3, h * 0.04, 'Z', 12),
              cyl('dark', w * 0.3, 0, h * 0.65, 0.008, h * 0.7, 'Z', 6)]
        P.append(lamp(-w * 0.2, 0, h * 0.38, w * 0.06))
        return P
    if ptype == 'PRESSURESENSOR':                                                   # a transmitter on a stem
        P += [cyl('metal', 0, 0, h * 0.2, w * 0.08, h * 0.4, 'Z', 8),
              cyl('white', 0, 0, h * 0.62, w * 0.42, d * 0.35, 'Y', 12),
              cyl('dark', 0, f * d * 0.18, h * 0.62, w * 0.3, 0.004, 'Y', 12)]
        P.append(lamp(0, 0, h * 0.62 + w * 0.42 - 0.012, 0.012))
        return P
    P.append(box('white', 0, -f * d * 0.2, h * 0.55, w * 0.8, d * 0.5, h * 0.7))    # housing on its back plate
    P.append(box('panel', 0, -f * d * 0.45, h * 0.55, w, d * 0.1, h * 0.9))
    if ptype == 'TEMPERATURESENSOR':
        P.append(cyl('metal', 0, -f * d * 0.2, h * 0.1, w * 0.06, h * 0.2, 'Z', 6))   # probe
    elif ptype == 'MOVEMENTSENSOR':
        P.append(ball('dark', 0, f * d * 0.1, h * 0.5, w * 0.22))                     # lens
    elif ptype == 'LEVELSENSOR':
        P.append(cyl('dark', w * 0.25, -f * d * 0.2, h * 0.95, 0.01, h * 0.1, 'Z', 6))  # antenna stub
    P.append(lamp(w * 0.25, f * d * 0.05, h * 0.8, w * 0.07))
    return P


def actuator(w, d, h, front):
    P = [cyl('metal', 0, 0, h * 0.15, w * 0.1, h * 0.3, 'Z', 8),                     # spindle to the valve
         box('accent', 0, 0, h * 0.62, w * 0.9, d * 0.7, h * 0.65),
         cyl('dark', 0, front * d * 0.36, h * 0.62, w * 0.22, 0.02, 'Y', 12)]         # position dial
    P.append(lamp(w * 0.3, 0, h - 0.02, 0.02))
    return P


def light(w, d, h):
    return [cyl('white', 0, 0, h * 0.7, w / 2, h * 0.6, 'Z', 16), cyl('light', 0, 0, h * 0.2, w / 2 * 0.88, h * 0.4, 'Z', 16),
            lamp(0, 0, h * 0.95, min(0.02, h * 0.05))]


def jalousie(w, d, h):
    P = [box('frame', 0, 0, h - 0.04, w, d, 0.08)]
    n = max(4, int((h - 0.1) / 0.09))
    for j in range(n):
        P.append(box('white', 0, 0, 0.03 + j * (h - 0.12) / n, w * 0.98, d * 0.8, 0.015))
    for x in (-w * 0.3, w * 0.3):
        P.append(box('dark', x, 0, (h - 0.08) / 2, 0.006, d * 0.85, h - 0.08))       # ladder cords
    P.append(lamp(w / 2 - 0.03, 0, h - 0.04, 0.012))
    return P


def gateway(w, d, h, front):
    return [box('dark', 0, 0, h / 2, w, d, h * 0.9),
            box('white', 0, 0, h * 0.93, w * 0.92, d * 0.9, h * 0.14),
            box('metal', w * 0.45, 0, h * 0.4, w * 0.1, d * 0.5, h * 0.5),            # ports
            lamp(-w * 0.35, front * d * 0.3, h * 0.95, min(0.005, h * 0.1))]


def mast(w, d, h):
    return [cyl('metal', 0, 0, h * 0.45, w * 0.25, h * 0.9, 'Z', 8),
            box('white', 0, 0, h * 0.93, w * 0.9, w * 0.9, h * 0.04),                 # weather station head
            ball('white', 0, 0, h * 0.97, w * 0.3),
            cyl('dark', w * 0.35, 0, h * 0.95, w * 0.05, h * 0.1, 'Z', 6),
            lamp(-w * 0.3, 0, h * 0.9, w * 0.1)]


def plain(shape, w, d, h):
    if shape == 'box':
        return [box('casing', 0, 0, h / 2, w, d, h), lamp(0, 0, h - 0.02, min(0.02, w / 4, d / 4))]
    return [cyl('casing', 0, 0, h / 2, w / 2, h, 'Z', 16), lamp(0, 0, h - 0.02, min(0.02, w / 4))]


def chiller(w, d, h, front, ends):
    """An air-cooled chiller on its pad: casing, condenser coils down the long sides, fans on top, control panel."""
    pad = 0.15
    P = [box('concrete', 0, 0, pad / 2, w, d, pad), box('frame', 0, 0, pad + 0.05, w * 0.96, d * 0.9, 0.1)]
    body = h - pad - 0.1 - 0.12
    z0 = pad + 0.1
    P.append(box('casing', 0, 0, z0 + body / 2, w * 0.94, d * 0.8, body))
    for side in (-1, 1):                                                         # coils behind slats
        for j in range(8):
            P.append(box('frame', -w * 0.4 + j * w * 0.8 / 7, side * d * 0.41, z0 + body * 0.55, 0.03, 0.02, body * 0.8))
    n = max(1, round(w / 1.1))
    for i in range(n):                                                           # fans with their guards
        x = -w * 0.47 + w * 0.94 * (i + 0.5) / n
        P.append(cyl('dark', x, 0, z0 + body + 0.03, min(d * 0.36, w / n * 0.42), 0.06, 'Z', 16))
        P.append(cyl('metal', x, 0, z0 + body + 0.09, min(d * 0.36, w / n * 0.42) * 0.25, 0.06, 'Z', 8))
    P.append(box('panel', -w * 0.47 + 0.2, front * d * 0.405, z0 + body * 0.6, 0.35, 0.03, body * 0.5))    # panel
    P += nozzles(ends, lambda pt, ax: 0.12, h)
    P.append(lamp(-w * 0.47 + 0.2, front * d * 0.43, z0 + body * 0.9, 0.04))
    return P


def door(w, d, h, style):
    """A door in its opening: frame and leaf (or two glass leaves for an entrance), handles."""
    P = [box('frame', x, 0, h / 2, 0.06, d, h) for x in (-w / 2 + 0.03, w / 2 - 0.03)]
    P.append(box('frame', 0, 0, h - 0.03, w, d, 0.06))
    if style == 'glass':
        for x in (-w / 4, w / 4):
            P += [box('frame', x, 0, (h - 0.06) / 2, w / 2 - 0.06, 0.05, h - 0.06),
                  box('glass', x, 0, (h - 0.06) / 2, w / 2 - 0.2, 0.06, h - 0.3)]
    else:
        n = 2 if w > 1.4 else 1
        for i in range(n):
            x = -w / 2 + 0.06 + (w - 0.12) * (i + 0.5) / n
            P.append(box('panel', x, 0, (h - 0.06) / 2, (w - 0.12) / n - 0.01, 0.05, h - 0.06))
            P.append(box('metal', x + (1 if i == 0 else -1) * ((w - 0.12) / n / 2 - 0.12), 0, 1.05, 0.12, 0.09, 0.03))
    return P


def window(w, d, h):
    return [box('frame', 0, 0, 0.03, w, d, 0.06), box('frame', 0, 0, h - 0.03, w, d, 0.06),
            box('frame', -w / 2 + 0.03, 0, h / 2, 0.06, d, h), box('frame', w / 2 - 0.03, 0, h / 2, 0.06, d, h),
            box('frame', 0, 0, h / 2, 0.05, d * 0.6, h - 0.1), box('glass', 0, 0, h / 2, w - 0.1, 0.02, h - 0.1)]


def air_terminal(w, d, h, ptype):
    P = [box('white', 0, 0, 0.02, w, d, 0.04), box('metal', 0, 0, h * 0.6, w * 0.55, d * 0.55, h * 0.8)]
    if ptype == 'DIFFUSER':                                                     # square rings
        P += [box('dark', 0, 0, 0.006, w * 0.7, d * 0.7, 0.012), box('white', 0, 0, 0.005, w * 0.45, d * 0.45, 0.012)]
    else:                                                                        # grille bars
        for j in range(6):
            P.append(box('dark', 0, -d * 0.35 + j * d * 0.7 / 5, 0.006, w * 0.8, 0.03, 0.012))
    return P


def valve(w, d, h, front, ends):
    zc = ends[0][0][2] if ends else h / 2
    P = nozzles(ends, lambda pt, ax: abs(pt['XYZ'.index(ax)]), h) if ends else [cyl('metal', 0, 0, zc, 0.05, w, 'X')]
    P.append(cyl('pump', 0, 0, zc, min(d, h) * 0.3, w * 0.35, 'X', 12))
    P.append(cyl('metal', 0, 0, (zc + h) / 2, 0.015, h - zc, 'Z', 6))
    P.append(cyl('accent', 0, 0, h - 0.015, min(w, d) * 0.3, 0.03, 'Z', 12))
    return P


def fence(w, d, h):
    along_x = w >= d
    L = w if along_x else d
    P = []
    n = max(1, int(L / 2.5))
    for i in range(n + 1):
        t = -L / 2 + 0.04 + (L - 0.08) * i / n
        P.append(box('fence', t if along_x else 0, 0 if along_x else t, h / 2, 0.08, 0.08, h))
    for z in (0.15, h - 0.08):
        P.append(box('fence', 0, 0, z, L if along_x else 0.04, 0.04 if along_x else L, 0.05))
    P.append(box('fence', 0, 0, h / 2, L if along_x else 0.01, 0.01 if along_x else L, h - 0.3))
    return P


def tree(w, d, h):
    r = min(w, d) / 2
    return [cyl('bark', 0, 0, h * 0.2, r * 0.08, h * 0.4, 'Z', 6), ball('leaf', 0, 0, h * 0.55, r * 0.95),
            ball('leaf', r * 0.15, -r * 0.1, h * 0.8, r * 0.65)]


def desk(w, d, h, front):
    f = front
    return [box('wood', 0, 0, h - 0.015, w, d, 0.03),
            box('frame', -w / 2 + 0.03, 0, (h - 0.03) / 2, 0.04, d * 0.9, h - 0.03),
            box('frame', w / 2 - 0.03, 0, (h - 0.03) / 2, 0.04, d * 0.9, h - 0.03),
            box('dark', 0, -f * d * 0.3, h + 0.2, w * 0.4, 0.03, 0.3), box('dark', 0, -f * d * 0.3, h + 0.03, 0.12, 0.08, 0.06),
            box('dark', 0, f * d * 0.2, 0.47, 0.42, d * 0.35, 0.06)]                                 # chair seat


def board(w, d, h, front, kind):
    """Floor-standing cabinets: the main switchboard (three doors) and the controls panel."""
    f = front
    P = [box('frame', 0, 0, 0.05, w, d, 0.1), box('white', 0, 0, 0.1 + (h - 0.1) / 2, w, d - 0.02, h - 0.1)]
    n = 3 if kind == 'SWITCHBOARD' else 1
    for i in range(n):
        x = -w / 2 + w * (i + 0.5) / n
        P.append(box('panel', x, f * (d / 2 - 0.005), 0.1 + (h - 0.1) / 2, w / n - 0.04, 0.012, h - 0.2))
        P.append(box('metal', x + w / n / 2 - 0.08, f * (d / 2 + 0.005), 1.1, 0.03, 0.02, 0.15))
    if kind != 'SWITCHBOARD':
        P.append(box('glass', 0, f * (d / 2 + 0.002), h * 0.75, w * 0.6, 0.008, h * 0.25))
    return P


def fixture_parts(entity, ptype, place, front=1.0, ends=(), style=None):
    """Models of the things without points (doors, windows, terminals, boards, site): no status lamp."""
    w, d, h = place['size']
    ends = list(ends)
    if entity == 'IfcDoor':
        return door(w, d, h, style)
    if entity == 'IfcWindow':
        return window(w, d, h)
    if entity == 'IfcAirTerminal':
        return air_terminal(w, d, h, ptype)
    if entity == 'IfcValve':
        return valve(w, d, h, front, ends)
    if entity in ('IfcElectricDistributionBoard', 'IfcUnitaryControlElement'):
        return board(w, d, h, front, ptype)
    if entity == 'IfcRailing':
        return fence(w, d, h)
    if entity == 'IfcGeographicElement':
        return tree(w, d, h)
    if entity == 'IfcFurniture':
        return desk(w, d, h, front)
    if entity == 'IfcSlab':
        return [box('paving', 0, 0, h / 2, w, d, h)]
    return [p for p in plain(place['shape'], w, d, h) if p['mat'] != LAMP]


def parts(entity, ptype, place, front=1.0, ends=()):
    """The model of one element: a list of parts (see box, cyl, ball), the lamp last."""
    w, d, h = place['size']
    ends = list(ends)
    if entity == 'IfcUnitaryEquipment':
        return air_handler(w, d, h, front, ends)
    if entity == 'IfcPump':
        return pump(w, d, h, front, ends)
    if entity == 'IfcFlowMeter' and ptype != 'ENERGYMETER':
        return inline_meter(w, d, h, front, ends)
    if entity == 'IfcFlowMeter' or entity in ('IfcController', 'IfcElectricFlowStorageDevice'):
        kind = {'IfcController': 'controller', 'IfcElectricFlowStorageDevice': 'ups'}.get(entity, 'meter')
        return cabinet(w, d, h, front, ends, kind) + nozzles(ends, lambda pt, ax: 0.1, h)
    if entity == 'IfcChiller':
        return chiller(w, d, h, front, ends)
    if entity == 'IfcTank':
        return tank(w, d, h, front, ends) + nozzles(ends, lambda pt, ax: 0.1, h)
    if entity == 'IfcSensor':
        return sensor(w, d, h, front, ptype)
    if entity == 'IfcActuator':
        return actuator(w, d, h, front)
    if entity == 'IfcLightFixture':
        return light(w, d, h)
    if entity == 'IfcShadingDevice':
        return jalousie(w, d, h)
    if entity == 'IfcCommunicationsAppliance':
        return gateway(w, d, h, front)
    if entity == 'IfcSite':
        return mast(w, d, h)
    return plain(place['shape'], w, d, h) + nozzles(ends, lambda pt, ax: 0.1, h)
