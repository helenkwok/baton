"""Where things are in the plant, for the generated models (OpenUSD, IFC 4.3, IFCX). Used by usdgen.py and ifcgen.py.

Point file: $extensions.io.github.helenkwok.place
  on the document:  { "$base": "Sequence",
                      "rooms": { "<room>": { "origin": [x, y, z], "size": [w, d] }, ... },
                      "gateway": { "room": "<room>", "at": [...], "size": [...], "shape": "box" },
                      "site-feeds": { "room": "site", "at": [...], "size": [...], "shape": "cylinder" },
                      "walls": {...}, "pipes": [...] }   (geometry.py)
  on an element (an equipment, or a point that is its own element):
                    { "$base": "Sequence", "at": [x, y, z], "size": [w, d, h], "shape": "box" | "cylinder" }

Metres, Z up. A room is a space ("plant-room", an IfcSpace element such as "office-1"), a storey ("basement") or
"site"; its origin is in building coordinates (the building sits at the site's origin) and its floor covers
[0, w] x [0, d]. An element's "at" is the centre of its base in its room's coordinates, and its room is its
"in" (ifcgen.plan). Whatever the point file leaves out is laid out automatically: a row per room, sensors and
actuators on top of the equipment they serve. The layout is schematic unless the point file says otherwise.

SPDX-License-Identifier: Apache-2.0
"""
EXT_PLACE = 'io.github.helenkwok.place'
GATEWAY = 'qnx-building-gateway'      # same key as ifcgen.GATEWAY
SITE_FEEDS = '$site'                  # the site's own points (outside data feeds), shown as a mast

# default (shape, w, d, h, mounting height of the base) by IFC class or class.predefined type
DEFAULTS = {
    'IfcUnitaryEquipment': ('box', 3.0, 1.5, 1.8, 0.0),
    'IfcPump': ('cylinder', 0.7, 0.7, 0.7, 0.0),
    'IfcFlowMeter': ('box', 0.5, 0.35, 0.35, 0.8),
    'IfcFlowMeter.ENERGYMETER': ('box', 0.4, 0.2, 0.6, 1.2),
    'IfcTank': ('cylinder', 3.0, 3.0, 3.0, 0.0),
    'IfcElectricFlowStorageDevice': ('box', 0.6, 0.8, 1.2, 0.0),
    'IfcController': ('box', 0.6, 0.3, 0.8, 1.0),
    'IfcSensor': ('box', 0.15, 0.15, 0.15, 1.5),
    'IfcActuator': ('box', 0.25, 0.25, 0.25, 1.0),
    'IfcLightFixture': ('cylinder', 0.6, 0.6, 0.08, 2.6),
    'IfcShadingDevice': ('box', 1.2, 0.05, 1.4, 0.8),
    'IfcCommunicationsAppliance': ('box', 0.1, 0.07, 0.03, 1.0),
    'site-feeds': ('cylinder', 0.1, 0.1, 3.0, 0.0),
}
ROOM_ORDER = ('plant-room', 'office-1', 'basement', 'site')
GAP, MARGIN = 1.0, 0.8
BASEMENT_Z = -3.0                     # = the basement storey's elevation in the IFC model


def _ext(item):
    return (item or {}).get('$extensions', {}).get(EXT_PLACE) if isinstance(item, dict) else None


def _vec(v, n):
    return isinstance(v, list) and len(v) == n and all(isinstance(x, (int, float)) and not isinstance(x, bool)
                                                       for x in v)


def _item(doc, key):
    """The point-file item an element comes from: an equipment, or a point of one."""
    eq, _, pt = key.partition('/')
    item = doc.get(eq)
    return item.get(pt) if pt and isinstance(item, dict) else item


def _check(where, e, errors, need_room=False):
    # entries inside the document's extension (gateway, site-feeds: need_room) share its $base
    if not need_room and e.get('$base') != 'Sequence':
        errors.append(f'{where}: $extensions.{EXT_PLACE} must have $base Sequence')
        return None
    if not _vec(e.get('at'), 3) or not _vec(e.get('size'), 3) or e.get('shape') not in ('box', 'cylinder'):
        errors.append(f'{where}: {EXT_PLACE} needs "at" [x, y, z], "size" [w, d, h] (metres) and "shape" box|cylinder')
        return None
    if need_room and not isinstance(e.get('room'), str):
        errors.append(f'{where}: {EXT_PLACE} needs "room"')
        return None
    return e


def default_shape(entity, ptype):
    return DEFAULTS.get(f'{entity}.{ptype}') or DEFAULTS.get(entity) or DEFAULTS['IfcSensor']


def mounted_on(key, v, elements):
    """The equipment a sensor or actuator sits on (the one it serves, in the same room), or None."""
    s = elements.get(v['serves']) if v.get('serves') else None
    if v['entity'] in ('IfcSensor', 'IfcActuator') and s is not None and s['in'] == v['in']:
        return v['serves']
    return None


def layout(doc, elements):
    """Rooms {room: {'origin', 'size'}} and places {key: {'room', 'at', 'size', 'shape'}}, plus point file errors.
    Keys are those of ifcgen.plan, plus GATEWAY and SITE_FEEDS (if the site has points)."""
    errors = []
    top = _ext(doc) or {}
    if top and top.get('$base') != 'Sequence':
        errors.append(f'document: $extensions.{EXT_PLACE} must have $base Sequence')
        top = {}
    keys = [k for k, v in elements.items() if v['entity'] not in ('IfcSite', 'IfcSpace')]
    room = {k: elements[k]['in'] for k in keys}
    room[GATEWAY] = (top.get('gateway') or {}).get('room', 'plant-room')
    if SITE_FEEDS in elements:
        room[SITE_FEEDS] = (top.get('site-feeds') or {}).get('room', 'site')
    places = {}
    for k in list(keys) + [GATEWAY] + ([SITE_FEEDS] if SITE_FEEDS in elements else []):
        if k == GATEWAY:
            e, where, need = top.get('gateway'), 'document gateway', True
            d = DEFAULTS['IfcCommunicationsAppliance']
        elif k == SITE_FEEDS:
            e, where, need = top.get('site-feeds'), 'document site-feeds', True
            d = DEFAULTS['site-feeds']
        else:
            e, where, need = _ext(_item(doc, k)), k, False
            d = default_shape(elements[k]['entity'], elements[k]['type'])
        if e is not None and _check(where, e, errors, need):
            places[k] = {'room': room[k], 'at': tuple(float(x) for x in e['at']),
                         'size': tuple(float(x) for x in e['size']), 'shape': e['shape'], 'given': True}
        else:
            places[k] = {'room': room[k], 'at': None, 'size': d[1:4], 'shape': d[0], 'given': False, 'mount': d[4]}
    # automatic places: mounted ones on top of their equipment, the others in a row per room
    rooms_used = []
    for k, p in places.items():
        if p['room'] not in rooms_used:
            rooms_used.append(p['room'])
    for r in rooms_used:
        x = MARGIN
        for k, p in places.items():
            if p['room'] != r or p['given'] or (k in elements and mounted_on(k, elements[k], elements)):
                continue
            w, d_, h = p['size']
            p['at'] = (x + w / 2, 1.0 + d_ / 2, p['mount'])
            x += w + GAP
    for k in keys:
        p, parent = places[k], mounted_on(k, elements[k], elements)
        if p['at'] is None and parent:
            kids = [c for c in keys if mounted_on(c, elements[c], elements) == parent]
            pp = places[parent]
            i = kids.index(k)
            p['at'] = (pp['at'][0] - pp['size'][0] / 2 + (i + 1) * pp['size'][0] / (len(kids) + 1), pp['at'][1],
                       pp['at'][2] + pp['size'][2])
    # rooms: from the point file, else sized to what is in them
    given_rooms = top.get('rooms') or {}
    rooms = {}
    for r in sorted(set(rooms_used) | set(given_rooms), key=lambda n: (ROOM_ORDER.index(n) if n in ROOM_ORDER else 99, n)):
        g = given_rooms.get(r)
        if g is not None:
            if not (_vec(g.get('origin'), 3) and _vec(g.get('size'), 2)):
                errors.append(f'document: {EXT_PLACE} room {r!r} needs "origin" [x, y, z] and "size" [w, d]')
                continue
            rooms[r] = {'origin': tuple(float(x) for x in g['origin']), 'size': tuple(float(x) for x in g['size'])}
            continue
        inside = [p for p in places.values() if p['room'] == r]
        w = max([p['at'][0] + p['size'][0] / 2 for p in inside] + [5.0 - MARGIN]) + MARGIN
        d = max([p['at'][1] + p['size'][1] / 2 for p in inside] + [4.0 - 1.0]) + 1.0
        rooms[r] = {'origin': None, 'size': (w, d)}
    w_plant = rooms.get('plant-room', {'size': (0.0, 0.0)})['size'][0]
    auto_origin = {'plant-room': (0.0, 0.0, 0.0), 'office-1': (w_plant + 1.0, 0.0, 0.0),
                   'basement': (0.0, 0.0, BASEMENT_Z)}
    for r, v in rooms.items():
        if v['origin'] is None:
            v['origin'] = auto_origin.get(r) or (0.0, -(v['size'][1] + 2.0), 0.0)
    for k, p in places.items():
        if p['room'] not in rooms:
            errors.append(f'{k}: room {p["room"]!r} has no origin and size')
    return rooms, places, errors
