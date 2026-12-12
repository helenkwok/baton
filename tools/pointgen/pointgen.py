#!/usr/bin/env python3
"""Generate gateway configuration from an ISO 16484-5 Annex Z (CSML JSON) point file.

usage:
  pointgen.py POINTS.csml.json [--site SITE.json] --out DIR [--site-name NAME]

Writes to DIR:
  points.conf        tab-separated point table read by the QNX gateway (/dev/bms)
  override-release.conf  points whose overdue operator overrides bmsd releases itself (bmsd -A; point extension
                     "override": "auto-release"); every other override is escalated when overdue, never dropped
  connections.conf   field connections from the site file (not committed: it holds addresses)
  mqtt-topics.json   point path -> MQTT state/command topics
  mqtt.conf          the same as a tab-separated table for the QNX MQTT client
  ha-discovery.conf  Home Assistant discovery messages, one per line, published by the MQTT client
  ha-discovery/      Home Assistant MQTT discovery payloads, one file per point
  ha-opcua.yaml      Home Assistant package for the KVSoong/asyncua OPC UA integration (--opcua-url), read-only
  bacnet-objects.json  object list for the BACnet gateway server (ISO 16484-5 Annex H.2 object choice)
  modbus-map.conf    register map of the gateway's own Modbus TCP server (also listed in points.md)
  ask.conf           equipment and point descriptions, building-model links and roles for the question service (askd)
  map-points.json    site position (site file "location") and point list for the host-side map (host/bento)
  points.md          point and function list
  <site-name>.ifc    IFC 4.3 model of the plant (equipment, sensors, spaces, walls, pipes) with each point's link (ifcgen.py)
  <site-name>.ids    IDS file that checks the model's point links against this point file
  <site-name>.ifcx   the same model in IFC 5 alpha (IFCX JSON)
  <site-name>-state.ifc.in, <site-name>-state.ifcx.in
                     templates of the live model for the twin updater (host/bento): IFC 4.3 with a state property
                     set per point, and the IFCX layer that adds each point node's state
  <site-name>.usda   OpenUSD layer of the plant: equipment, walls, pipes, each point an attribute (usdgen.py; gateway/usdd)
  <site-name>-alarms.json  each point's alarm rule as usdd reads it from the stage ("true", "false" or ">N"), for the
                     twin's replay of the history store (host/twin, served by host/bento's twin updater)

Only the Python standard library is used.
"""
import argparse
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ifcgen  # noqa: E402  (next to this file; found also when run with python -I)
import usdgen  # noqa: E402

EXT = 'io.github.helenkwok.'
PROTOCOLS = {'bacnet-ip', 'modbus-rtu', 'modbus-tcp', 'open-meteo', 'mqtt', 'lora', 'lorawan', 'snmp', 'mbus', 'knx', 'calculated', 'control', 'forecast'}
LORA_FIELDS = 3                     # 16-bit readings per radio frame (gateway/lorad)
TTS_ID_RE = re.compile(r'^[a-z0-9](?:-?[a-z0-9]){2,}$')   # The Things Stack device ids
FIELD_RE = re.compile(r'^[A-Za-z_][A-Za-z0-9_]{0,46}$')    # a field of the uplink's decoded_payload
GA_RE = re.compile(r'^(\d{1,2})/(\d)/(\d{1,3})$')    # KNX group address, 3-level (main/middle/sub)
KNX_DPTS = {1, 5, 7, 8, 9, 12, 13, 14}                 # datapoint types gateway/knxcd encodes and decodes
OID_RE = re.compile(r'^1\.3(\.(0|[1-9][0-9]{0,9})){2,40}$')   # numeric OID of one instance (gateway/snmpcd)
# control loops (gateway/ctrld): each point has a role; (type, writable) per role
CONTROL_ROLES = {'enable': ('bool', True), 'setpoint': ('real', True), 'output': ('real', False),
                 'latency': ('real', False)}
CONTROL_KEYS = ('mode', 'measured', 'command', 'priority', 'kp', 'ki', 'period-ms', 'deadband', 'x1', 'y1', 'x2', 'y2',
                'requests', 'sp-min', 'trim', 'respond', 'respond-max', 'ignore', 'step-s', 'delay-s', 'device',
                'lockout', 'lockout-db', 'min-on-s', 'min-off-s', 'no-request-s', 'pump', 'proof', 'overrun-s')
# mode "pi" (default): PI loop holding measured at the setpoint; mode "reset": the command is a straight line through
# (x1, y1) and (x2, y2) of the measured point, held at y1 below x1 and at y2 above x2 (e.g. an outdoor-air reset)
# mode "trim-respond": ASHRAE Guideline 36 trim and respond on the summed requests points, under that reset line
# (optional device: a point that must be on for it to run, e.g. the plant enable)
# mode "plant-enable": Guideline 36 hot-water plant enable, commanding an on/off point from the requests and an
# outdoor-air lockout (measured is the outdoor temperature); optionally with the plant's pump (pump: its run
# command, proof: the Boolean points that prove flow, overrun-s: how long the pump runs on after the heat pump stops)
CONTROL_MODES = ('pi', 'reset', 'trim-respond', 'plant-enable')
TR_NUMBERS = ('sp-min', 'trim', 'respond', 'respond-max', 'ignore', 'step-s', 'delay-s')
PE_NUMBERS = ('lockout', 'lockout-db', 'ignore', 'min-on-s', 'min-off-s', 'no-request-s')
TABLES = {'coil': 'co', 'discrete-input': 'di', 'holding-register': 'hr', 'input-register': 'ir'}
READ_ONLY_TABLES = {'discrete-input', 'input-register'}
ENCODINGS = {'uint16': 1, 'int16': 1, 'float32-abcd': 2, 'uint32-abcd': 2}   # registers each takes (ABCD: high word first)
BACNET_TYPES = {'analog-input', 'analog-output', 'analog-value', 'binary-input', 'binary-output', 'binary-value'}
NAME_RE = re.compile(r'^[a-z0-9]+(-[a-z0-9]+)*$')

# BACnet engineering units -> (Home Assistant unit, device_class, state_class)
UNITS = {
    'degrees-celsius': ('°C', 'temperature', 'measurement'),
    'percent': ('%', None, 'measurement'),
    'percent-relative-humidity': ('%', 'humidity', 'measurement'),
    'hertz': ('Hz', 'frequency', 'measurement'),
    'kilowatts': ('kW', 'power', 'measurement'),
    'megawatts': ('MW', 'power', 'measurement'),
    'micrograms-per-cubic-meter': ('µg/m³', None, 'measurement'),
    'kilowatt-hours': ('kWh', 'energy', 'total_increasing'),
    'amperes': ('A', 'current', 'measurement'),
    'volts': ('V', 'voltage', 'measurement'),
    'minutes': ('min', 'duration', 'measurement'),
    'hours': ('h', 'duration', 'total_increasing'),
    'cubic-meters-per-hour': ('m³/h', 'volume_flow_rate', 'measurement'),
    'cubic-meters': ('m³', 'water', 'total_increasing'),
    'kilopascals': ('kPa', 'pressure', 'measurement'),
    'watts-per-square-meter': ('W/m²', 'irradiance', 'measurement'),
    'no-units': (None, None, 'measurement'),
}


class PointError(Exception):
    pass


def ext(item, name):
    e = item.get('$extensions', {}).get(EXT + name)
    if e is not None and e.get('$base') != 'Sequence':
        raise PointError(f'$extensions.{EXT}{name} must have $base Sequence')
    return e


def read_json(path):
    with open(path, encoding='utf-8') as f:
        return json.load(f)


def write_json(path, obj):
    with open(path, 'w', encoding='utf-8') as f:
        json.dump(obj, f, indent=1, ensure_ascii=False)


def load_points(path):
    doc = read_json(path)
    if doc.get('$base') != 'Collection' or doc.get('$name') != '.csml':
        raise PointError('top level must be a Collection named ".csml" (ISO 16484-5 Z.2)')
    points, errors = [], []
    for eq_name, eq in doc.items():
        if eq_name.startswith('$') or not isinstance(eq, dict):
            continue
        if eq.get('$base') != 'Collection':
            errors.append(f'{eq_name}: equipment must be a Collection')
            continue
        if not NAME_RE.match(eq_name):
            errors.append(f'{eq_name}: names use lower-case words joined by "-"')
        e = ext(eq, 'equipment') or {}
        protocol = e.get('protocol')
        if protocol not in PROTOCOLS:
            errors.append(f'{eq_name}: protocol {protocol!r} not one of {sorted(PROTOCOLS)}')
            continue
        for p_name, p in eq.items():
            if p_name.startswith('$') or not isinstance(p, dict):
                continue
            where = f'{eq_name}/{p_name}'
            if not NAME_RE.match(p_name):
                errors.append(f'{where}: names use lower-case words joined by "-"')
            base = p.get('$base')
            if base not in ('Real', 'Boolean'):
                errors.append(f'{where}: $base {base!r} not supported (Real, Boolean)')
                continue
            pe = ext(p, 'point')
            if pe is None:
                errors.append(f'{where}: missing $extensions.{EXT}point')
                continue
            pt = {
                'equipment': eq_name, 'point': p_name, 'path': where, 'type': 'real' if base == 'Real' else 'bool',
                'protocol': 'calculated' if 'calculated' in pe else protocol,
                'connection': e.get('connection', ''), 'device': e.get('device', 0),
                'writable': bool(p.get('$writable', False)),
                'min': p.get('$minimum'), 'max': p.get('$maximum'),
                'units': p.get('$units', 'no-units' if base == 'Real' else ''),
                'units_text': p.get('$unitsText'),
                'display': p.get('$displayName', p_name), 'description': p.get('$description', ''),
                'poll_ms': int(pe.get('poll-ms', 1000)),
                'encoding': '-', 'scale': 1.0, 'locator': '-',
                'kind': e.get('kind', ''), 'equipment_display': eq.get('$displayName', eq_name),
            }
            if protocol == 'control':
                pt['loop'] = e
            pt['override'] = pe.get('override', 'review')
            if pt['override'] not in ('review', 'auto-release'):
                errors.append(f'{where}: override must be "review" or "auto-release", not {pt["override"]!r}')
            elif pt['override'] != 'review' and not pt['writable']:
                errors.append(f'{where}: override applies only to writable points')
            try:
                fill_locator(pt, pe, e)
            except PointError as err:
                errors.append(f'{where}: {err}')
                continue
            if pt['units'] and pt['units'] not in UNITS and base == 'Real':
                errors.append(f'{where}: units {pt["units"]!r} has no mapping (add it to UNITS)')
            points.append(pt)
    check_overlaps(points, errors)
    check_loops(points, errors)
    paths = [p['path'] for p in points]
    for dup in {x for x in paths if paths.count(x) > 1}:
        errors.append(f'{dup}: defined twice')
    known = set(paths)
    for p in points:
        if p['protocol'] in ('calculated', 'forecast'):
            for ref in re.findall(r'[a-z0-9-]+/[a-z0-9-]+', p['locator']):
                if ref not in known:
                    errors.append(f'{p["path"]}: {p["protocol"]} point refers to unknown point {ref}')
    if errors:
        raise PointError('\n'.join(errors))
    return doc, points


def plant_pump_errors(name, loop, by_path):
    '''the plant-enable loop's optional pump: a writable Boolean run command and 1 to 8 Boolean proof points'''
    errors = []
    if not any(k in loop for k in ('pump', 'proof', 'overrun-s')):
        return errors
    pump, proof = by_path.get(loop.get('pump')), loop.get('proof')
    if not pump or pump['type'] != 'bool' or not pump['writable']:
        errors.append(f'{name}: pump must name a writable Boolean point, not {loop.get("pump")!r}')
    if not isinstance(proof, list) or not 1 <= len(proof) <= 8:
        errors.append(f'{name}: a pump needs proof: a list of 1 to 8 Boolean points that prove flow')
    else:
        for f in proof:
            if not by_path.get(f) or by_path[f]['type'] != 'bool':
                errors.append(f'{name}: proof point {f!r} must name a Boolean point')
    v = loop.get('overrun-s', 180)
    if not isinstance(v, (int, float)) or isinstance(v, bool) or v < 0:
        errors.append(f'{name}: overrun-s must be a number >= 0')
    return errors


def check_loops(points, errors):
    """A control loop needs each role once, a measured point and a writable Real point to command."""
    by_path = {p['path']: p for p in points}
    loops = {}
    for p in points:
        if p['protocol'] == 'control':
            loops.setdefault(p['equipment'], []).append(p)
    for name, pts in loops.items():
        roles = [p['locator'] for p in pts]
        for r in CONTROL_ROLES:
            if roles.count(r) != 1:
                errors.append(f'{name}: a control loop needs exactly one {r} point')
        loop = pts[0]['loop']
        meas, cmd = by_path.get(loop.get('measured')), by_path.get(loop.get('command'))
        if not meas or meas['type'] != 'real':
            errors.append(f'{name}: measured must name a Real point, not {loop.get("measured")!r}')
        mode = loop.get('mode', 'pi')
        if mode == 'plant-enable':
            if not cmd or cmd['type'] != 'bool' or not cmd['writable']:
                errors.append(f'{name}: plant-enable must command a writable Boolean point, not {loop.get("command")!r}')
        elif not cmd or cmd['type'] != 'real' or not cmd['writable']:
            errors.append(f'{name}: command must name a writable Real point, not {loop.get("command")!r}')
        prio = loop.get('priority', 16)
        if not isinstance(prio, int) or not 1 <= prio <= 16 or prio == 6:
            errors.append(f'{name}: priority must be 1..16 and not 6 (minimum on/off time)')
        for k in ('kp', 'ki', 'deadband'):
            if not isinstance(loop.get(k, 0), (int, float)) or loop.get(k, 0) < 0:
                errors.append(f'{name}: {k} must be a number >= 0')
        if mode in ('trim-respond', 'plant-enable'):
            reqs = loop.get('requests')
            if not isinstance(reqs, list) or not reqs or len(reqs) > 8:
                errors.append(f'{name}: {mode} needs requests: a list of 1 to 8 Real points')
            else:
                for r in reqs:
                    if not by_path.get(r) or by_path[r]['type'] != 'real':
                        errors.append(f'{name}: request point {r!r} must name a Real point')
        if 'device' in loop and (mode != 'trim-respond' or not by_path.get(loop['device'])):
            errors.append(f'{name}: device is for trim-respond and must name a point, not {loop["device"]!r}')
        if mode not in CONTROL_MODES:
            errors.append(f'{name}: mode must be one of {list(CONTROL_MODES)}')
        elif mode == 'plant-enable':
            for k in PE_NUMBERS:
                v = loop.get(k)
                if not isinstance(v, (int, float)) or isinstance(v, bool) or (k != 'lockout' and v < 0):
                    errors.append(f'{name}: plant-enable needs a number {k}' + ('' if k == 'lockout' else ' >= 0'))
            errors += plant_pump_errors(name, loop, by_path)
        elif mode in ('reset', 'trim-respond'):
            if mode == 'trim-respond':
                for k in TR_NUMBERS:
                    v = loop.get(k)
                    if not isinstance(v, (int, float)) or isinstance(v, bool):
                        errors.append(f'{name}: trim-respond needs a number {k}')
                if isinstance(loop.get('step-s'), (int, float)) and loop['step-s'] <= 0:
                    errors.append(f'{name}: step-s must be > 0')
                if (isinstance(loop.get('trim'), (int, float)) and isinstance(loop.get('respond'), (int, float))
                        and loop['trim'] * loop['respond'] >= 0):
                    errors.append(f'{name}: trim and respond must have opposite signs')
            xy = [loop.get(k) for k in ('x1', 'y1', 'x2', 'y2')]
            if not all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in xy) or xy[0] >= xy[2]:
                errors.append(f'{name}: a reset needs numbers x1 < x2, y1 and y2')
            elif cmd:
                lo, hi = cmd.get('min'), cmd.get('max')
                for y in (xy[1], xy[3]):
                    if (lo is not None and y < lo) or (hi is not None and y > hi):
                        errors.append(f'{name}: reset value {y} is outside {loop.get("command")}\'s limits')
        period = loop.get('period-ms', 1000)
        if not isinstance(period, int) or not 10 <= period <= 60000:
            errors.append(f'{name}: period-ms must be 10..60000')
        for p in pts:
            p['poll_ms'] = period           # ctrld updates its points every cycle: stale if it stops


def fill_locator(pt, pe, eq_ext=None):
    proto = pt['protocol']
    if proto == 'control':
        role = pe.get('control')
        if role not in CONTROL_ROLES:
            raise PointError(f'control points need a role (control) in {sorted(CONTROL_ROLES)}')
        if CONTROL_ROLES[role] != (pt['type'], pt['writable']):
            t, w = CONTROL_ROLES[role]
            raise PointError(f'the {role} point of a loop is {"a writable" if w else "a read-only"} '
                             f'{"Boolean" if t == "bool" else "Real"}')
        pt['locator'] = role
        if not pt['connection']:
            raise PointError('a control loop needs a connection (the name ctrld is started with)')
        pt['device'] = 0
    elif proto == 'calculated':
        expr = pe['calculated']
        m = re.fullmatch(r'([a-z0-9-]+/[a-z0-9-]+) ([-+*/]) ([a-z0-9-]+/[a-z0-9-]+)', expr)
        if not m:
            raise PointError('calculated must be "<point> <op> <point>" with op one of + - * /')
        op = {'+': 'add', '-': 'sub', '*': 'mul', '/': 'div'}[m.group(2)]
        pt['locator'] = f'{op}({m.group(1)},{m.group(3)})'
        pt['connection'], pt['device'] = '-', 0
        if pt['writable']:
            raise PointError('a calculated point cannot be writable')
    elif proto == 'bacnet-ip':
        obj = pe.get('object', '')
        m = re.fullmatch(r'([a-z-]+),(\d+)', obj)
        if not m or m.group(1) not in BACNET_TYPES:
            raise PointError(f'object {obj!r} must be "<type>,<instance>" with type in {sorted(BACNET_TYPES)}')
        pt['locator'] = f'{m.group(1)}:{m.group(2)}'
        if (m.group(1).startswith('binary')) != (pt['type'] == 'bool'):
            raise PointError('binary objects map to Boolean points, analog objects to Real points')
    elif proto in ('modbus-rtu', 'modbus-tcp'):
        table = pe.get('table')
        if table not in TABLES:
            raise PointError(f'table {table!r} not one of {sorted(TABLES)}')
        addr = pe.get('address')
        if not isinstance(addr, int) or not 0 <= addr <= 65535:
            raise PointError('address must be 0..65535 (protocol address, 0-based)')
        if pt['writable'] and table in READ_ONLY_TABLES:
            raise PointError(f'{table} is read-only in Modbus; use a coil or holding register for a writable point')
        bit = table in ('coil', 'discrete-input')
        if bit != (pt['type'] == 'bool'):
            raise PointError('coils and discrete inputs map to Boolean points, registers to Real points')
        if not bit:
            enc = pe.get('encoding', 'uint16')
            if enc not in ENCODINGS:
                raise PointError(f'encoding {enc!r} not one of {sorted(ENCODINGS)}')
            if enc == 'uint32-abcd' and pt['writable']:
                raise PointError('uint32-abcd points are read-only (counters); command a uint16, int16 or float32 register')
            pt['encoding'] = enc
            pt['scale'] = float(pe.get('scale', 1.0))
        pt['locator'] = f'{TABLES[table]}:{addr}'
        if not isinstance(pt['device'], int) or not 1 <= pt['device'] <= 247:
            raise PointError('Modbus unit id (equipment device) must be 1..247')
    elif proto == 'forecast':
        # gateway/forecastd: <target> forecast <hours> ahead, or the mean absolute error of that forecast (metric mae);
        # the connection is the weather connection (site position for the Open-Meteo hourly forecast)
        target, hours, metric = pe.get('target', ''), pe.get('hours'), pe.get('metric')
        if not re.fullmatch(r'[a-z0-9-]+/[a-z0-9-]+', target):
            raise PointError('forecast points need a target point "<equipment>/<point>"')
        if not isinstance(hours, int) or not 1 <= hours <= 48:
            raise PointError('forecast points need hours 1..48 (how far ahead)')
        if metric not in (None, 'mae'):
            raise PointError('metric, if given, must be "mae" (mean absolute error of the forecast, last 24 h)')
        if 'poll-ms' not in pe:
            raise PointError('forecast points need poll-ms: how often forecastd publishes (stale after 3 of them)')
        if pt['type'] != 'real' or pt['writable']:
            raise PointError('forecast points are read-only Real points')
        pt['locator'] = f'{"mae:" if metric else ""}{target}@{hours}h'
        pt['device'] = 0
    elif proto == 'open-meteo':
        field = pe.get('field')
        if not field:
            raise PointError('open-meteo points need a field')
        pt['locator'] = field
        if pt['writable']:
            raise PointError('weather points cannot be writable')
    elif proto == 'mqtt':
        # fed from outside on ext/<site>/<path> (set in main, once the site name is known)
        if 'poll-ms' not in pe:
            raise PointError('mqtt points need poll-ms: how often the source publishes (stale after 3 of them)')
        pt['connection'], pt['device'] = '-', 0
        if pt['writable']:
            raise PointError('points fed over MQTT cannot be writable')
    elif proto == 'lora':
        # one 16-bit reading of a node's radio frame (gateway/lorad); the node id is the equipment's device
        field = pe.get('field')
        if not isinstance(field, int) or not 0 <= field < LORA_FIELDS:
            raise PointError(f'lora points need a field 0..{LORA_FIELDS - 1} (position in the frame)')
        enc = pe.get('encoding', 'int16')
        if enc not in ('int16', 'uint16'):
            raise PointError('lora readings are int16 or uint16')
        if 'poll-ms' not in pe:
            raise PointError('lora points need poll-ms: how often the node sends (stale after 3 of them)')
        if not isinstance(pt['device'], int) or not 1 <= pt['device'] <= 255:
            raise PointError('the LoRa node id (equipment device) must be 1..255')
        if pt['type'] != 'real' or pt['writable']:
            raise PointError('lora points are read-only Real points')
        if not pt['connection']:
            raise PointError('lora equipment needs a connection (the radio lorad is started for)')
        pt['locator'], pt['encoding'], pt['scale'] = str(field), enc, float(pe.get('scale', 1.0))
    elif proto == 'lorawan':
        # a field of a LoRaWAN device's decoded uplink from The Things Stack (gateway/ttsd)
        dev, field = (eq_ext or {}).get('end-device', ''), pe.get('field')
        if not TTS_ID_RE.match(dev) or len(dev) > 36:
            raise PointError('lorawan equipment needs end-device: the device id in The Things Stack')
        if not isinstance(field, str) or not FIELD_RE.match(field):
            raise PointError('lorawan points need a field: a name in the uplink\'s decoded_payload')
        if 'poll-ms' not in pe:
            raise PointError('lorawan points need poll-ms: how often the device sends (stale after 3 of them)')
        if pt['writable']:
            raise PointError('lorawan points are read-only (uplinks only)')
        if not pt['connection']:
            raise PointError('lorawan equipment needs a connection (the network server ttsd is started for)')
        pt['locator'], pt['device'] = f'{dev}/{field}', 0
    elif proto == 'snmp':
        # one object instance read over SNMP (gateway/snmpcd), by numeric OID so no MIB files are needed on the device
        oid = pe.get('oid', '')
        if not isinstance(oid, str) or not OID_RE.match(oid) or len(oid) > 95:
            raise PointError('snmp points need an oid: the numeric OID of one instance, e.g. 1.3.6.1.2.1.33.1.2.4.0')
        if not pt['connection']:
            raise PointError('snmp equipment needs a connection (the agent snmpcd polls)')
        if pt['type'] == 'bool':
            # Boolean from an enumerated INTEGER: true when the value is one of true-values
            tv = pe.get('true-values')
            if not isinstance(tv, list) or not tv or not all(isinstance(v, int) and 0 <= v <= 9999 for v in tv):
                raise PointError('snmp Boolean points need true-values: the INTEGER values that mean true')
            pt['encoding'] = 'in:' + ','.join(str(v) for v in tv)
            if len(pt['encoding']) > 15:
                raise PointError('true-values too long (at most 15 characters as "in:a,b,...")')
            if pt['writable']:
                raise PointError('snmp Boolean points are read-only (write enumerations as Real points)')
        else:
            pt['encoding'], pt['scale'] = 'num', float(pe.get('scale', 1.0))
            if pt['scale'] == 0:
                raise PointError('scale must not be 0')
        pt['locator'], pt['device'] = oid, 0
    elif proto == 'mbus':
        # one data record of a meter's RSP_UD answer (EN 13757-3), by its position in the answer (gateway/mbusd);
        # the value comes normalised by libmbus (Wh, m3, W, m3/h, degrees C), so scale turns Wh into kWh and so on
        rec = pe.get('record')
        if not isinstance(rec, int) or not 0 <= rec <= 99:
            raise PointError('mbus points need a record: the position of the data record in the meter\'s answer, 0..99')
        if not isinstance(pt['device'], int) or not 1 <= pt['device'] <= 250:
            raise PointError('the M-Bus primary address (equipment device) must be 1..250')
        if pt['type'] != 'real' or pt['writable']:
            raise PointError('mbus points are read-only Real points (meter readings)')
        if not pt['connection']:
            raise PointError('mbus equipment needs a connection (the M-Bus line or TCP gateway mbusd polls)')
        pt['locator'], pt['encoding'], pt['scale'] = str(rec), 'num', float(pe.get('scale', 1.0))
    elif proto == 'knx':
        # KNXnet/IP routing (gateway/knxcd): a status group address the value is read from and, for a writable
        # point, a separate group address commands are written to (the usual KNX pattern)
        def ga(text, what):
            m = GA_RE.match(text) if isinstance(text, str) else None
            if not m or int(m.group(1)) > 31 or int(m.group(2)) > 7 or int(m.group(3)) > 255:
                raise PointError(f'{what} must be a 3-level group address main/middle/sub (0..31/0..7/0..255)')
            return text
        status = ga(pe.get('group'), 'group')
        dpt = pe.get('dpt', '')
        m = re.fullmatch(r'(\d{1,3})\.(\d{3})', dpt) if isinstance(dpt, str) else None
        if not m or int(m.group(1)) not in KNX_DPTS:
            raise PointError(f'knx points need a dpt "main.sub" with main in {sorted(KNX_DPTS)}, e.g. "9.001"')
        if (int(m.group(1)) == 1) != (pt['type'] == 'bool'):
            raise PointError('DPT 1.x maps to Boolean points, the other DPTs to Real points')
        if pt['writable']:
            write = ga(pe.get('write-group'), 'write-group (for a writable point)')
            pt['locator'] = f'{status},{write}'
        else:
            if 'write-group' in pe:
                raise PointError('write-group is only for writable points')
            pt['locator'] = status
        if not pt['connection']:
            raise PointError('knx equipment needs a connection (the KNX IP network knxcd joins)')
        pt['encoding'], pt['device'] = dpt, 0




def feed_topic(site_name, p):
    """Topic an outside feed publishes a point's value on (protocol mqtt); mqttd subscribes to it."""
    return f'ext/{site_name}/{p["path"]}'


def check_overlaps(points, errors):
    used = {}
    for p in points:
        if p['protocol'] not in ('modbus-rtu', 'modbus-tcp'):
            continue
        table, addr = p['locator'].split(':')
        width = ENCODINGS.get(p['encoding'], 1)
        for a in range(int(addr), int(addr) + width):
            key = (p['connection'], p['device'], table, a)
            if key in used:
                errors.append(f'{p["path"]}: register {table}:{a} on unit {p["device"]} already used by {used[key]}')
            used[key] = p['path']
    objs = {}
    for p in points:
        if p['protocol'] == 'bacnet-ip':
            key = (p['connection'], p['device'], p['locator'])
            if key in objs:
                errors.append(f'{p["path"]}: object {p["locator"]} already used by {objs[key]}')
            objs[key] = p['path']
    fields = {}
    for p in points:
        if p['protocol'] in ('lora', 'mbus'):
            key = (p['connection'], p['device'], p['locator'])
            if key in fields:
                what = 'field' if p['protocol'] == 'lora' else 'record'
                errors.append(f'{p["path"]}: {what} {p["locator"]} of {p["device"]} already used by {fields[key]}')
            fields[key] = p['path']
        if p['protocol'] in ('lorawan', 'snmp', 'knx'):
            key = (p['connection'], p['locator'].split(',')[0])
            if key in fields:
                errors.append(f'{p["path"]}: {p["locator"]} already used by {fields[key]}')
            fields[key] = p['path']


def fmt(v):
    return '-' if v is None else (repr(v) if isinstance(v, float) else str(v))


def write_points_conf(points, out):
    cols = ['path', 'type', 'protocol', 'connection', 'device', 'locator', 'encoding', 'scale',
            'writable', 'min', 'max', 'poll_ms', 'units']
    with open(os.path.join(out, 'points.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py; do not edit\n# ' + '\t'.join(cols) + '\n')
        for p in points:
            row = dict(p, writable='rw' if p['writable'] else 'ro', units=p['units'] or '-')
            f.write('\t'.join(fmt(row[c]) for c in cols) + '\n')


def write_override_release(points, out):
    with open(os.path.join(out, 'override-release.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py; do not edit\n# points whose overdue operator overrides bmsd releases '
                'itself (bmsd -A); every other overdue override is escalated, not released\n')
        for p in points:
            if p['override'] == 'auto-release':
                f.write(p['path'] + '\n')


def write_connections(site, points, out):
    loops = {p['connection']: p['loop'] for p in points if p['protocol'] == 'control'}
    needed = sorted({p['connection'] for p in points if p['connection'] not in ('', '-')} - set(loops))
    conns = dict((site or {}).get('connections', {}))
    for name, loop in loops.items():       # a loop's settings live in the point file, not the site file
        conns[name] = {k: (','.join(loop[k]) if isinstance(loop[k], list) else loop[k]) for k in CONTROL_KEYS if k in loop}
    needed += sorted(loops)
    missing = [c for c in needed if c not in conns]
    extra = sorted(c for c in conns if c not in needed)      # e.g. the MQTT broker: not a point source
    with open(os.path.join(out, 'connections.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py from the site file; do not edit\n# name\tkey=value ...\n')
        for c in needed + extra:
            kv = conns.get(c, {})
            bad = [k for k, v in kv.items() if re.search(r'[\s=]', f'{k}{v}')]
            if bad:
                raise PointError(f'site connection {c}: keys/values must not contain spaces or "=": {bad}')
            f.write(c + '\t' + ' '.join(f'{k}={v}' for k, v in sorted(kv.items())) + '\n')
    return missing


def topics(site_name, p):
    base = f'bms/{site_name}/{p["path"]}'
    t = {'state': base, 'command': base + '/set' if p['writable'] else None}
    if p['protocol'] == 'mqtt':
        t['feed'] = feed_topic(site_name, p)
    return t


def ha_discovery(p, site_name):
    """Home Assistant MQTT discovery (topic, payload) for one point.

    State messages are JSON: {"value": ..., "quality": "ok", "time": "...", "command": {...}}; the value is
    read with value_template, the rest becomes entity attributes, and an availability check on quality
    makes the entity "unavailable" when its field device cannot be reached."""
    uid = f'{site_name}-{p["equipment"]}-{p["point"]}'
    tp = topics(site_name, p)
    if p['type'] == 'bool':
        component = 'switch' if p['writable'] else 'binary_sensor'
        cfg = {'value_template': "{{ 'ON' if value_json.value else 'OFF' }}", 'payload_on': 'ON', 'payload_off': 'OFF'}
        if p['writable']:
            cfg.update(state_on='ON', state_off='OFF')
    else:
        component = 'number' if p['writable'] else 'sensor'
        unit, dclass, sclass = UNITS.get(p['units'], (None, None, 'measurement'))
        unit = p['units_text'] or unit
        cfg = {'value_template': '{{ value_json.value }}'}
        if unit:
            cfg['unit_of_measurement'] = unit
        if dclass:
            cfg['device_class'] = dclass
        if component == 'sensor':
            cfg['state_class'] = sclass
        else:
            cfg.update(min=p['min'] if p['min'] is not None else 0,
                       max=p['max'] if p['max'] is not None else 100, step=0.1, mode='box')
    cfg.update({
        'name': p['display'], 'unique_id': uid, 'state_topic': tp['state'], 'json_attributes_topic': tp['state'],
        'availability': [
            {'topic': f'bms/{site_name}/gateway/status', 'payload_available': 'online', 'payload_not_available': 'offline'},
            {'topic': tp['state'], 'value_template': "{{ 'online' if value_json.quality in ['ok', 'out-of-range'] else 'offline' }}"},
        ],
        'availability_mode': 'all',
        'device': {'identifiers': [f'{site_name}-{p["equipment"]}'], 'name': p['equipment_display'],
                   'via_device': f'{site_name}-gateway'},
    })
    if tp['command']:
        cfg['command_topic'] = tp['command']
    return component, uid, f'homeassistant/{component}/{uid}/config', cfg


def write_mqtt(points, out, site_name):
    t = {p['path']: topics(site_name, p) for p in points}
    write_json(os.path.join(out, 'mqtt-topics.json'), t)
    d = os.path.join(out, 'ha-discovery')
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(out, 'mqtt.conf'), 'w', encoding='utf-8', newline='\n') as mq, \
            open(os.path.join(out, 'ha-discovery.conf'), 'w', encoding='utf-8', newline='\n') as hd:
        mq.write(f'# generated by pointgen.py; do not edit\n# site {site_name}\n# path\tstate topic\tcommand topic\n')
        hd.write('# generated by pointgen.py; do not edit\n# discovery topic\tpayload (one-line JSON)\n')
        for p in points:
            tp = topics(site_name, p)
            mq.write(f'{p["path"]}\t{tp["state"]}\t{tp["command"] or "-"}\n')
            component, uid, topic, cfg = ha_discovery(p, site_name)
            hd.write(topic + '\t' + json.dumps(cfg, ensure_ascii=False, separators=(',', ':')) + '\n')
            write_json(os.path.join(d, f'{component}--{uid}.json'), {'topic': topic, 'payload': cfg})


def write_ha_opcua(points, out, site_name, url):
    """Home Assistant package for the KVSoong/asyncua OPC UA integration (HACS): one hub for uagwd, one entity per
    point reading its Present_Value by the stable node id ns=1;s=<path>/Present_Value. Anonymous and read-only:
    the integration has no SecurityPolicy support, and uagwd accepts writes only over SignAndEncrypt.
    Points fed over MQTT, by radio or over KNX multicast (protocols mqtt, lora, lorawan, knx) and forecasts (empty
    until forecastd has a day of history) are left out: the
    integration fails the whole poll when one value is not Good, and a stale feed (its host, the internet, the radio
    node or the KNX network down) would blank every entity. They reach HA over MQTT."""
    hub = f'{site_name}-gateway'
    sensors, binaries = [], []
    for p in points:
        if p['protocol'] in ('mqtt', 'lora', 'lorawan', 'knx', 'forecast'):
            continue
        node = {'name': f'{p["display"]} (OPC UA)', 'unique_id': f'{site_name}-opcua-{p["equipment"]}-{p["point"]}',
                'hub': hub, 'nodeid': f'ns=1;s={p["path"]}/Present_Value'}
        if p['type'] == 'bool':
            binaries.append(node)
            continue
        unit, dclass, sclass = UNITS.get(p['units'], (None, None, 'measurement'))
        unit = p['units_text'] or unit
        if dclass:
            node['device_class'] = dclass
        node['state_class'] = sclass
        if unit:
            node['unit_of_measurement'] = unit
        sensors.append(node)

    def q(v):
        return json.dumps(v, ensure_ascii=False)  # a JSON string is a valid YAML double-quoted scalar

    lines = ['# generated by pointgen.py; do not edit',
             '# Home Assistant package: copy to <config>/packages/ and enable packages in configuration.yaml',
             'asyncua:', f'  - name: {q(hub)}', f'    url: {q(url)}', '    scan_interval: 10']
    for key, nodes in (('sensor', sensors), ('binary_sensor', binaries)):
        lines += [f'{key}:', '  - platform: asyncua', '    nodes:']
        for n in nodes:
            lines.append(f'      - name: {q(n["name"])}')
            lines += [f'        {k}: {q(v)}' for k, v in n.items() if k != 'name']
    with open(os.path.join(out, 'ha-opcua.yaml'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')


def write_map(doc, points, out, site_name, site):
    """Site position and point list for the host-side map (Bento joins them with the latest values from the history
    store and serves GeoJSON). The position comes from the site file's "location"; without it the site has no
    geometry (GeoJSON allows a null geometry)."""
    loc = (site or {}).get('location')
    if loc is not None:
        lat, lon = loc.get('latitude'), loc.get('longitude')
        if not (isinstance(lat, (int, float)) and isinstance(lon, (int, float)) and -90 <= lat <= 90
                and -180 <= lon <= 180):
            raise PointError('site file "location" needs numeric "latitude" (-90..90) and "longitude" (-180..180)')
        loc = {'latitude': lat, 'longitude': lon}
    pts = []
    for p in points:
        unit = (p['units_text'] or UNITS.get(p['units'], (None,))[0]) if p['type'] == 'real' else None
        pts.append({'path': p['path'], 'display': p['display'], 'equipment': p['equipment'],
                    'equipment_display': p['equipment_display'], 'type': p['type'], 'unit': unit,
                    'writable': p['writable']})
    write_json(os.path.join(out, 'map-points.json'),
               {'site': {'name': site_name, 'display': doc.get('$displayName', site_name), 'location': loc},
                'points': pts})
    return loc is not None


def bacnet_object_type(p):
    """Object type for the gateway's own BACnet server (ISO 16484-5 Annex H.2 guidance:
    inputs for read-only measured values, values for writable/commandable data)."""
    if p['type'] == 'bool':
        return 'binary-value' if p['writable'] else 'binary-input'
    return 'analog-value' if p['writable'] else 'analog-input'


def write_bacnet(points, out):
    counters, objs = {}, []
    for p in points:
        t = bacnet_object_type(p)
        counters[t] = counters.get(t, 0) + 1
        objs.append({'object': f'{t},{counters[t]}', 'object-name': p['path'], 'description': p['display'],
                     'units': p['units'] if p['type'] == 'real' else None, 'commandable': p['writable'],
                     'source': p['path']})
        if p['units_text']:
            objs[-1]['units-text'] = p['units_text']  # not a BACnet property; for clients without the units enum
    write_json(os.path.join(out, 'bacnet-objects.json'), {'objects': objs})
    with open(os.path.join(out, 'bacnet-objects.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py; do not edit\n'
                '# object type\tinstance\tobject name (= /dev/bms path)\tunits\tcommandable\tdescription\n')
        for o in objs:
            t, inst = o['object'].split(',')
            f.write(f'{t}\t{inst}\t{o["object-name"]}\t{o["units"] or "-"}\t{"yes" if o["commandable"] else "no"}\t'
                    f'{o["description"]}\n')


# Register map of the gateway's Modbus TCP server. Point n (0-based, point-file order):
#   input registers   2n, 2n+1   value, float32 big-endian (ABCD); Boolean points read 0.0 / 1.0
#                     1000+n     quality (enum bms_quality: 0 no value yet, 1 ok, 2 stale, 3 comm-failure,
#                                4 out-of-range, 5 invalid)
#                     2000+n     winning command priority, 0 if none
#   holding registers 2n, 2n+1   the same value; writable points take a command here (function 16, both
#                                registers), NaN releases it
#   discrete inputs   n          Boolean points: the value
#   coils             n          the same; writable Boolean points take a command here (function 5 or 15)
MODBUS_QUALITY_BASE, MODBUS_PRIORITY_BASE = 1000, 2000


def modbus_map(points):
    if 2 * len(points) > MODBUS_QUALITY_BASE:
        raise PointError(f'the Modbus server map holds at most {MODBUS_QUALITY_BASE // 2} points')
    rows = []
    for n, p in enumerate(points):
        b = p['type'] == 'bool'
        rows.append({'index': n, 'path': p['path'], 'type': p['type'], 'writable': p['writable'],
                     'ir': 2 * n, 'quality_ir': MODBUS_QUALITY_BASE + n, 'priority_ir': MODBUS_PRIORITY_BASE + n,
                     'hr': 2 * n, 'di': n if b else None, 'co': n if b else None, 'units': p['units']})
    return rows


def write_modbus(points, out):
    cols = ['index', 'path', 'type', 'writable', 'ir', 'quality_ir', 'priority_ir', 'di']
    with open(os.path.join(out, 'modbus-map.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py; do not edit\n'
                '# index\tpath\ttype\twritable\tvalue input/holding register\tquality input register\t'
                'priority input register\tdiscrete input/coil\n')
        for r in modbus_map(points):
            row = dict(r, writable='rw' if r['writable'] else 'ro')
            f.write('\t'.join(fmt(row[c]) for c in cols) + '\n')


ENERGY_ROLES = ('site-total', 'submeter', 'cooling', 'intensity')


def ask_roles(doc, points):
    """Roles the gateway's question service (askd) needs: alarms, energy, setpoints, controller commands."""
    known = {p['path']: p for p in points}
    roles = {p['path']: [] for p in points}
    for p in points:
        item = doc[p['equipment']][p['point']]
        a = ext(item, 'alarm')
        if a is not None:
            alarm_kinds(p, a, known)                        # validates the rule
            if 'when' in a:
                roles[p['path']].append(f'alarm-if={"true" if a["when"] else "false"}')
            elif 'above' in a:
                roles[p['path']].append(f'alarm-if=>{fmt(a["above"])}')
        en = ext(item, 'energy')
        if en is not None:
            if en.get('role') not in ENERGY_ROLES:
                raise PointError(f'{p["path"]}: energy role {en.get("role")!r} not one of {ENERGY_ROLES}')
            roles[p['path']].append(f'energy={en["role"]}')
        if p['point'].endswith('-setpoint'):
            measured = p['path'][:-len('-setpoint')]
            if measured in known:
                roles[p['path']].append(f'setpoint-for={measured}')
        loop = p.get('loop')
        # a reset's "setpoint" is the target it computes for the command, not a target for its measured point
        if loop and p['point'] == 'setpoint' and loop.get('mode', 'pi') == 'pi' and loop.get('measured') in known:
            roles[p['path']].append(f'setpoint-for={loop["measured"]}')
    for p in points:
        loop = p.get('loop')
        if loop and p['point'] == 'setpoint':
            for cmd in (loop.get('command'), loop.get('pump')):      # a plant enable also commands its pump
                if cmd in roles:
                    roles[cmd].append(f'commanded-by={p["equipment"]}')
    return roles


def write_ask(doc, points, out):
    """ask.conf: equipment and point descriptions, building-model links and roles for gateway/askd."""
    roles = ask_roles(doc, points)
    elements, _ = ifcgen.plan(doc, points)
    where = {}
    for k, v in elements.items():
        gid = ifcgen.guid('site') if k == '$site' else ifcgen.guid('element/' + k)
        ent = v['entity'] + (f'.{v["type"]}' if v.get('type') else '')
        for p in v['points']:
            where[p['path']] = (ent, gid, 'element' if k == p['path'] else 'property')
    eqs = []
    for p in points:
        if p['equipment'] not in eqs:
            eqs.append(p['equipment'])

    def clean(s):
        return ' '.join(str(s).split()) or '-'
    with open(os.path.join(out, 'ask.conf'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# generated by pointgen.py; do not edit\n'
                '# equipment\tname\tkind\tdisplay\tifc-element\tglobal-id\n'
                '# point\tpath\tdisplay\tifc-element\tglobal-id\tlink\troles\n')
        for name in eqs:
            e = elements.get(name)
            if e is None or e['entity'] == 'IfcSite':
                ent, gid = 'IfcSite', ifcgen.guid('site')
            else:
                ent, gid = e['entity'] + (f'.{e["type"]}' if e.get('type') else ''), ifcgen.guid('element/' + name)
            kind = (ext(doc[name], 'equipment') or {}).get('kind', '-')
            f.write(f'equipment\t{name}\t{kind}\t{clean(doc[name].get("$displayName", name))}\t{ent}\t{gid}\n')
        for p in points:
            ent, gid, link = where.get(p['path'], ('-', '-', '-'))
            f.write(f'point\t{p["path"]}\t{clean(p["display"])}\t{ent}\t{gid}\t{link}\t'
                    f'{",".join(roles[p["path"]]) or "-"}\n')


ALARM_PRIORITIES = (1, 2, 3)          # ANSI/ISA-18.2: 1 high, 2 medium, 3 low


def alarm_priority(doc, p):
    a = ext(doc[p['equipment']][p['point']], 'alarm') or {}
    prio = a.get('priority', 2)
    if prio not in ALARM_PRIORITIES or isinstance(prio, bool):
        raise PointError(f'{p["path"]}: alarm priority must be 1 (high), 2 (medium) or 3 (low)')
    return prio


NUM = (int, float)


def alarm_kinds(p, a, known):
    """The kinds of alarm a point's io.github.helenkwok.alarm asks for, checked:
      state  "when": true/false (Boolean point) or "above": N (Real point): the rule askd and usdd use as well
      limits "low" and/or "high" (Real point), with "deadband" (default 0) and "delay" (s, default 60)
      proof  "proof-of": the run command (Boolean) a Boolean status point must follow, with "delay" (s, default 30)
             and optional "states": the operator's words for the status off and on (default "not running", "running")
    each with "priority" (ISA-18.2: 1 high, 2 medium, 3 low; default 2) and optional "text" for the operator."""
    path, kinds = p['path'], []
    if 'when' in a or 'above' in a:
        if 'when' in a and not (p['type'] == 'bool' and isinstance(a['when'], bool)) or \
                'above' in a and not (p['type'] == 'real' and isinstance(a['above'], NUM) and not isinstance(a['above'], bool)):
            raise PointError(f'{path}: alarm "when" needs a Boolean point and true/false; "above" a Real point and a number')
        kinds.append('state')
    if 'low' in a or 'high' in a:
        if p['type'] != 'real' or any(k in a and (not isinstance(a[k], NUM) or isinstance(a[k], bool)) for k in ('low', 'high')):
            raise PointError(f'{path}: alarm limits "low"/"high" need a Real point and numbers')
        if 'low' in a and 'high' in a and a['low'] >= a['high']:
            raise PointError(f'{path}: alarm "low" must be below "high"')
        kinds.append('limits')
    if 'proof-of' in a:
        cmd = known.get(a['proof-of'])
        if p['type'] != 'bool' or not cmd or cmd['type'] != 'bool' or not cmd['writable']:
            raise PointError(f'{path}: alarm "proof-of" needs a Boolean status point and a writable Boolean command')
        st = a.get('states', ['not running', 'running'])
        if not (isinstance(st, list) and len(st) == 2 and all(isinstance(w, str) and w for w in st)):
            raise PointError(f'{path}: alarm "states" must be two words: the status off and on')
        kinds.append('proof')
    if not kinds:
        raise PointError(f'{path}: alarm needs "when", "above", "low"/"high" or "proof-of"')
    if len(kinds) > 1:
        raise PointError(f'{path}: one kind of alarm per point ({", ".join(kinds)})')
    for k in ('deadband', 'delay'):
        if k in a and (not isinstance(a[k], NUM) or isinstance(a[k], bool) or a[k] < 0):
            raise PointError(f'{path}: alarm "{k}" must be a number, 0 or more')
    if 'text' in a and not isinstance(a['text'], str):
        raise PointError(f'{path}: alarm "text" must be a string')
    return kinds


# points that are not read from a device of their own: no loss-of-communication alarm
NOT_FIELD = ('calculated', 'control', 'forecast')
OFFLINE_DELAY_S = 300   # after bmsd's own staleness (three poll periods), so a blip of one device does not alarm


def write_alarms(doc, points, out, site_name):
    """<site-name>-alarms.json for the operator workstation's alarm engine (host/ops/alarms.mjs): each point's state
    rule (the same rule usdgen gives usdd and askd), analog limits, proof of run, and a loss-of-communication alarm for
    every piece of equipment read from the field, raised once all its points have been stale (bmsd: no update for
    three poll periods), in comm-failure or never read for 5 minutes (equipment extension "offline-priority",
    default 2). Priorities follow ISA-18.2."""
    rules, prios, texts, limits, proof, offline = {}, {}, {}, {}, {}, {}
    known = {p['path']: p for p in points}
    for path, rs in ask_roles(doc, points).items():
        for r in rs:
            if r.startswith('alarm-if='):
                rules[path] = r[len('alarm-if='):]
                prios[path] = alarm_priority(doc, known[path])
    for p in points:
        a = ext(doc[p['equipment']][p['point']], 'alarm')
        if a is None:
            continue
        kind, prio = alarm_kinds(p, a, known)[0], alarm_priority(doc, p)
        if kind == 'state' and 'text' in a:
            texts[p['path']] = a['text']
        elif kind == 'limits':
            unit = p['units_text'] or UNITS.get(p['units'], ('',))[0] or ''
            limits[p['path']] = {**{k: a[k] for k in ('low', 'high') if k in a}, 'units': unit, 'deadband': a.get('deadband', 0),
                                 'delay': a.get('delay', 60), 'priority': prio, **({'text': a['text']} if 'text' in a else {})}
        elif kind == 'proof':
            proof[p['path']] = {'command': a['proof-of'], 'delay': a.get('delay', 30), 'priority': prio,
                                **({'states': a['states']} if 'states' in a else {}),
                                **({'text': a['text']} if 'text' in a else {})}
    for eq in dict.fromkeys(p['equipment'] for p in points):
        field = [p for p in points if p['equipment'] == eq and p['protocol'] not in NOT_FIELD]
        if not field:
            continue
        e = ext(doc[eq], 'equipment') or {}
        prio = e.get('offline-priority', 2)
        if prio not in ALARM_PRIORITIES or isinstance(prio, bool):
            raise PointError(f'{eq}: offline-priority must be 1, 2 or 3')
        offline[eq] = {'name': doc[eq].get('$displayName', eq), 'points': [p['path'] for p in field],
                       'delay': OFFLINE_DELAY_S, 'priority': prio}
    write_json(os.path.join(out, f'{site_name}-alarms.json'),
               {'site': site_name, 'alarmIf': rules, 'priority': prios, 'text': texts, 'limits': limits,
                'proof': proof, 'offline': offline})


def alarm_functions(doc, p):
    """The points table's alarm entry: what the operator workstation actually checks for the point."""
    a = ext(doc[p['equipment']][p['point']], 'alarm')
    if a is None:
        return []
    if 'low' in a or 'high' in a:
        side = ' and '.join(f'{k} {fmt(a[k])}' for k in ('low', 'high') if k in a)
        return [f'alarm ({side})']
    if 'proof-of' in a:
        return [f'proof of run (`{a["proof-of"]}`)']
    return ['alarm']


def write_md(doc, points, out, site_name):
    lines = [f'# Points: {doc.get("$displayName", "")}', '',
             f'Generated by `tools/pointgen/pointgen.py` from the point file. {len(points)} points.', '',
             'Functions: "alarm" is a state alarm, "alarm (low/high ...)" analog limits with a delay and deadband, '
             '"proof of run" a status that must follow its command; the operator workstation raises them '
             '(`host/ops/alarms.mjs`). Every piece of equipment read from the field also has a loss-of-communication '
             'alarm once all its points have been stale (no update for three poll periods), failed or never read for '
             '5 minutes.', '',
             '| Path on QNX | Point | Type | Units | Source | Access | Functions |',
             '| --- | --- | --- | --- | --- | --- | --- |']
    for p in points:
        unit = p['units_text'] or (UNITS.get(p['units'], (p['units'],))[0] if p['type'] == 'real' else '') or ''
        src = {'bacnet-ip': f'BACnet {p["locator"].replace(":", " ")}',
               'modbus-rtu': f'Modbus RTU unit {p["device"]} {p["locator"]}',
               'modbus-tcp': f'Modbus TCP unit {p["device"]} {p["locator"]}',
               'open-meteo': f'Open-Meteo {p["locator"]}',
               'mqtt': f'MQTT `{p["locator"]}`',
               'lora': f'LoRa node {p["device"]} field {p["locator"]}',
               'lorawan': f'LoRaWAN `{p["locator"]}` (The Things Stack)',
               'snmp': f'SNMP `{p["locator"]}`',
               'mbus': f'M-Bus address {p["device"]} record {p["locator"]}',
               'knx': f'KNX {p["locator"].replace(",", " (write ") + (")" if "," in p["locator"] else "")} DPT {p["encoding"]}',
               'calculated': f'calculated: {p["locator"]}',
               'control': f'control loop ({p["locator"]})',
           'forecast': f'forecast: {p["locator"]}'}[p['protocol']]
        funcs = ['monitor', 'trend'] + ([f'command{" (auto-release when overdue)" if p["override"] == "auto-release" else ""}']
                                        if p['writable'] else []) + alarm_functions(doc, p)
        lines.append(f'| `/dev/bms/{p["path"]}` | {p["display"]} | {p["type"]} | {unit} | {src} | '
                     f'{"read/write" if p["writable"] else "read"} | {", ".join(funcs)} |')
    lines += ['', '## Modbus TCP server map', '',
              'Addresses are 0-based. Values are float32, big-endian (ABCD), in input registers and, for commands, '
              'holding registers (function 16, both registers; NaN releases the command). Quality codes: 0 no value '
              'yet, 1 ok, 2 stale, 3 comm-failure, 4 out-of-range, 5 invalid.', '',
              '| Point | Value (IR/HR) | Quality (IR) | Command priority (IR) | Discrete input/coil | Write |',
              '| --- | --- | --- | --- | --- | --- |']
    for r in modbus_map(points):
        w = ('coil or holding register' if r['type'] == 'bool' else 'holding register') if r['writable'] else '-'
        lines.append(f'| `{r["path"]}` | {r["ir"]}-{r["ir"] + 1} | {r["quality_ir"]} | {r["priority_ir"]} | '
                     f'{fmt(r["di"])} | {w} |')
    with open(os.path.join(out, 'points.md'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('points')
    ap.add_argument('--site')
    ap.add_argument('--out', required=True)
    ap.add_argument('--site-name', default='demo-plant')
    ap.add_argument('--opcua-url', default='opc.tcp://qnx-gateway:4840',
                    help="the gateway's OPC UA endpoint, for ha-opcua.yaml")
    a = ap.parse_args(argv)
    try:
        doc, points = load_points(a.points)
    except PointError as e:
        print('point file errors:\n' + str(e), file=sys.stderr)
        return 1
    if not re.fullmatch(r'[a-z0-9-]{1,40}', a.site_name):
        print('--site-name: lower-case letters, digits and "-", at most 40', file=sys.stderr)
        return 1
    for p in points:
        if p['protocol'] == 'mqtt':
            p['locator'] = feed_topic(a.site_name, p)
            if len(p['locator']) > 95:                  # struct bms_info locator[96]
                print(f'{p["path"]}: feed topic {p["locator"]} longer than 95 characters', file=sys.stderr)
                return 1
    site = read_json(a.site) if a.site else None
    os.makedirs(a.out, exist_ok=True)
    write_points_conf(points, a.out)
    write_override_release(points, a.out)
    try:
        missing = write_connections(site, points, a.out)
    except PointError as e:
        print(f'site file error: {e}', file=sys.stderr)
        return 1
    write_mqtt(points, a.out, a.site_name)
    write_ha_opcua(points, a.out, a.site_name, a.opcua_url)
    write_bacnet(points, a.out)
    try:
        write_modbus(points, a.out)
    except PointError as e:
        print(f'point file error: {e}', file=sys.stderr)
        return 1
    try:
        write_ask(doc, points, a.out)
        write_alarms(doc, points, a.out, a.site_name)
    except PointError as e:
        print(f'point file error: {e}', file=sys.stderr)
        return 1
    write_md(doc, points, a.out, a.site_name)
    try:
        located = write_map(doc, points, a.out, a.site_name, site)
    except PointError as e:
        print(f'site file error: {e}', file=sys.stderr)
        return 1
    ifc_errors = ifcgen.write(doc, points, a.out, a.site_name, site, topics)
    if ifc_errors:
        print('point file errors (IFC):\n' + '\n'.join(ifc_errors), file=sys.stderr)
        return 1
    usd_errors = usdgen.write(doc, points, a.out, a.site_name, ask_roles(doc, points),
                              lambda p: p['units_text'] or (UNITS.get(p['units']) or (p['units'],))[0] or '')
    if usd_errors:
        print('point file errors (layout):\n' + '\n'.join(usd_errors), file=sys.stderr)
        return 1
    print(f'{len(points)} points -> {a.out}')
    if missing:
        print('warning: no site settings for connections: ' + ', '.join(missing), file=sys.stderr)
    if not located:
        print('warning: no "location" in the site file; map-points.json has no site position', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
