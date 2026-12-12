"""Tests for pointgen.py. Run: python -m unittest discover -s tools/pointgen"""
import json
import os
import tempfile
import unittest

import pointgen

HERE = os.path.dirname(os.path.abspath(__file__))
DEMO = os.path.join(HERE, '..', '..', 'points', 'demo-plant.csml.json')
SITE = os.path.join(HERE, '..', '..', 'points', 'site.example.json')


def read(*parts):
    with open(os.path.join(*parts), encoding='utf-8') as f:
        return f.read()


def doc_with(equipment):
    return {'$base': 'Collection', '$name': '.csml', **equipment}


def modbus_eq(points, protocol='modbus-rtu'):
    return {'$base': 'Collection',
            '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': protocol,
                                                              'device': 1, 'connection': 'c'}},
            **points}


def reg(table, address, **kw):
    pe = {'$base': 'Sequence', 'table': table, 'address': address, **kw}
    return {'$base': 'Real', '$extensions': {'io.github.helenkwok.point': pe}}


class LoadTests(unittest.TestCase):
    def load(self, doc):
        with tempfile.NamedTemporaryFile('w', suffix='.json', delete=False, encoding='utf-8') as f:
            json.dump(doc, f)
        try:
            return pointgen.load_points(f.name)
        finally:
            os.unlink(f.name)

    def test_demo_file_loads(self):
        _, points = pointgen.load_points(DEMO)
        self.assertEqual(len(points), 105)
        paths = {p['path'] for p in points}
        self.assertIn('ahu-1/supply-air-temp', paths)
        self.assertIn('pump-1/specific-energy', paths)

    def test_top_level_must_be_csml(self):
        with self.assertRaises(pointgen.PointError):
            self.load({'$base': 'Collection'})

    def test_float32_overlap_detected(self):
        doc = doc_with({'m': modbus_eq({'a': reg('input-register', 0, encoding='float32-abcd'),
                                        'b': reg('input-register', 1)})})
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc)

    def test_uint32_counter(self):
        doc = doc_with({'m': modbus_eq({'a': reg('input-register', 0, encoding='uint32-abcd', scale=0.01),
                                        'b': reg('input-register', 1)})})
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):     # two registers, like float32
            self.load(doc)
        w = reg('holding-register', 0, encoding='uint32-abcd')
        w['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'read-only'):
            self.load(doc_with({'m': modbus_eq({'a': w})}))

    def test_writable_input_register_rejected(self):
        p = reg('input-register', 0)
        p['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'read-only'):
            self.load(doc_with({'m': modbus_eq({'a': p})}))

    def test_override_release(self):
        hr = reg('holding-register', 0, override='auto-release')
        hr['$writable'] = True
        _, pts = self.load(doc_with({'m': modbus_eq({'a': hr, 'b': reg('holding-register', 2)})}))
        self.assertEqual([p['override'] for p in pts], ['auto-release', 'review'])
        with self.assertRaisesRegex(pointgen.PointError, 'only to writable'):
            self.load(doc_with({'m': modbus_eq({'a': reg('input-register', 0, override='auto-release')})}))
        bad = reg('holding-register', 0, override='never')
        bad['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'override must be'):
            self.load(doc_with({'m': modbus_eq({'a': bad})}))

    def test_alarm_kinds(self):
        real = {'path': 'm/t', 'type': 'real', 'writable': False}
        status = {'path': 'm/run', 'type': 'bool', 'writable': False}
        known = {'m/cmd': {'path': 'm/cmd', 'type': 'bool', 'writable': True},
                 'm/ro': {'path': 'm/ro', 'type': 'bool', 'writable': False}}
        k = pointgen.alarm_kinds
        self.assertEqual(k(real, {'above': 3}, known), ['state'])
        self.assertEqual(k(real, {'low': 1, 'high': 2, 'delay': 60, 'text': 'x'}, known), ['limits'])
        self.assertEqual(k(status, {'proof-of': 'm/cmd'}, known), ['proof'])
        for bad, msg in (({'low': 2, 'high': 1}, 'below'), ({'high': 'hot'}, 'numbers'), ({'high': True}, 'numbers'),
                         ({'above': 1, 'high': 2}, 'one kind'), ({'delay': 5}, 'needs'),
                         ({'high': 2, 'delay': -1}, 'delay'), ({'when': True}, 'Boolean point')):
            with self.assertRaisesRegex(pointgen.PointError, msg):
                k(real, bad, known)
        for target in ('m/ro', 'm/none'):
            with self.assertRaisesRegex(pointgen.PointError, 'writable Boolean command'):
                k(status, {'proof-of': target}, known)
        with self.assertRaisesRegex(pointgen.PointError, 'limits'):
            k(status, {'low': 1}, known)

    def test_bool_on_register_rejected(self):
        p = reg('holding-register', 0)
        p['$base'] = 'Boolean'
        with self.assertRaisesRegex(pointgen.PointError, 'Boolean'):
            self.load(doc_with({'m': modbus_eq({'a': p})}))

    def test_unknown_calculation_reference(self):
        calc = {'$base': 'Real', '$extensions': {'io.github.helenkwok.point': {
            '$base': 'Sequence', 'calculated': 'm/a / m/missing'}}}
        doc = doc_with({'m': modbus_eq({'a': reg('input-register', 0), 'c': calc})})
        with self.assertRaisesRegex(pointgen.PointError, 'unknown point m/missing'):
            self.load(doc)

    def test_mqtt_point_needs_interval_and_is_read_only(self):
        def feed(**pe):
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'mqtt'}},
                    'a': {'$base': 'Real', '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}}
        with self.assertRaisesRegex(pointgen.PointError, 'poll-ms'):
            self.load(doc_with({'f': feed()}))
        doc = doc_with({'f': feed(**{'poll-ms': 60000})})
        doc['f']['a']['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'cannot be writable'):
            self.load(doc)
        _, points = self.load(doc_with({'f': feed(**{'poll-ms': 60000})}))
        self.assertEqual((points[0]['protocol'], points[0]['poll_ms']), ('mqtt', 60000))

    def test_lora_point(self):
        def node(device=1, **pe):
            pe.setdefault('poll-ms', 30000)
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'lora',
                                                                      'connection': 'r', 'device': device}},
                    'a': {'$base': 'Real', '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}}
        _, points = self.load(doc_with({'n': node(field=2, encoding='uint16', scale=0.001)}))
        p = points[0]
        self.assertEqual((p['locator'], p['encoding'], p['scale'], p['device']), ('2', 'uint16', 0.001, 1))
        for bad, msg in (({'field': 3}, 'field 0..2'), ({'field': 0, 'encoding': 'float32-abcd'}, 'int16 or uint16')):
            with self.assertRaisesRegex(pointgen.PointError, msg):
                self.load(doc_with({'n': node(**bad)}))
        with self.assertRaisesRegex(pointgen.PointError, 'node id'):
            self.load(doc_with({'n': node(device=0, field=0)}))
        doc = doc_with({'n': node(field=0), 'm': node(field=0)})
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc)

    def test_lorawan_point(self):
        def sensor(dev='leak-1', base='Boolean', **pe):
            pe.setdefault('poll-ms', 3600000)
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'lorawan',
                                                                      'connection': 't', 'end-device': dev}},
                    'a': {'$base': base, '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}}
        _, points = self.load(doc_with({'s': sensor(field='leak')}))
        self.assertEqual((points[0]['locator'], points[0]['type']), ('leak-1/leak', 'bool'))
        with self.assertRaisesRegex(pointgen.PointError, 'end-device'):
            self.load(doc_with({'s': sensor(dev='Bad_Id', field='leak')}))
        with self.assertRaisesRegex(pointgen.PointError, 'decoded_payload'):
            self.load(doc_with({'s': sensor(field='has space')}))
        doc = doc_with({'s': sensor(field='leak')})
        doc['s']['a']['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'read-only'):
            self.load(doc)
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc_with({'s': sensor(field='leak'), 'r': sensor(field='leak')}))

    def test_snmp_point(self):
        def ups(**pts):
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'snmp',
                                                                      'connection': 'u'}},
                    **pts}

        def obj(base='Real', writable=False, **pe):
            p = {'$base': base, '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}
            if writable:
                p['$writable'] = True
            return p
        _, points = self.load(doc_with({'u': ups(c=obj(oid='1.3.6.1.2.1.33.1.2.4.0', scale=0.1),
                                                 b=obj('Boolean', oid='1.3.6.1.2.1.33.1.2.1.0', **{'true-values': [3, 4]}),
                                                 w=obj(writable=True, oid='1.3.6.1.2.1.33.1.9.7.0'))}))
        got = {p['point']: (p['locator'], p['encoding'], p['scale'], p['writable']) for p in points}
        self.assertEqual(got['c'], ('1.3.6.1.2.1.33.1.2.4.0', 'num', 0.1, False))
        self.assertEqual(got['b'], ('1.3.6.1.2.1.33.1.2.1.0', 'in:3,4', 1.0, False))
        self.assertTrue(got['w'][3])
        for bad in ('upsBatteryStatus', '1.3.6..1', '2.5.4.3', '1.3.6.1.01'):
            with self.assertRaisesRegex(pointgen.PointError, 'oid'):
                self.load(doc_with({'u': ups(c=obj(oid=bad))}))
        with self.assertRaisesRegex(pointgen.PointError, 'true-values'):
            self.load(doc_with({'u': ups(b=obj('Boolean', oid='1.3.6.1.2.1.33.1.2.1.0'))}))
        with self.assertRaisesRegex(pointgen.PointError, 'read-only'):
            self.load(doc_with({'u': ups(b=obj('Boolean', True, oid='1.3.6.1.2.1.33.1.2.1.0', **{'true-values': [1]}))}))
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc_with({'u': ups(a=obj(oid='1.3.6.1.2.1.1.3.0'), b=obj(oid='1.3.6.1.2.1.1.3.0'))}))

    def test_mbus_point(self):
        def meter(device=1, **pts):
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'mbus',
                                                                      'connection': 'm', 'device': device}},
                    **pts}

        def rec(base='Real', **pe):
            return {'$base': base, '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}
        _, points = self.load(doc_with({'m': meter(e=rec(record=0, scale=0.001), t=rec(record=4))}))
        got = {p['point']: (p['locator'], p['device'], p['scale']) for p in points}
        self.assertEqual(got, {'e': ('0', 1, 0.001), 't': ('4', 1, 1.0)})
        with self.assertRaisesRegex(pointgen.PointError, 'record'):
            self.load(doc_with({'m': meter(e=rec(record='energy'))}))
        with self.assertRaisesRegex(pointgen.PointError, '1..250'):
            self.load(doc_with({'m': meter(device=251, e=rec(record=0))}))
        with self.assertRaisesRegex(pointgen.PointError, 'read-only'):
            self.load(doc_with({'m': meter(e=rec('Boolean', record=0))}))
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc_with({'m': meter(a=rec(record=2), b=rec(record=2))}))

    def test_knx_point(self):
        def room(**pts):
            return {'$base': 'Collection',
                    '$extensions': {'io.github.helenkwok.equipment': {'$base': 'Sequence', 'protocol': 'knx',
                                                                      'connection': 'k'}},
                    **pts}

        def ga(base='Real', writable=False, **pe):
            p = {'$base': base, '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', **pe}}}
            if writable:
                p['$writable'] = True
            return p
        _, points = self.load(doc_with({'r': room(
            l=ga('Boolean', True, group='2/1/1', **{'write-group': '2/1/0'}, dpt='1.001'),
            t=ga(group='2/3/1', dpt='9.001'))}))
        got = {p['point']: (p['locator'], p['encoding']) for p in points}
        self.assertEqual(got, {'l': ('2/1/1,2/1/0', '1.001'), 't': ('2/3/1', '9.001')})
        for bad in ('2/1', '32/0/1', '1/8/1', '1/1/256', 'a/b/c'):
            with self.assertRaisesRegex(pointgen.PointError, 'group address'):
                self.load(doc_with({'r': room(t=ga(group=bad, dpt='9.001'))}))
        with self.assertRaisesRegex(pointgen.PointError, 'dpt'):
            self.load(doc_with({'r': room(t=ga(group='2/3/1', dpt='16.000'))}))
        with self.assertRaisesRegex(pointgen.PointError, 'Boolean'):
            self.load(doc_with({'r': room(t=ga(group='2/3/1', dpt='1.001'))}))
        with self.assertRaisesRegex(pointgen.PointError, 'write-group'):
            self.load(doc_with({'r': room(l=ga('Boolean', True, group='2/1/1', dpt='1.001'))}))
        with self.assertRaisesRegex(pointgen.PointError, 'already used'):
            self.load(doc_with({'r': room(a=ga(group='2/3/1', dpt='9.001'), b=ga(group='2/3/1', dpt='9.001'))}))

    def test_control_loop(self):
        def cp(base, role, writable=False):
            p = {'$base': base, '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', 'control': role}}}
            if writable:
                p['$writable'] = True
            return p

        def loop(**kw):
            e = {'$base': 'Sequence', 'protocol': 'control', 'connection': 'l', 'measured': 'm/pv',
                 'command': 'm/cmd', 'priority': 16, 'kp': 0.1, 'ki': 0.1, 'period-ms': 500, **kw}
            return {'$base': 'Collection', '$extensions': {'io.github.helenkwok.equipment': e},
                    'enable': cp('Boolean', 'enable', True), 'setpoint': cp('Real', 'setpoint', True),
                    'output': cp('Real', 'output'), 'latency': cp('Real', 'latency')}
        cmd = reg('holding-register', 0)
        cmd['$writable'] = True
        m = modbus_eq({'pv': reg('input-register', 0), 'cmd': cmd})
        _, points = self.load(doc_with({'m': m, 'l': loop()}))
        lp = [p for p in points if p['protocol'] == 'control']
        self.assertEqual(sorted(p['locator'] for p in lp), ['enable', 'latency', 'output', 'setpoint'])
        self.assertTrue(all(p['poll_ms'] == 500 for p in lp))
        with self.assertRaisesRegex(pointgen.PointError, 'writable Real'):
            self.load(doc_with({'m': m, 'l': loop(command='m/pv')}))
        with self.assertRaisesRegex(pointgen.PointError, 'not 6'):
            self.load(doc_with({'m': m, 'l': loop(priority=6)}))
        bad = loop()
        bad['output']['$writable'] = True
        with self.assertRaisesRegex(pointgen.PointError, 'read-only Real'):
            self.load(doc_with({'m': m, 'l': bad}))
        missing = loop()
        del missing['latency']
        with self.assertRaisesRegex(pointgen.PointError, 'exactly one latency'):
            self.load(doc_with({'m': m, 'l': missing}))
        # Guideline 36 plant enable: commands an on/off point from requests under an outdoor-air lockout
        run = {'$base': 'Boolean', '$writable': True,
               '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', 'table': 'coil', 'address': 0}}}
        mb = modbus_eq({'pv': reg('input-register', 0), 'cmd': cmd, 'run': run, 'req': reg('input-register', 1)})
        g36 = {'mode': 'plant-enable', 'command': 'm/run', 'requests': ['m/req'], 'lockout': 23.9,
               'lockout-db': 0.56, 'ignore': 0, 'min-on-s': 900, 'min-off-s': 900, 'no-request-s': 180}
        self.load(doc_with({'m': mb, 'l': loop(**g36)}))
        with self.assertRaisesRegex(pointgen.PointError, 'writable Boolean'):
            self.load(doc_with({'m': mb, 'l': loop(**{**g36, 'command': 'm/cmd'})}))
        with self.assertRaisesRegex(pointgen.PointError, 'needs a number lockout'):
            self.load(doc_with({'m': mb, 'l': loop(**{k: v for k, v in g36.items() if k != 'lockout'})}))
        with self.assertRaisesRegex(pointgen.PointError, 'min-on-s >= 0'):
            self.load(doc_with({'m': mb, 'l': loop(**{**g36, 'min-on-s': -1})}))
        with self.assertRaisesRegex(pointgen.PointError, 'needs requests'):
            self.load(doc_with({'m': mb, 'l': loop(**{**g36, 'requests': []})}))
        # with the plant's pump: a writable Boolean run command and Boolean proof points
        st = {'$base': 'Boolean',
              '$extensions': {'io.github.helenkwok.point': {'$base': 'Sequence', 'table': 'discrete-input', 'address': 0}}}
        mbp = modbus_eq({'pv': reg('input-register', 0), 'cmd': cmd, 'run': run, 'req': reg('input-register', 1),
                         'prun': {**run, '$extensions': {'io.github.helenkwok.point': {
                             '$base': 'Sequence', 'table': 'coil', 'address': 1}}}, 'st': st})
        pumped = {**g36, 'pump': 'm/prun', 'proof': ['m/st'], 'overrun-s': 180}
        self.load(doc_with({'m': mbp, 'l': loop(**pumped)}))
        with self.assertRaisesRegex(pointgen.PointError, 'pump must name a writable Boolean'):
            self.load(doc_with({'m': mbp, 'l': loop(**{**pumped, 'pump': 'm/st'})}))
        with self.assertRaisesRegex(pointgen.PointError, 'needs proof'):
            self.load(doc_with({'m': mbp, 'l': loop(**{k: v for k, v in pumped.items() if k != 'proof'})}))
        with self.assertRaisesRegex(pointgen.PointError, "proof point 'm/pv' must name a Boolean"):
            self.load(doc_with({'m': mbp, 'l': loop(**{**pumped, 'proof': ['m/pv']})}))
        with self.assertRaisesRegex(pointgen.PointError, 'overrun-s must be'):
            self.load(doc_with({'m': mbp, 'l': loop(**{**pumped, 'overrun-s': -5})}))
        with self.assertRaisesRegex(pointgen.PointError, 'device is for trim-respond'):
            self.load(doc_with({'m': mb, 'l': loop(**{**g36, 'device': 'm/run'})}))

    def test_bad_names_rejected(self):
        with self.assertRaisesRegex(pointgen.PointError, 'lower-case'):
            self.load(doc_with({'m': modbus_eq({'Supply_Temp': reg('input-register', 0)})}))


class OutputTests(unittest.TestCase):
    def test_outputs(self):
        with tempfile.TemporaryDirectory() as out:
            self.assertEqual(pointgen.main([DEMO, '--site', SITE, '--out', out]), 0)
            conf = read(out, 'points.conf').splitlines()
            rows = [r.split('\t') for r in conf if not r.startswith('#')]
            self.assertEqual(len(rows), 105)
            self.assertTrue(all(len(r) == 13 for r in rows))
            speed = next(r for r in rows if r[0] == 'pump-1/speed-command')
            self.assertEqual(speed[5:9], ['hr:0', 'uint16', '0.1', 'rw'])
            ask = [r.split('\t') for r in read(out, 'ask.conf').splitlines() if not r.startswith('#')]
            self.assertEqual(sum(r[0] == 'point' for r in ask), 105)
            self.assertTrue(all(len(r) == (7 if r[0] == 'point' else 6) for r in ask))
            roles = {r[1]: r[6] for r in ask if r[0] == 'point'}
            self.assertEqual(roles['pump-1/speed-command'], 'commanded-by=flow-loop-1')
            self.assertEqual(roles['hw-pump-1/run-command'], 'commanded-by=hw-plant-1')
            self.assertEqual(roles['flow-loop-1/setpoint'], 'setpoint-for=flow-meter-1/flow')
            self.assertEqual(roles['ahu-1/supply-air-temp-setpoint'], 'setpoint-for=ahu-1/supply-air-temp')
            self.assertEqual(roles['ups-1/alarms'], 'alarm-if=>0')
            self.assertEqual(sum(v.startswith('alarm-if') for v in roles.values()), 8)
            al = json.loads(read(out, 'demo-plant-alarms.json'))
            self.assertEqual(al['site'], 'demo-plant')
            self.assertEqual(len(al['alarmIf']), 8)
            self.assertEqual(al['alarmIf']['ups-1/alarms'], '>0')
            self.assertEqual(al['priority']['basement-leak-1/leak'], 1)
            self.assertEqual(al['priority']['ups-1/alarms'], 3)
            self.assertEqual(set(al['priority']), set(al['alarmIf']))
            # analog limits, proof of run and loss of communication, for the operator workstation (host/ops/alarms.mjs)
            self.assertEqual(al['limits']['office-1/room-temp'],
                             {'low': 18, 'high': 26, 'units': '°C', 'deadband': 0.5, 'delay': 900, 'priority': 3,
                              'text': "Outside the comfort range: check the office's heating and cooling"})
            self.assertNotIn('low', al['limits']['hp-1/leaving-water-temp'])
            self.assertEqual(al['proof']['pump-1/running']['command'], 'pump-1/run-command')
            self.assertEqual(al['proof']['pump-1/running']['delay'], 30)
            # the heat pump's hot-water pump: its status and its flow switch both prove it runs as commanded
            self.assertEqual({k: v['command'] for k, v in al['proof'].items() if k.startswith('hw-pump-1/')},
                             {'hw-pump-1/running': 'hw-pump-1/run-command',
                              'hw-pump-1/flow-switch': 'hw-pump-1/run-command'})
            self.assertEqual(al['offline']['hw-pump-1']['delay'], 300)
            self.assertEqual(al['proof']['hw-pump-1/flow-switch']['states'], ['no flow', 'flow'])
            self.assertNotIn('states', al['proof']['hw-pump-1/running'])
            off = al['offline']
            self.assertNotIn('forecast', off)                   # not read from a device of its own
            self.assertNotIn('flow-loop-1', off)                # a control loop on the gateway
            self.assertNotIn('pump-1/specific-energy', off['pump-1']['points'])     # calculated
            self.assertEqual(off['pump-1']['delay'], 300)       # 5 min after bmsd marks them stale
            self.assertEqual(off['basement-leak-1']['delay'], 300)
            self.assertEqual(off['weather']['priority'], 3)
            self.assertEqual(off['hp-1']['priority'], 2)
            md = read(out, 'points.md')
            self.assertNotIn('alarm (limits)', md)
            self.assertIn('| monitor, trend, alarm (low 18 and high 26) |', md)
            self.assertIn('proof of run (`pump-1/run-command`)', md)
            self.assertEqual(roles['main-meter/active-power'], 'energy=site-total')
            tank = next(r for r in ask if r[0] == 'point' and r[1] == 'tank-1/level')
            self.assertEqual(tank[3:6], ['IfcSensor.LEVELSENSOR', '36NZNX4_HV4QDscFC_YCfv', 'element'])
            topics = json.loads(read(out, 'mqtt-topics.json'))
            self.assertEqual(topics['pump-1/speed-command']['command'], 'bms/demo-plant/pump-1/speed-command/set')
            ha = json.loads(read(out, 'ha-discovery', 'number--demo-plant-pump-1-speed-command.json'))
            self.assertEqual(ha['topic'], 'homeassistant/number/demo-plant-pump-1-speed-command/config')
            self.assertEqual(ha['payload']['value_template'], '{{ value_json.value }}')
            self.assertNotIn('object_id', ha['payload'])
            self.assertEqual(ha['payload']['availability_mode'], 'all')
            mq = [r.split('\t') for r in read(out, 'mqtt.conf').splitlines()
                  if not r.startswith('#')]
            self.assertEqual(len(mq), 105)
            self.assertIn(['pump-1/speed', 'bms/demo-plant/pump-1/speed', '-'], mq)
            hd = [r for r in read(out, 'ha-discovery.conf').splitlines()
                  if not r.startswith('#')]
            self.assertEqual(len(hd), 105)
            topic, payload = hd[0].split('\t', 1)
            self.assertTrue(topic.startswith('homeassistant/'))
            json.loads(payload)
            bac = json.loads(read(out, 'bacnet-objects.json'))['objects']
            names = [o['object-name'] for o in bac]
            self.assertEqual(len(names), len(set(names)))
            sp = next(o for o in bac if o['object-name'] == 'ahu-1/supply-air-temp-setpoint')
            self.assertTrue(sp['object'].startswith('analog-value,'))
            conns = read(out, 'connections.conf')
            self.assertIn('field-rtu\t', conns)
            mb = [r.split('\t') for r in read(out, 'modbus-map.conf')
                  .splitlines() if not r.startswith('#')]
            self.assertEqual(len(mb), 105)
            self.assertTrue(all(len(r) == 8 for r in mb))
            run = next(r for r in mb if r[1] == 'pump-1/run-command')
            n = int(run[0])
            self.assertEqual(run[3:], ['rw', str(2 * n), str(1000 + n), str(2000 + n), str(n)])
            self.assertEqual(next(r for r in mb if r[1] == 'pump-1/speed')[7], '-')
            with open(os.path.join(out, 'points.md'), encoding='utf-8') as f:
                self.assertIn('## Modbus TCP server map', f.read())
            ua = read(out, 'ha-opcua.yaml')
            self.assertIn('url: "opc.tcp://qnx-gateway:4840"', ua)
            self.assertEqual(ua.count('nodeid: '), 82)   # points fed over MQTT, LoRa, LoRaWAN or KNX left out
            self.assertIn('nodeid: "ns=1;s=ahu-1/supply-air-temp/Present_Value"', ua)
            self.assertNotIn('grid/sa1-price', ua)
            self.assertIn('binary_sensor:\n  - platform: asyncua\n', ua)
            self.assertNotIn('\t', ua)
            mp = json.loads(read(out, 'map-points.json'))
            self.assertEqual(mp['site']['location'], {'latitude': -34.93, 'longitude': 138.6})
            self.assertEqual(len(mp["points"]), 105)
            sat = next(p for p in mp['points'] if p['path'] == 'ahu-1/supply-air-temp')
            self.assertEqual((sat['unit'], sat['type'], sat['equipment']), ('°C', 'real', 'ahu-1'))
            self.assertIsNone(next(p for p in mp['points'] if p['type'] == 'bool')['unit'])
            # points fed over MQTT: the feed topic is the locator, outside bms/ and homeassistant/
            price = next(r for r in rows if r[0] == 'grid/sa1-price')
            self.assertEqual(price[2:6], ['mqtt', '-', '0', 'ext/demo-plant/grid/sa1-price'])
            self.assertEqual(topics['grid/sa1-price']['feed'], 'ext/demo-plant/grid/sa1-price')
            self.assertNotIn('feed', topics['pump-1/speed'])
            # appended equipment keeps the existing Modbus registers
            self.assertEqual(next(r for r in mb if r[1] == 'grid/sa1-price')[0], '23')

    def test_bad_location_rejected(self):
        with tempfile.TemporaryDirectory() as out:
            site = os.path.join(out, 'site.json')
            pointgen.write_json(site, {'connections': {}, 'location': {'latitude': 'x', 'longitude': 1}})
            self.assertEqual(pointgen.main([DEMO, '--site', site, '--out', out]), 1)


if __name__ == '__main__':
    unittest.main()
