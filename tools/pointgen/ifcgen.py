"""IFC 4.3 model and IDS file for the gateway's points (used by pointgen.py).

Each piece of equipment in the point file becomes one IFC element, named after the equipment
(`$extensions` "io.github.helenkwok.ifc": entity, type, in). Points that are separate devices
(sensors, the valve actuator, the office light and blind) get their own element through the same
extension on the point; the control elements are linked to the equipment they serve with
IfcRelFlowControlElements. Every other point is a property of its equipment. Outside feeds
(entity IfcSite) are properties of the site.

Every point is a property set "QNXGW_Point_<equipment>/<point>" with its /dev/bms path, protocol,
locator, units, MQTT topics and limits, so a model viewer, IDS checker or twin can find the live
value. The IDS file checks the model against the point file: each element's class, predefined
type, container and point links.

Geometry (geometry.py): a triangulated body for every element, walls around the rooms, and the pipe runs of the
distribution systems (IfcPipeSegment, IfcPipeFitting) with their ports joined in flow order (IfcRelConnectsPorts) and
grouped in an IfcDistributionSystem. The layout and the pipe routes are schematic.

Only the Python standard library is used.
"""
import json
import os
import re
import time
import uuid

import geometry
import layout
import models
from xml.sax.saxutils import escape

EXT_IFC = 'io.github.helenkwok.ifc'
SCHEMA = 'IFC4X3_ADD2'
IFC_NS = uuid.UUID('5b7d2c1e-6f3a-4d58-9a43-1c2b8e0f7a61')   # GlobalIds from names, stable across runs
PSET_PREFIX = 'QNXGW_Point_'
# live state of a point, in the live model only (<site>-state.ifc, filled in by the twin updater in host/bento):
# PresentValue (IFCREAL or IFCBOOLEAN, by the point's type), Quality (IFCLABEL: ok, stale, comm-failure, ...) and
# ValueTime (IFCDATETIME, UTC, when the gateway measured the value); $ (no value) until the point has one
STATE_PREFIX = 'QNXGW_State_'
STATE_PROPS = ('PresentValue', 'Quality', 'ValueTime')


def state_name(path):
    """File name of the live model next to the model at `path` (demo-plant.ifc -> demo-plant-state.ifc)."""
    return os.path.splitext(os.path.basename(path))[0] + '-state.ifc'


def state_token(prop, point_path):
    """Placeholder in <site>-state.ifc.in for one state value: the twin updater replaces it with the STEP value
    (or $). The braces cannot occur in STEP outside a string, and the point path ends each token."""
    return '{{' + prop + ' ' + point_path + '}}'

# entity -> predefined types allowed here (IFC 4.3 ADD2 enumerations)
ENTITIES = {
    # IFC 4.3 has no heat pump class: an IfcUnitaryEquipment USERDEFINED with ObjectType HEATPUMP
    'IfcUnitaryEquipment': {'AIRHANDLER', 'AIRCONDITIONINGUNIT', 'ROOFTOPUNIT', 'SPLITSYSTEM', 'DEHUMIDIFIER',
                            'USERDEFINED'},
    'IfcPump': {'CIRCULATOR', 'ENDSUCTION', 'SPLITCASE', 'SUBMERSIBLEPUMP', 'SUMPPUMP', 'VERTICALINLINE',
                'VERTICALTURBINE'},
    'IfcFlowMeter': {'ENERGYMETER', 'GASMETER', 'OILMETER', 'WATERMETER'},
    'IfcChiller': {'AIRCOOLED', 'WATERCOOLED', 'HEATRECOVERY'},
    'IfcTank': {'STORAGE', 'BASIN', 'BREAKPRESSURE', 'EXPANSION', 'PRESSUREVESSEL', 'VESSEL'},
    'IfcElectricFlowStorageDevice': {'UPS', 'BATTERY'},
    'IfcController': {'FLOATING', 'MULTIPOSITION', 'PROGRAMMABLE', 'PROPORTIONAL', 'TWOPOSITION'},
    'IfcSensor': {'CO2SENSOR', 'FLOWSENSOR', 'GASSENSOR', 'HUMIDITYSENSOR', 'LEVELSENSOR', 'LIGHTSENSOR',
                  'MOISTURESENSOR', 'MOVEMENTSENSOR', 'PRESSURESENSOR', 'RADIATIONSENSOR', 'TEMPERATURESENSOR',
                  'WINDSENSOR'},
    'IfcActuator': {'ELECTRICACTUATOR', 'HYDRAULICACTUATOR', 'PNEUMATICACTUATOR', 'THERMOSTATICACTUATOR'},
    'IfcLightFixture': {'POINTSOURCE', 'DIRECTIONSOURCE', 'SECURITYLIGHTING'},
    'IfcShadingDevice': {'JALOUSIE', 'SHUTTER', 'AWNING'},
    'IfcSpace': {'INTERNAL', 'EXTERNAL'},
    'IfcSite': set(),
}
CONTROL = {'IfcSensor', 'IfcActuator', 'IfcController'}
FLOW = {'IfcUnitaryEquipment', 'IfcChiller', 'IfcPump', 'IfcFlowMeter', 'IfcTank', 'IfcElectricFlowStorageDevice',
        'IfcLightFixture'}
# spatial structure of the demo: storeys, and spaces on them
STOREYS = {'ground': 'Ground floor', 'basement': 'Basement'}
SPACES = {'plant-room': ('ground', 'Plant room')}
GATEWAY = 'qnx-building-gateway'
# surface styles: (colour, transparency); the equipment models' materials (models.py), walls and pipes
STYLE = {**{m: (rgb, models.TRANSPARENCY.get(m, 0.0)) for m, rgb in models.MATERIALS.items()},
         'wall': ((0.85, 0.85, 0.82), 0.6), 'pipe': ((0.15, 0.45, 0.80), 0.0), 'roof': ((0.52, 0.33, 0.27), 0.0)}


def doc_spaces(doc):
    """Rooms of the point file's layout that are spaces without points: {room: (storey, name)}."""
    rooms = (layout._ext(doc) or {}).get('rooms') or {}
    return {k: (v['space'].get('storey', 'ground'), v['space'].get('name', k)) for k, v in rooms.items()
            if isinstance(v, dict) and isinstance(v.get('space'), dict)}


def guid(key):
    """IFC GlobalId (22 characters, IFC base-64) made from a name."""
    chars = '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$'
    n = uuid.uuid5(IFC_NS, key).int
    out = [chars[(n >> 126) & 0x3]]
    for i in range(21):
        out.append(chars[(n >> (120 - 6 * i)) & 0x3f])
    return ''.join(out)


def step_str(s):
    """STEP string literal: quotes doubled, non-ASCII as \\X2\\ hex (ISO 10303-21)."""
    out = []
    for ch in str(s):
        if ch == "'":
            out.append("''")
        elif ch == '\\':
            out.append('\\\\')
        elif 32 <= ord(ch) < 127:
            out.append(ch)
        elif ord(ch) <= 0xFFFF:
            out.append('\\X2\\%04X\\X0\\' % ord(ch))
        else:
            out.append('\\X4\\%08X\\X0\\' % ord(ch))
    return "'" + ''.join(out) + "'"


def real(v):
    r = repr(float(v)).upper()
    return r if '.' in r or 'E' in r else r + '.'


def dms(deg):
    """IfcCompoundPlaneAngleMeasure: degrees, minutes, seconds, millionths, all with the sign."""
    sign = -1 if deg < 0 else 1
    total = round(abs(deg) * 3600 * 1000000)
    d, rest = divmod(total, 3600 * 1000000)
    m, rest = divmod(rest, 60 * 1000000)
    s, mu = divmod(rest, 1000000)
    return '(' + ','.join(str(sign * x) for x in (d, m, s, mu)) + ')'


class Step:
    def __init__(self):
        self.lines = []

    def add(self, entity, *args):
        self.lines.append(f'{entity.upper()}({",".join(args)})')
        return f'#{len(self.lines)}'


def ifc_ext(item, where, errors):
    e = item.get('$extensions', {}).get(EXT_IFC)
    if e is None:
        return None
    if e.get('$base') != 'Sequence':
        errors.append(f'{where}: $extensions.{EXT_IFC} must have $base Sequence')
        return None
    if 'on' in e:
        return e
    ent, typ = e.get('entity'), e.get('type')
    if ent not in ENTITIES:
        errors.append(f'{where}: IFC entity {ent!r} not one of {sorted(ENTITIES)}')
    elif ENTITIES[ent] and typ not in ENTITIES[ent]:
        errors.append(f'{where}: {ent} type {typ!r} not one of {sorted(ENTITIES[ent])}')
    elif typ == 'USERDEFINED' and not re.fullmatch(r'[A-Z][A-Z0-9_]*', str(e.get('objectType', ''))):
        errors.append(f'{where}: a USERDEFINED type needs an objectType in capitals, e.g. "HEATPUMP"')
    return e


def plan(doc, points):
    """Elements to write: one per equipment, one per point that names its own entity."""
    errors, elements, by_eq = [], {}, {}
    for p in points:
        by_eq.setdefault(p['equipment'], []).append(p)
    for eq_name, pts in by_eq.items():
        eq = doc[eq_name]
        e = ifc_ext(eq, eq_name, errors)
        if e is None:
            errors.append(f'{eq_name}: missing $extensions.{EXT_IFC} (entity and type)')
            continue
        elements[eq_name] = {'name': eq_name, 'entity': e.get('entity'), 'type': e.get('type'),
                             'object_type': e.get('objectType'),
                             'in': e.get('in', 'site' if e.get('entity') == 'IfcSite' else 'plant-room'),
                             'storey': e.get('storey', 'ground'), 'display': eq.get('$displayName', eq_name),
                             'points': [], 'serves': e.get('serves')}
        for p in pts:
            pe = ifc_ext(eq[p['point']], p['path'], errors)
            if pe is None:
                elements[eq_name]['points'].append(p)
            elif 'on' not in pe:
                own = elements[eq_name]
                inside = eq_name if own['entity'] == 'IfcSpace' else own['in']
                serves = pe.get('serves', eq_name if own['entity'] in FLOW else None)
                elements[p['path']] = {'name': p['path'], 'entity': pe.get('entity'), 'type': pe.get('type'),
                                       'in': pe.get('in', inside), 'storey': None, 'display': p['display'],
                                       'points': [p], 'serves': serves}
        for p in pts:
            pe = ifc_ext(eq[p['point']], p['path'], [])
            if pe is not None and 'on' in pe:
                target = elements.get(f'{eq_name}/{pe["on"]}')
                if target is None:
                    errors.append(f'{p["path"]}: "on" names {pe["on"]!r}, which has no element of its own')
                else:
                    target['points'].append(p)
    site_points = []                                    # outside feeds: properties of the one site
    for k in [k for k, v in elements.items() if v['entity'] == 'IfcSite']:
        site_points.extend(elements.pop(k)['points'])
    if site_points:
        elements['$site'] = {'name': '$site', 'entity': 'IfcSite', 'type': None, 'in': None, 'storey': None,
                             'display': 'Site: outside data feeds', 'points': site_points, 'serves': None}
    spaces = {k for k, v in elements.items() if v['entity'] == 'IfcSpace'} | set(SPACES)
    for k, v in elements.items():
        if v['entity'] in ('IfcSite', 'IfcSpace'):
            continue
        if v['in'] not in spaces | set(STOREYS) | {'site'}:
            errors.append(f'{k}: "in" {v["in"]!r} is not a space ({sorted(spaces)}), storey or "site"')
        if v['serves'] is not None:
            s = elements.get(v['serves'])
            if v['entity'] not in CONTROL or s is None or s['entity'] not in FLOW:
                errors.append(f'{k}: "serves" needs a sensor/actuator/controller and equipment that carries flow')
    return elements, errors


def point_props(p, topics):
    t = topics(p)
    props = [('Path', 'IFCLABEL', '/dev/bms/' + p['path']), ('Protocol', 'IFCLABEL', p['protocol']),
             ('Locator', 'IFCLABEL', p['locator']), ('DataType', 'IFCLABEL', p['type']),
             ('Writable', 'IFCBOOLEAN', p['writable']), ('DisplayName', 'IFCTEXT', p['display']),
             ('MqttStateTopic', 'IFCLABEL', t['state'])]
    if t.get('command'):
        props.append(('MqttCommandTopic', 'IFCLABEL', t['command']))
    if p['units']:
        props.append(('Units', 'IFCLABEL', p['units']))
    if p['min'] is not None:
        props.append(('Minimum', 'IFCREAL', p['min']))
    if p['max'] is not None:
        props.append(('Maximum', 'IFCREAL', p['max']))
    return props


def value(kind, v):
    if kind is None:            # already STEP text (a state token)
        return v
    if kind == 'IFCBOOLEAN':
        return f'IFCBOOLEAN({".T." if v else ".F."})'
    if kind == 'IFCREAL':
        return f'IFCREAL({real(v)})'
    if kind == 'IFCINTEGER':
        return f'IFCINTEGER({int(v)})'
    return f'{kind}({step_str(v)})'


def placements(doc, elements):
    """Rooms and element places (layout.py), the storeys' elevations, and offset(node): where a node of the IFC
    hierarchy sits in its parent ("storey/<s>" in the building, "space/<k>" in its storey, "element/<k>" in its
    space, storey or the site). Metres."""
    rooms, places, _ = layout.layout(doc, elements)
    storey_z = {s: (rooms['basement']['origin'][2] if 'basement' in rooms else layout.BASEMENT_Z)
                if s == 'basement' else 0.0 for s in STOREYS}
    space_storey = {**{k: v[0] for k, v in SPACES.items()}, **{k: v[0] for k, v in doc_spaces(doc).items()},
                    **{k: v['storey'] for k, v in elements.items() if v['entity'] == 'IfcSpace'}}

    def origin_of(container):
        if container == 'site':
            return (0.0, 0.0, 0.0)
        if container in STOREYS:
            return (0.0, 0.0, storey_z[container])
        if container in rooms:
            return rooms[container]['origin']
        return (0.0, 0.0, storey_z.get(space_storey.get(container, 'ground'), 0.0))

    def offset(node):
        kind, _, key = node.partition('/')
        if kind == 'storey':
            return (0.0, 0.0, storey_z[key])
        if kind == 'space':
            return tuple(a - b for a, b in zip(origin_of(key), origin_of(space_storey[key])))
        if kind == 'element' and key in places:
            inside = 'plant-room' if key == GATEWAY else elements[key]['in']
            p = places[key]
            room_o = rooms[p['room']]['origin'] if p['room'] in rooms else origin_of(inside)
            return tuple(r - c + a for r, c, a in zip(room_o, origin_of(inside), p['at']))
        return (0.0, 0.0, 0.0)

    def container_at(pt):
        """The space (or the basement storey, or the site) a world point is in: a room's floor and the storey height
        above it."""
        for k in space_storey:
            if k in rooms:
                (ox, oy, oz), (w, d) = rooms[k]['origin'], rooms[k]['size']
                if ox - 1e-6 <= pt[0] <= ox + w + 1e-6 and oy - 1e-6 <= pt[1] <= oy + d + 1e-6 and oz - 0.1 <= pt[2] < oz + 4.0:
                    return k
        if 'basement' in rooms:
            (ox, oy, oz), (w, d) = rooms['basement']['origin'], rooms['basement']['size']
            if ox <= pt[0] <= ox + w and oy <= pt[1] <= oy + d and pt[2] < 0:
                return 'basement'
        return 'site'

    return rooms, places, offset, storey_z, origin_of, container_at, space_storey


def world(rooms, room, at):
    return tuple(a + b for a, b in zip(rooms[room]['origin'], at))


def write_ifc(doc, points, elements, path, site, topics, title):
    s = Step()
    origin = s.add('IfcCartesianPoint', '(0.,0.,0.)')
    axis = s.add('IfcAxis2Placement3D', origin, '$', '$')
    ctx = s.add('IfcGeometricRepresentationContext', '$', "'Model'", '3', '1.E-05', axis, '$')
    body_ctx = s.add('IfcGeometricRepresentationSubContext', "'Body'", "'Model'", '*', '*', '*', '*', ctx, '$',
                     '.MODEL_VIEW.', '$')
    length = s.add('IfcSIUnit', '*', '.LENGTHUNIT.', '$', '.METRE.')
    units = s.add('IfcUnitAssignment', f'({length})')
    project = s.add('IfcProject', step_str(guid('project')), '$', step_str(title), step_str(doc.get('$description', '')),
                    '$', '$', '$', f'({ctx})', units)

    def place(rel_to, at=(0.0, 0.0, 0.0)):
        pt = origin if not any(at) else s.add('IfcCartesianPoint', '(' + ','.join(real(x) for x in at) + ')')
        return s.add('IfcLocalPlacement', rel_to, s.add('IfcAxis2Placement3D', pt, '$', '$'))

    rooms, places, offset, storey_z, origin_of, container_at, space_storey = placements(doc, elements)
    geo, _ = geometry.build(doc, rooms, places, elements)
    styles = {}

    def style(kind):
        if kind not in styles:
            rgb, transparency = STYLE[kind]
            colour = s.add('IfcColourRgb', '$', *(real(c) for c in rgb))
            styles[kind] = s.add('IfcSurfaceStyle', step_str(kind), '.BOTH.',
                                 f'({s.add("IfcSurfaceStyleShading", colour, real(transparency))})')
        return styles[kind]

    def shape(meshes, styled=True):
        """IfcProductDefinitionShape with a triangulated face set per material, {material: mesh} (points in the
        owner's own coordinates); each face set is closed (one or more closed shells) and styled."""
        items = []
        for kind, (pts, tris) in meshes.items():
            coords = s.add('IfcCartesianPointList3D', '(' + ','.join('(' + ','.join(real(c) for c in v) + ')'
                                                                        for v in pts) + ')', '$')
            faces = s.add('IfcTriangulatedFaceSet', coords, '$', '.T.',
                          '(' + ','.join('(' + ','.join(str(i + 1) for i in t) + ')' for t in tris) + ')', '$')
            if styled:
                s.add('IfcStyledItem', faces, f'({style(kind)})', '$')
            items.append(faces)
        rep_ = s.add('IfcShapeRepresentation', body_ctx, "'Body'", "'Tessellation'", f'({",".join(items)})')
        return s.add('IfcProductDefinitionShape', '$', '$', f'({rep_})')

    loc = (site or {}).get('location') or {}
    lat = dms(loc['latitude']) if 'latitude' in loc else '$'
    lon = dms(loc['longitude']) if 'longitude' in loc else '$'
    site_pl = place('$')
    site_id = s.add('IfcSite', step_str(guid('site')), '$', step_str('site'), '$', '$', site_pl, '$',
                    step_str(title), '.ELEMENT.', lat, lon, '$', '$', '$')
    bldg_pl = place(site_pl)
    bldg = s.add('IfcBuilding', step_str(guid('building')), '$', step_str('building'), '$', '$', bldg_pl, '$',
                 step_str(title), '.ELEMENT.', '$', '$', '$')
    s.add('IfcRelAggregates', step_str(guid('agg/project')), '$', '$', '$', project, f'({site_id})')
    s.add('IfcRelAggregates', step_str(guid('agg/site')), '$', '$', '$', site_id, f'({bldg})')
    storeys, storey_pl, spaces, space_pl = {}, {}, {}, {}
    for i, (key, long_name) in enumerate(STOREYS.items()):
        storey_pl[key] = place(bldg_pl, (0.0, 0.0, storey_z[key]))
        storeys[key] = s.add('IfcBuildingStorey', step_str(guid('storey/' + key)), '$', step_str(key), '$', '$',
                             storey_pl[key], '$', step_str(long_name), '.ELEMENT.', real(storey_z[key]))
    s.add('IfcRelAggregates', step_str(guid('agg/building')), '$', '$', '$', bldg, f'({",".join(storeys.values())})')
    space_defs = dict(SPACES)
    for k, v in elements.items():
        if v['entity'] == 'IfcSpace':
            space_defs[k] = (v['storey'], v['display'])
    space_defs.update(doc_spaces(doc))
    by_storey = {}
    for key, (storey, long_name) in space_defs.items():
        space_pl[key] = place(storey_pl[storey], offset(f'space/{key}'))
        ptype = elements[key]['type'] if key in elements else 'INTERNAL'
        spaces[key] = s.add('IfcSpace', step_str(guid('space/' + key)), '$', step_str(key), '$', '$', space_pl[key],
                            '$', step_str(long_name), '.ELEMENT.', f'.{ptype}.', '$')
        by_storey.setdefault(storey, []).append(spaces[key])
    for storey, items in by_storey.items():
        s.add('IfcRelAggregates', step_str(guid('agg/storey/' + storey)), '$', '$', '$', storeys[storey],
              f'({",".join(items)})')
    containers = {'site': (site_id, site_pl), **{k: (v, storey_pl[k]) for k, v in storeys.items()},
                  **{k: (v, space_pl[k]) for k, v in spaces.items()}}
    ids, contained = {'$site': site_id}, {}
    ids.update({k: spaces[k] for k in elements if elements[k]['entity'] == 'IfcSpace'})

    element_pl = {}

    def element(key, entity, ptype, display, inside, otype=None):
        rel_id, rel_pl = containers[inside]
        element_pl[key] = place(rel_pl, offset(f'element/{key}'))
        body = shape(geo['bodies'][key]) if key in geo['bodies'] else '$'
        e = s.add(entity, step_str(guid('element/' + key)), '$', step_str(key), step_str(display),
                  step_str(otype) if otype else '$', element_pl[key], body, step_str(key), f'.{ptype}.')
        contained.setdefault(inside, []).append(e)
        return e

    for k, v in elements.items():
        if v['entity'] not in ('IfcSite', 'IfcSpace'):
            ids[k] = element(k, v['entity'], v['type'], v['display'], v['in'], v.get('object_type'))
    gw = element(GATEWAY, 'IfcCommunicationsAppliance', 'GATEWAY', 'QNX building gateway (QNX 8.0, Raspberry Pi 4)',
                 'plant-room')
    # walls: in the storey of their room, outside its floor; their openings voided, doors and windows filling them
    room_storey = {**{k: v[0] for k, v in space_defs.items()}, 'basement': 'basement'}

    def local(container, w):
        return tuple(a - b for a, b in zip(w, origin_of(container)))

    fixture_ids = {}
    for wl in geo['walls']:
        storey = room_storey.get(wl['room'], 'ground')
        wall_pl = place(storey_pl[storey], local(storey, world(rooms, wl['room'], wl['at'])))
        e = s.add('IfcWall', step_str(guid('wall/' + wl['key'])), '$', step_str(wl['key']),
                  step_str(f'Wall ({wl["side"]})'), '$', wall_pl, shape({'wall': wl['mesh']}), '$', '.SOLIDWALL.')
        contained.setdefault(storey, []).append(e)
        t = wl['size'][1] if wl['axis'] == 'X' else wl['size'][0]
        for o in wl['openings']:
            at = (o['u'], 0.0, o['z0']) if wl['axis'] == 'X' else (0.0, o['u'], o['z0'])
            size = (o['w'], t, o['z1'] - o['z0']) if wl['axis'] == 'X' else (t, o['w'], o['z1'] - o['z0'])
            op_pl = place(wall_pl, at)
            op = s.add('IfcOpeningElement', step_str(guid('opening/' + o['name'])), '$', step_str(o['name']), '$', '$',
                       op_pl, shape({'wall': geometry.box_mesh(*size)}, styled=False), '$', '.OPENING.')
            s.add('IfcRelVoidsElement', step_str(guid('voids/' + o['name'])), '$', '$', '$', e, op)
            f = geo['fixtures'][o['name']]
            element_pl[o['name']] = place(op_pl)
            h_, w_ = real(o['z1'] - o['z0']), real(o['w'])
            if f['entity'] == 'IfcDoor':
                fe = s.add('IfcDoor', step_str(guid('fixture/' + o['name'])), '$', step_str(o['name']),
                           step_str(f['display']), '$', element_pl[o['name']], shape(f['bodies']), '$', h_, w_,
                           '.DOOR.', '.DOUBLE_DOOR_SINGLE_SWING.' if o['w'] > 1.4 else '.SINGLE_SWING_RIGHT.', '$')
            else:
                fe = s.add('IfcWindow', step_str(guid('fixture/' + o['name'])), '$', step_str(o['name']),
                           step_str(f['display']), '$', element_pl[o['name']], shape(f['bodies']), '$', h_, w_,
                           '.WINDOW.', '.SINGLE_PANEL.', '$')
            s.add('IfcRelFillsElement', step_str(guid('fills/' + o['name'])), '$', '$', '$', op, fe)
            contained.setdefault(storey, []).append(fe)
            fixture_ids[o['name']] = fe
    # things without points: in their room's space, the basement storey or the site
    for k, f in geo['fixtures'].items():
        if 'wall' in f:
            continue
        inside = f['room'] if f['room'] in space_defs else ('basement' if f['room'] == 'basement' else 'site')
        element_pl[k] = place(containers[inside][1], local(inside, world(rooms, f['room'], f['at'])))
        fixture_ids[k] = s.add(f['entity'], step_str(guid('fixture/' + k)), '$', step_str(k), step_str(f['display']),
                               '$', element_pl[k], shape(f['bodies']), '$', f'.{f["type"]}.')
        contained.setdefault(inside, []).append(fixture_ids[k])
    ids.update(fixture_ids)
    # roofs: in the storey of their room
    for rf in geo['roofs']:
        storey = room_storey.get(rf['room'], 'ground')
        e = s.add('IfcRoof', step_str(guid(rf['key'])), '$', step_str(rf['name']), '$', '$',
                  place(storey_pl[storey], local(storey, world(rooms, rf['room'], rf['at']))), shape({'roof': rf['mesh']}),
                  '$', '.GABLE_ROOF.' if rf['kind'] == 'gable' else '.FLAT_ROOF.')
        contained.setdefault(storey, []).append(e)
    # runs: pipe and duct parts in the space (or the site) they are in, ports in flow order, grouped by system
    part_ids, members = {}, {name: [] for name in geo['systems']}
    for run in geo['runs']:
        duct = run['kind'] == 'duct'
        for part in run['parts']:
            o = geometry.part_origin(part)
            mid = world(rooms, run['room'], tuple((a + b) / 2 for a, b in zip(part['start'], part['end'])))
            inside = container_at(mid)
            if part['kind'] == 'segment':
                ent, ptype = ('IfcDuctSegment' if duct else 'IfcPipeSegment'), '.RIGIDSEGMENT.'
            else:
                ent, ptype = ('IfcDuctFitting' if duct else 'IfcPipeFitting'), '.BEND.'
            element_pl[part['key']] = place(containers[inside][1], local(inside, world(rooms, run['room'], o)))
            part_ids[part['key']] = s.add(ent, step_str(guid('pipe/' + part['key'])), '$', step_str(part['key']),
                                          '$', '$', element_pl[part['key']],
                                          shape({'duct' if duct else 'pipe': geometry.part_mesh(part, run)}), '$', ptype)
            contained.setdefault(inside, []).append(part_ids[part['key']])
            members[run['system']].append(part_ids[part['key']])
    ports = {}

    def port(owner, at, direction, run):
        """A port of `owner` (an element or pipe part) at a point of its room, placed in the owner's coordinates."""
        n = sum(1 for k in ports if k[0] == owner) + 1
        key = f'{owner}/port-{n}'
        if owner in part_ids:
            origin = geometry.part_origin(next(p for r in geo['runs'] for p in r['parts'] if p['key'] == owner))
        else:                                  # an element or fixture: its place, in the run's room coordinates
            pl = places.get(owner) or geo['fixtures'][owner]
            origin = tuple(a - b for a, b in zip(world(rooms, pl['room'], pl['at']), rooms[run['room']]['origin']))
        pid = s.add('IfcDistributionPort', step_str(guid('port/' + key)), '$', step_str(f'port-{n}'), '$', '$',
                    place(element_pl[owner], tuple(a - b for a, b in zip(at, origin))), '$', f'.{direction}.',
                    '.DUCT.' if run['kind'] == 'duct' else '.PIPE.', f'.{geometry.SYSTEMS[run["system"]][0]}.')
        ports[(owner, n)] = (key, pid)
        return key, pid

    for run in geo['runs']:
        for (up, up_at), (down, down_at) in geometry.connections(run):
            ukey, upid = port(up, up_at, 'SOURCE', run)
            dkey, dpid = port(down, down_at, 'SINK', run)
            s.add('IfcRelConnectsPorts', step_str(guid(f'connects/{ukey}')), '$', '$', '$', upid, dpid, '$')
        for k in (run['from'], run['to']):
            if ids.get(k) and ids[k] not in members[run['system']]:
                members[run['system']].append(ids[k])
    owners_ports = {}
    for (owner, n), (key, pid) in ports.items():
        owners_ports.setdefault(owner, []).append(pid)
    for owner, pids in owners_ports.items():
        s.add('IfcRelNests', step_str(guid('nests/' + owner)), '$', '$', '$',
              part_ids.get(owner) or ids[owner], f'({",".join(pids)})')
    for name, (ptype, long_name) in geo['systems'].items():
        sys_id = s.add('IfcDistributionSystem', step_str(guid('system/' + name)), '$', step_str(name), '$', '$',
                       step_str(long_name), f'.{ptype}.')
        s.add('IfcRelAssignsToGroup', step_str(guid('group/' + name)), '$', '$', '$',
              f'({",".join(members[name])})', '$', sys_id)
        s.add('IfcRelServicesBuildings', step_str(guid('services/' + name)), '$', '$', '$', sys_id, f'({bldg})')
    for inside, items in contained.items():
        s.add('IfcRelContainedInSpatialStructure', step_str(guid('contains/' + inside)), '$', '$', '$',
              f'({",".join(items)})', containers[inside][0])
    serves = {}
    for k, v in elements.items():
        if v['serves']:
            serves.setdefault(v['serves'], []).append(ids[k])
    for flow, ctrl in serves.items():
        s.add('IfcRelFlowControlElements', step_str(guid('controls/' + flow)), '$', '$', '$', f'({",".join(ctrl)})',
              ids[flow])

    def pset(owner_key, owner, name, props):
        refs = [s.add('IfcPropertySingleValue', step_str(n), '$', value(kind, v), '$') for n, kind, v in props]
        ps = s.add('IfcPropertySet', step_str(guid(f'pset/{owner_key}/{name}')), '$', step_str(name), '$',
                   f'({",".join(refs)})')
        s.add('IfcRelDefinesByProperties', step_str(guid(f'defines/{owner_key}/{name}')), '$', '$', '$', f'({owner})', ps)

    owners = []
    for k, v in elements.items():
        for p in v['points']:
            pset(k, ids[k], PSET_PREFIX + p['path'], point_props(p, topics))
            owners.append((k, ids[k], p['path']))
        if v['entity'] == 'IfcFlowMeter':
            pset(k, ids[k], 'Pset_FlowMeterTypeCommon', [('RemoteReading', 'IFCBOOLEAN', True)])
    pset(GATEWAY, gw, 'QNXGW_Gateway', [('OperatingSystem', 'IFCLABEL', 'QNX 8.0'),
                                        ('Hardware', 'IFCLABEL', 'Raspberry Pi 4'),
                                        ('PointCount', 'IFCINTEGER', len(points)),
                                        ('PointRoot', 'IFCLABEL', '/dev/bms')])
    stamp = time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(int(os.environ.get('SOURCE_DATE_EPOCH', time.time()))))

    def save(name, when, lines):
        head = ['ISO-10303-21;', 'HEADER;', "FILE_DESCRIPTION(('ViewDefinition [ReferenceView]'),'2;1');",
                f"FILE_NAME({step_str(name)},'{when}',(''),(''),'pointgen','pointgen','');",
                f"FILE_SCHEMA(('{SCHEMA}'));", 'ENDSEC;', 'DATA;']
        body = [f'#{i}={line};' for i, line in enumerate(lines, 1)]
        out = path if name == os.path.basename(path) else os.path.join(os.path.dirname(path), name + '.in')
        with open(out, 'w', encoding='ascii', newline='\n') as f:
            f.write('\n'.join(head + body + ['ENDSEC;', 'END-ISO-10303-21;']) + '\n')

    save(os.path.basename(path), stamp, s.lines)
    # the live model: the same entities, then one state property set per point, whose values the twin updater
    # (host/bento) fills in for its tokens
    for k, owner, p in owners:
        pset(k, owner, STATE_PREFIX + p, [(n, None, state_token(n, p)) for n in STATE_PROPS])
    save(state_name(path), '{{time}}', s.lines)
    return sum(1 for v in elements.values() if v['entity'] not in ('IfcSite', 'IfcSpace')) + 1


def _sv(v):
    return f'<simpleValue>{escape(str(v))}</simpleValue>'


def _prop(pset, name, dtype, v):
    if dtype == 'IFCBOOLEAN':
        v = 'true' if v else 'false'
    return (f'<property dataType="{dtype}" cardinality="required"><propertySet>{_sv(pset)}</propertySet>'
            f'<baseName>{_sv(name)}</baseName><value>{_sv(v)}</value></property>')


def _entity(entity, ptype=None):
    t = f'<predefinedType>{_sv(ptype)}</predefinedType>' if ptype else ''
    return f'<entity><name>{_sv(entity.upper())}</name>{t}</entity>'


def write_ids(doc, points, elements, path, title, date):
    specs = []

    def spec(name, desc, applies, requires, min_occurs=1):
        specs.append(f'<specification name="{escape(name)}" ifcVersion="{SCHEMA}" description="{escape(desc)}">'
                     f'<applicability minOccurs="{min_occurs}" maxOccurs="unbounded">{applies}</applicability>'
                     f'<requirements>{requires}</requirements></specification>')

    for k, v in elements.items():
        if v['entity'] == 'IfcSite':
            applies, label = _entity('IfcSite'), 'Site'
        else:
            # IDS 1.0: for a USERDEFINED predefined type the facet is matched against ObjectType
            applies = _entity(v['entity'], v.get('object_type') or v['type']) + \
                f'<attribute><name>{_sv("Name")}</name><value>{_sv(k)}</value></attribute>'
            label = k
        req = []
        if v['entity'] not in ('IfcSite', 'IfcSpace'):
            inside = v['in']
            cont = 'IfcSite' if inside == 'site' else 'IfcBuildingStorey' if inside in STOREYS else 'IfcSpace'
            req.append(f'<partOf relation="IFCRELCONTAINEDINSPATIALSTRUCTURE">{_entity(cont)}</partOf>')
        for p in v['points']:
            ps = PSET_PREFIX + p['path']
            req.append(_prop(ps, 'Path', 'IFCLABEL', '/dev/bms/' + p['path']))
            req.append(_prop(ps, 'Protocol', 'IFCLABEL', p['protocol']))
            req.append(_prop(ps, 'Writable', 'IFCBOOLEAN', p['writable']))
        if v['entity'] == 'IfcFlowMeter':
            req.append(_prop('Pset_FlowMeterTypeCommon', 'RemoteReading', 'IFCBOOLEAN', True))
        n = len(v['points'])
        if not req:
            continue
        spec(f'{label}: links to {n} gateway point{"s" if n != 1 else ""}',
             f'{v["display"]}: class, predefined type, place and the /dev/bms path of each point.',
             applies, ''.join(req))
    for ent in ('IfcSensor', 'IfcActuator', 'IfcController'):
        allowed = ''.join(f'<xs:enumeration value="{t}"/>' for t in sorted(ENTITIES[ent]))
        spec(f'Every {ent} has a specific type', f'{ent} with a predefined type that says what it measures or does.',
             _entity(ent), f'<entity><name>{_sv(ent.upper())}</name><predefinedType><xs:restriction base="xs:string">'
             f'{allowed}</xs:restriction></predefinedType></entity>', min_occurs=0)
    if any(isinstance(r, dict) for r in (layout._ext(doc) or {}).get('ducts', [])):
        spec('Every duct segment is part of a distribution system',
             'Ducts carry air of one system (supply or return air), grouped as an IfcDistributionSystem.',
             _entity('IfcDuctSegment', 'RIGIDSEGMENT'),
             f'<partOf relation="IFCRELASSIGNSTOGROUP">{_entity("IfcDistributionSystem")}</partOf>')
    if any(isinstance(r, dict) for r in (layout._ext(doc) or {}).get('pipes', [])):
        spec('Every pipe segment is part of a distribution system',
             'The pipe runs are grouped by system (chilled water, water supply), so the flow path can be followed '
             'from the model.',
             _entity('IfcPipeSegment', 'RIGIDSEGMENT'),
             f'<partOf relation="IFCRELASSIGNSTOGROUP">{_entity("IfcDistributionSystem")}</partOf>')
    spec('One gateway', 'The QNX gateway that serves the points, with its point root.',
         _entity('IfcCommunicationsAppliance', 'GATEWAY'),
         _prop('QNXGW_Gateway', 'PointRoot', 'IFCLABEL', '/dev/bms') +
         _prop('QNXGW_Gateway', 'PointCount', 'IFCINTEGER', len(points)))
    xml = ('<?xml version="1.0" encoding="UTF-8"?>\n'
           '<ids xmlns="http://standards.buildingsmart.org/IDS" xmlns:xs="http://www.w3.org/2001/XMLSchema" '
           'xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xsi:schemaLocation="http://standards.buildingsmart.org/IDS '
           'http://standards.buildingsmart.org/IDS/1.0/ids.xsd">\n'
           f'<info><title>{escape(title)}: gateway point links</title><version>{doc.get("$dataRev", 1)}</version>'
           f'<description>Generated by pointgen from the point file. Checks that each element of the plant model carries '
           f'the links to its live gateway points.</description><date>{date}</date>'
           f'<purpose>Operation: link the building model to live building automation data</purpose></info>\n'
           '<specifications>\n' + '\n'.join(specs) + '\n</specifications>\n</ids>\n')
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(xml)
    return len(specs)


IFCX_IMPORTS = ['https://ifcx.dev/@standards.buildingsmart.org/ifc/core/ifc@v5a.ifcx',
                'https://ifcx.dev/@standards.buildingsmart.org/ifc/core/prop@v5a.ifcx',
                'https://ifcx.dev/@openusd.org/usd@v1.ifcx']
IFC43_CLASS = 'https://identifier.buildingsmart.org/uri/buildingsmart/ifc/4.3/class/'


def _opt(dtype):
    return {'dataType': dtype, 'optional': True}


# our own attributes, described in the file itself; IFC5 alpha has no predefined type or control link yet
IFCX_SCHEMAS = {
    'qnxgw::point': {'value': {'dataType': 'Object', 'objectRestrictions': {'values': {
        'path': {'dataType': 'String'}, 'protocol': {'dataType': 'String'}, 'locator': {'dataType': 'String'},
        'dataType': {'dataType': 'Enum', 'enumRestrictions': {'options': ['real', 'bool']}},
        'writable': {'dataType': 'Boolean'}, 'displayName': {'dataType': 'String'},
        'mqttStateTopic': {'dataType': 'String'}, 'mqttCommandTopic': _opt('String'),
        'units': _opt('String'), 'minimum': _opt('Real'), 'maximum': _opt('Real')}}}},
    'qnxgw::ifc4': {'value': {'dataType': 'Object', 'objectRestrictions': {'values': {
        'globalId': {'dataType': 'String'}, 'predefinedType': _opt('String'), 'objectType': _opt('String')}}}},
    'qnxgw::controls': {'value': {'dataType': 'Array', 'arrayRestrictions': {'value': {
        'dataType': 'Object', 'objectRestrictions': {'values': {'ref': {'dataType': 'String'}}}}}}},
    'qnxgw::gateway': {'value': {'dataType': 'Object', 'objectRestrictions': {'values': {
        'operatingSystem': {'dataType': 'String'}, 'hardware': {'dataType': 'String'},
        'pointRoot': {'dataType': 'String'}, 'pointCount': {'dataType': 'Integer'}}}}},
}
# the live layer (<site>-state.ifcx, composed over <site>.ifcx): the state of each point node. presentValue for real
# points, presentState for bool points, absent until the point has a value; time is when the gateway measured it
# (ISO 8601, UTC); command is the winning command and its priority (1 highest), absent when none
IFCX_STATE_SCHEMAS = {
    'qnxgw::state': {'value': {'dataType': 'Object', 'objectRestrictions': {'values': {
        'quality': {'dataType': 'String'}, 'time': _opt('String'),
        'presentValue': _opt('Real'), 'presentState': _opt('Boolean'),
        'command': {'dataType': 'Object', 'optional': True, 'objectRestrictions': {'values': {
            'priority': {'dataType': 'Integer'}, 'value': _opt('Real'), 'state': _opt('Boolean')}}}}}}},
}


def node_id(key):
    """IFCX node path: the same UUID that the IFC 4.3 GlobalId of `key` encodes."""
    return str(uuid.uuid5(IFC_NS, key))


def child_name(key):
    return key.replace('/', '_').replace('-', '_').replace('$', '')


def write_ifcx(doc, points, elements, path, topics, title, stamp):
    data = []
    rooms, places, offset, storey_z, origin_of, container_at, space_storey = placements(doc, elements)
    geo, _ = geometry.build(doc, rooms, places, elements)

    def move(x, y, z):
        # as buildingSMART's examples place nodes: a 4x4 matrix, translation in the last row
        return {'usd::xformop': {'transform': [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0],
                                               [round(x, 4), round(y, 4), round(z, 4), 1.0]]}}

    def xf(node):
        # where the node sits in its parent (layout.py)
        return move(*offset(node))

    def body(owner, meshes):
        """Children of the node with the owner's triangulated shape, in its own coordinates: "body" for a single
        mesh {kind: mesh}, else "body_<material>" for each material of its model (models.py)."""
        for kind, (pts, tris) in meshes.items():
            rgb, transparency = STYLE[kind]
            name = 'body' if len(meshes) == 1 else 'body_' + kind
            data.append({'path': node_id(owner), 'children': {name: node_id(f'body/{owner}/{kind}')}})
            data.append({'path': node_id(f'body/{owner}/{kind}'), 'attributes': {
                'usd::usdgeom::mesh': {'points': [list(v) for v in pts],
                                       'faceVertexIndices': [i for t in tris for i in t]},
                'bsi::ifc::presentation::diffuseColor': list(rgb),
                'bsi::ifc::presentation::opacity': round(1.0 - transparency, 4)}})

    def children(parent, keys):
        # child names: the key after its kind ("element/ahu-1/cooling-valve" -> "ahu_1_cooling_valve"), unique per parent
        data.append({'path': node_id(parent), 'children': {child_name(k.split('/', 1)[-1]): node_id(k) for k in keys}})

    def attrs(key, cls, extra=None):
        a = {'bsi::ifc::class': {'code': cls, 'uri': IFC43_CLASS + cls}}
        a.update(extra or {})
        data.append({'path': node_id(key), 'attributes': a})

    space_keys = {k for k, v in elements.items() if v['entity'] == 'IfcSpace'}
    dspaces = doc_spaces(doc)
    spaces = {**{f'space/{k}': v[0] for k, v in SPACES.items()}, **{f'space/{k}': v[0] for k, v in dspaces.items()},
              **{f'space/{k}': elements[k]['storey'] for k in space_keys}}
    # element -> its container key, as in the IFC 4.3 model
    contained = {}
    for k, v in elements.items():
        if v['entity'] in ('IfcSite', 'IfcSpace'):
            continue
        inside = v['in']
        contained.setdefault('site' if inside == 'site' else f'storey/{inside}' if inside in STOREYS
                             else f'space/{inside}', []).append(f'element/{k}')
    contained.setdefault('space/plant-room', []).append(f'element/{GATEWAY}')
    children('project', ['site'])
    attrs('project', 'IfcProject', {'bsi::ifc::prop::Name': title})
    children('site', ['building'] + contained.get('site', []))
    site_attrs = {'bsi::ifc::prop::Name': 'site'}
    attrs('site', 'IfcSite', site_attrs)
    children('building', [f'storey/{s}' for s in STOREYS])
    attrs('building', 'IfcBuilding', {'bsi::ifc::prop::Name': 'building'})
    for s, long_name in STOREYS.items():
        children(f'storey/{s}', [k for k, st in spaces.items() if st == s] + contained.get(f'storey/{s}', []))
        attrs(f'storey/{s}', 'IfcBuildingStorey', {'bsi::ifc::prop::Name': long_name, **xf(f'storey/{s}')})
    for k in spaces:
        name = k.split('/', 1)[1]
        children(k, contained.get(k, []))
        attrs(k, 'IfcSpace', {'bsi::ifc::prop::Name': elements[name]['display'] if name in elements else
                              dspaces[name][1] if name in dspaces else SPACES[name][1], **xf(k)})

    def point_nodes(owner, pts):
        if not pts:
            return
        children(owner, [f'point/{p["path"]}' for p in pts])
        for p in pts:
            t = topics(p)
            v = {'path': '/dev/bms/' + p['path'], 'protocol': p['protocol'], 'locator': p['locator'],
                 'dataType': p['type'], 'writable': p['writable'], 'displayName': p['display'],
                 'mqttStateTopic': t['state']}
            if t.get('command'):
                v['mqttCommandTopic'] = t['command']
            if p['units']:
                v['units'] = p['units']
            if p['min'] is not None:
                v['minimum'] = float(p['min'])
            if p['max'] is not None:
                v['maximum'] = float(p['max'])
            data.append({'path': node_id(f'point/{p["path"]}'), 'attributes': {'qnxgw::point': v}})

    serves = {}
    for k, v in elements.items():
        if v['serves']:
            serves.setdefault(v['serves'], []).append(k)
    system_of = {}
    for run in geo['runs']:
        for k in (run['from'], run['to']):
            if run['system'] not in system_of.setdefault(k, []):
                system_of[k].append(run['system'])
    for k, v in elements.items():
        owner = 'site' if v['entity'] == 'IfcSite' else f'space/{k}' if v['entity'] == 'IfcSpace' else f'element/{k}'
        if v['entity'] not in ('IfcSite', 'IfcSpace'):
            ifc4 = {'globalId': guid('element/' + k), 'predefinedType': v['type']}
            if v.get('object_type'):
                ifc4['objectType'] = v['object_type']
            extra = {'bsi::ifc::prop::Name': v['display'], 'qnxgw::ifc4': ifc4, **xf(f'element/{k}')}
            if k in serves:
                extra['qnxgw::controls'] = [{'ref': node_id(f'element/{c}')} for c in serves[k]]
            if k in system_of:
                extra['bsi::ifc::system::partofsystem'] = [{'ref': node_id(f'system/{n}')} for n in system_of[k]]
            attrs(owner, v['entity'], extra)
            if k in geo['bodies']:
                body(owner, geo['bodies'][k])
        point_nodes(owner, v['points'])
    attrs(f'element/{GATEWAY}', 'IfcCommunicationsAppliance', {
        'bsi::ifc::prop::Name': 'QNX building gateway (QNX 8.0, Raspberry Pi 4)',
        'qnxgw::ifc4': {'globalId': guid('element/' + GATEWAY), 'predefinedType': 'GATEWAY'}, **xf(f'element/{GATEWAY}'),
        'qnxgw::gateway': {'operatingSystem': 'QNX 8.0', 'hardware': 'Raspberry Pi 4', 'pointRoot': '/dev/bms',
                           'pointCount': len(points)}})
    body(f'element/{GATEWAY}', geo['bodies'][GATEWAY])
    # walls, doors and windows, in the storey of their room
    room_storey = {**{k: v[0] for k, v in SPACES.items()}, 'basement': 'basement',
                   **{k: v[0] for k, v in dspaces.items()}, **{k: elements[k]['storey'] for k in space_keys}}

    def node_of(container):
        return 'site' if container == 'site' else f'storey/{container}' if container in STOREYS else f'space/{container}'

    def local(container, w):
        return tuple(a - b for a, b in zip(w, origin_of(container)))

    def put(container, node, name, w):
        data.append({'path': node_id(node_of(container)), 'children': {child_name(name): node_id(node)}})
        return move(*local(container, w))

    for wl in geo['walls']:
        storey = room_storey.get(wl['room'], 'ground')
        node = 'wall/' + wl['key']
        attrs(node, 'IfcWall', {'bsi::ifc::prop::Name': f'Wall ({wl["side"]})',
                                'qnxgw::ifc4': {'globalId': guid(node), 'predefinedType': 'SOLIDWALL'},
                                **put(storey, node, wl['key'], world(rooms, wl['room'], wl['at']))})
        body(node, {'wall': wl['mesh']})
    # things without points (doors and windows in the storey; the rest in their space, the basement or the site)
    fixture_node = {}
    for k, f in geo['fixtures'].items():
        if 'wall' in f:
            inside = room_storey.get(f['room'], 'ground')
        else:
            inside = f['room'] if f['room'] in dspaces or f['room'] in SPACES or f['room'] in space_keys else \
                ('basement' if f['room'] == 'basement' else 'site')
        node = 'fixture/' + k
        fixture_node[k] = node
        extra = {'bsi::ifc::system::partofsystem': [{'ref': node_id(f'system/{n}')} for n in system_of[k]]}             if k in system_of else {}
        attrs(node, f['entity'], {'bsi::ifc::prop::Name': f['display'],
                                  'qnxgw::ifc4': {'globalId': guid(node), 'predefinedType': f['type']}, **extra,
                                  **put(inside, node, k, world(rooms, f['room'], f['at']))})
        body(node, f['bodies'])
    for rf in geo['roofs']:
        storey = room_storey.get(rf['room'], 'ground')
        attrs(rf['key'], 'IfcRoof', {'bsi::ifc::prop::Name': rf['name'],
                                     'qnxgw::ifc4': {'globalId': guid(rf['key']),
                                                     'predefinedType': 'GABLE_ROOF' if rf['kind'] == 'gable' else 'FLAT_ROOF'},
                                     **put(storey, rf['key'], rf['key'], world(rooms, rf['room'], rf['at']))})
        body(rf['key'], {'roof': rf['mesh']})
    # pipe and duct runs: parts in the space (or the site) they are in, ports in flow order, systems in the building
    origin = {}
    for run in geo['runs']:
        duct = run['kind'] == 'duct'
        for part in run['parts']:
            node = 'pipe/' + part['key']
            origin[part['key']] = geometry.part_origin(part)
            mid = world(rooms, run['room'], tuple((a + b) / 2 for a, b in zip(part['start'], part['end'])))
            if part['kind'] == 'segment':
                cls, ptype = ('IfcDuctSegment' if duct else 'IfcPipeSegment'), 'RIGIDSEGMENT'
            else:
                cls, ptype = ('IfcDuctFitting' if duct else 'IfcPipeFitting'), 'BEND'
            attrs(node, cls, {'bsi::ifc::prop::Name': part['key'],
                              'qnxgw::ifc4': {'globalId': guid(node), 'predefinedType': ptype},
                              'bsi::ifc::system::partofsystem': [{'ref': node_id(f'system/{run["system"]}')}],
                              **put(container_at(mid), node, part['key'],
                                    world(rooms, run['room'], origin[part['key']]))})
            body(node, {'duct' if duct else 'pipe': geometry.part_mesh(part, run)})
    count = {}

    def port_node(owner, at, run):
        count[owner] = count.get(owner, 0) + 1
        key = f'{owner}/port-{count[owner]}'
        if owner in origin:
            parent, base = 'pipe/' + owner, origin[owner]
        else:
            parent = fixture_node.get(owner) or f'element/{owner}'
            pl = places.get(owner) or geo['fixtures'][owner]
            base = tuple(a - b for a, b in zip(world(rooms, pl['room'], pl['at']), rooms[run['room']]['origin']))
        data.append({'path': node_id(parent), 'children': {f'port_{count[owner]}': node_id('port/' + key)}})
        return 'port/' + key, tuple(a - b for a, b in zip(at, base))

    for run in geo['runs']:
        for (up, up_at), (down, down_at) in geometry.connections(run):
            (un, ua), (dn, da) = port_node(up, up_at, run), port_node(down, down_at, run)
            for node, at, direction, other in ((un, ua, 'SOURCE', dn), (dn, da, 'SINK', un)):
                attrs(node, 'IfcDistributionPort', {'bsi::ifc::system::flowdirection': direction,
                                                    'bsi::ifc::system::connectsto': [{'ref': node_id(other)}],
                                                    **move(*at)})
    for name, (ptype, long_name) in geo['systems'].items():
        data.append({'path': node_id('building'), 'children': {child_name(name): node_id(f'system/{name}')}})
        attrs(f'system/{name}', 'IfcDistributionSystem', {
            'bsi::ifc::prop::Name': long_name, 'qnxgw::ifc4': {'globalId': guid(f'system/{name}'), 'predefinedType': ptype},
            'bsi::ifc::system::servicesfacility': [{'ref': node_id('building')}]})
    ifcx = {'header': {'id': f'qnx-building-gateway/{os.path.basename(path)}', 'ifcxVersion': 'ifcx_alpha',
                       'dataVersion': f'{doc.get("$dataRev", 1)}.0.0', 'author': 'pointgen (qnx-building-gateway)',
                       'timestamp': stamp},
            'imports': [{'uri': u} for u in IFCX_IMPORTS], 'schemas': IFCX_SCHEMAS, 'data': data}
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(ifcx, f, indent=1, ensure_ascii=False)
        f.write('\n')
    # template of the live layer: the twin updater (host/bento) sets the timestamp and turns each "point" entry into
    # a "qnxgw::state" attribute of that node
    name = os.path.splitext(os.path.basename(path))[0] + '-state.ifcx'
    layer = {'header': {'id': f'qnx-building-gateway/{name}', 'ifcxVersion': 'ifcx_alpha',
                        'dataVersion': f'{doc.get("$dataRev", 1)}.0.0', 'author': 'twin updater (qnx-building-gateway)',
                        'timestamp': '{{time}}'},
             'imports': [], 'schemas': IFCX_STATE_SCHEMAS,
             'data': [{'path': node_id(f'point/{p["path"]}'), 'point': p['path'], 'type': p['type']} for p in points]}
    with open(os.path.join(os.path.dirname(path), name + '.in'), 'w', encoding='utf-8', newline='\n') as f:
        json.dump(layer, f, indent=1, ensure_ascii=False)
        f.write('\n')
    return len(data)


def write(doc, points, out, site_name, site, topics):
    """Write <site_name>.ifc and .ids; returns the point file errors. Skipped when no equipment has IFC data."""
    if not any(isinstance(v, dict) and EXT_IFC in v.get('$extensions', {}) for k, v in doc.items()
               if not k.startswith('$')):
        return []
    elements, errors = plan(doc, points)
    if not errors:
        rooms, places, errors = layout.layout(doc, elements)
        errors = errors or geometry.build(doc, rooms, places, elements)[1]
    if errors:
        return errors
    title = doc.get('$displayName', site_name)
    date = time.strftime('%Y-%m-%d', time.gmtime(int(os.environ.get('SOURCE_DATE_EPOCH', time.time()))))
    write_ifc(doc, points, elements, os.path.join(out, f'{site_name}.ifc'), site, lambda p: topics(site_name, p), title)
    write_ids(doc, points, elements, os.path.join(out, f'{site_name}.ids'), title, date)
    write_ifcx(doc, points, elements, os.path.join(out, f'{site_name}.ifcx'), lambda p: topics(site_name, p),
               title, date)
    return []
