#!/usr/bin/env python3
"""Field-device simulator for the QNX building gateway demo (runs on a Linux board, e.g. a Raspberry Pi 3B).

Serves the devices in the point file with a simple physical model:
  - AHU-1 as a BACnet/IP device (BACpypes3): temperatures, setpoint, cooling valve, supply fan;
  - pump-1 (variable-speed drive, unit 1) and flow-meter-1 (unit 2) on Modbus RTU over a UART;
  - main-meter (unit 1), chiller-1 (unit 2), hp-1 (unit 3) and hw-pump-1, its hot-water pump with a flow switch
    (unit 4, an I/O module), on Modbus TCP; the heat pump trips on its own flow switch if it runs without flow;
  - tank-1, a remote battery node, over raw LoRa with an iFrogLab LoRa USB dongle (gateway/lorad receives it);
  - ups-1, the controls cabinet's UPS, as an SNMPv3 agent with the UPS-MIB (RFC 1628) over UDP (pysnmp; gateway/snmpcd);
  - chw-meter-1, a chilled-water energy meter on AHU-1's coil, as an M-Bus slave behind a TCP converter (gateway/mbusd);
  - office-1, the plant-room office's KNX devices (light, blind, room temperature, presence) on KNXnet/IP routing
    (xknx; gateway/knxcd).
Registers, BACnet objects and radio fields are taken from the point file, so the simulator and the gateway cannot
disagree.

usage: fieldsim.py --points points/demo-plant.csml.json --serial /dev/ttyAMA0 --bacnet-address 192.0.2.27/24
                   [--baud 115200] [--tcp-port 1502] [--no-bacnet] [--no-rtu] [--no-tcp]
                   [--lora /dev/ttyACM0 --lora-key-file lora-1.key [--lora-mhz 920.0 ...]]
                   [--snmp-key-file ups-1-snmp.key [--snmp-port 1161] [--ups-outage-every 1800 --ups-outage-for 180]]
                   [--mbus-port 10001] [--knx-ip <board-ip>] [--weather <lat>,<lon>]
"""
import argparse
import asyncio
import hashlib
import hmac
import logging
import math
import os
import random
import struct
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'tools', 'pointgen'))
import pointgen  # noqa: E402
sys.path.insert(0, HERE)
import heatpump  # noqa: E402

log = logging.getLogger('fieldsim')
FC = {'co': 1, 'di': 2, 'hr': 3, 'ir': 4}


def camel(units):
    """BACnet engineering-unit name 'degrees-celsius' -> BACpypes3 'degreesCelsius'."""
    head, *rest = units.split('-')
    return head + ''.join(w.capitalize() for w in rest)


class Weather:
    """Real outdoor conditions from Open-Meteo (CC BY 4.0, free API for non-commercial use), every 15 minutes,
    so the plant's loads follow the real weather and the gateway's forecast has something real to learn."""

    URL = ('https://api.open-meteo.com/v1/forecast?latitude={lat}&longitude={lon}&timezone=auto'
           '&current=temperature_2m,relative_humidity_2m,shortwave_radiation')

    def __init__(self, lat, lon):
        self.url = self.URL.format(lat=lat, lon=lon)
        self.outdoor_t, self.solar, self.utc_offset_s, self.ok = 20.0, 0.0, 0, False
        self.humidity = 70.0

    def fetch(self):
        import json
        import urllib.request
        req = urllib.request.Request(self.url, headers={'User-Agent': 'qnx-building-gateway-fieldsim/1.0'})
        with urllib.request.urlopen(req, timeout=20) as r:
            d = json.load(r)
        self.outdoor_t = float(d['current']['temperature_2m'])
        self.solar = float(d['current']['shortwave_radiation'] or 0.0)
        self.humidity = float(d['current'].get('relative_humidity_2m') or 70.0)
        self.utc_offset_s = int(d.get('utc_offset_seconds', 0))
        self.ok = True

    def local_hour(self):
        return ((time.time() + self.utc_offset_s) % 86400) / 3600.0

    async def run(self):
        while True:
            try:
                await asyncio.to_thread(self.fetch)
                log.info('weather %.1f C, solar %.0f W/m2', self.outdoor_t, self.solar)
                wait = 900
            except Exception as e:      # keep the last values; the plant keeps running
                log.warning('weather: %s', e)
                wait = 120
            await asyncio.sleep(wait)


class Plant:
    """Pump station + AHU model, stepped once per tick."""

    RATED_HZ, RATED_FLOW, RATED_KW = 50.0, 300.0, 22.0   # pump at full speed: 300 m3/h, 22 kW
    STATIC_KPA, MAX_KPA = 150.0, 450.0

    def __init__(self, hp_model='curves'):
        self.run_cmd, self.speed_cmd = True, 70.0         # start running so values move from the first second
        self.hz = 0.0
        self.flow = self.kw = self.amps = self.kpa = 0.0
        self.volume = 12500.0
        self.fault = False
        self.fan_cmd, self.fan_on, self.fan_since = True, False, time.monotonic()
        self.setpoint = 14.0
        self.return_t, self.supply_t, self.valve = 24.0, 20.0, 0.0
        self.integral = 0.0
        self.meter_kw, self.energy, self.volts = 0.0, 182400.0, 230.0
        self.tank_level, self.tank_temp, self.battery = 60.0, 17.0, 3.95   # remote tank, filled by the pump
        self.t0 = time.monotonic()
        # controls UPS: mains, battery charge, load; outages on a schedule (set in main) so the points move
        self.ups_low_batt_min = 5                       # upsConfigLowBattTime, written over SNMP
        self.ups_charge, self.ups_load, self.ups_in_v, self.ups_batt_t = 100.0, 37.0, 230.0, 24.0
        self.ups_on_battery, self.outage_every, self.outage_for = False, 0.0, 0.0
        # chilled-water meter on the AHU coil: 7 C supply, flow and temperature rise follow the cooling valve
        self.chw_supply, self.chw_return, self.chw_lph, self.chw_w = 7.0, 7.0, 0.0, 0.0
        self.chw_kwh, self.chw_litres = 48210.0, 9.3e6
        # air-cooled chiller serving that coil: runs while the AHU asks for cooling; COP 3 plus its fans
        self.chiller_on, self.chiller_kw = False, 0.0
        # plant-room office (KNX): light and blind from the gateway, presence follows a pattern, room temperature
        self.office_light, self.office_blind, self.office_blind_target = False, 0.0, 0.0
        self.office_presence, self.office_temp = False, 22.0
        self.weather = None                             # Weather: loads follow the real weather on a real clock
        # air-to-water heat pump on the heating hot-water loop (AHU-1 reheat, office heating, hot-water preheat)
        # (sim/heatpump.py: performance map, cycling, defrost, envelope, trips; Modbus TCP, unit 3)
        self.hp = heatpump.HeatPump(hp_model)
        self.hp_trip_every, self.hp_trip_next = 0.0, 0.0  # optional demo schedule of trips (seconds)
        # the loads on the hot-water loop, seen through AHU-1's reheat coil valve and its Guideline 36 requests
        self.reheat_valve, self.hw_requests, self.hw_short_s = 0.0, 0, 0.0
        self.hw_plant_requests = 0          # Guideline 36 plant requests: 1 while the valve is over 95 %, until under 10 %
        # the heat pump's dedicated hot-water pump (hw-pump-1): it starts commanded on, so a gateway that does not
        # run it yet still gets flow; the paddle flow switch closes a few seconds after the pump starts
        self.hwp_cmd, self.hwp_on, self.hwp_fault, self.hwp_flow, self.hwp_run_s = True, False, False, False, 0.0
        self.hp_noflow_s = 0.0              # how long the heat pump's compressor has run without flow

    TANK_M3 = 500.0
    HWP_FLOW_S = 3.0       # seconds from the hot-water pump starting until its flow switch closes
    HP_FLOW_TRIP_S = 10.0  # the heat pump's own flow switch trips it after this long running without flow (longer than
                           # the gateway takes to see lost proof and stop it: 1 s poll + 5 s plant loop)
    HW_KW_PER_K = 1.2      # what the loop's emitters can deliver per kelvin of supply water above 20 C

    def hp_load(self, oat, occupied):
        """Heat the hot-water loop has to deliver (kW): space heating below a 16 C balance point, AHU-1 reheat while
        its fan runs (cooling with reheat for humidity), hot-water preheat, and pipe losses that grow with the
        water temperature, which is why a hotter loop than needed costs energy twice."""
        space = max(0.0, 1.6 * (16.0 - oat)) * (1.0 if occupied else 0.6)
        reheat = 6.0 if self.fan_on else 0.0
        return space + reheat + 3.0 + 0.04 * max(0.0, self.hp.loop_t - 20.0)

    def step_hp(self, dt, occupied):
        w = self.weather
        oat = w.outdoor_t if w and w.ok else 15.0
        rh = getattr(w, 'humidity', 75.0) if w and w.ok else 75.0
        # the loads' emitters deliver in proportion to how far the supply water is above the 20 C rooms (sized for
        # the design day: 50 C water at 0 C outside); their valves open until they cannot deliver more
        want = self.hp_load(oat, occupied)
        can = self.HW_KW_PER_K * max(0.0, self.hp.lwt - 20.0)
        load = min(want, can)
        self.reheat_valve = 100.0 * min(1.0, want / max(0.1, can))
        # Guideline 36 heating hot-water reset requests: 3 while the coil is more than 15 % short for 5 minutes,
        # 2 while more than 5 % short for 5 minutes, 1 while the valve is over 95 % (until it is under 85 %)
        short = 1.0 - load / want if want > 0 else 0.0
        self.hw_short_s = self.hw_short_s + dt if short > 0.05 else 0.0
        if self.hw_short_s >= 300 and short > 0.15:
            self.hw_requests = 3
        elif self.hw_short_s >= 300:
            self.hw_requests = 2
        elif self.reheat_valve > 95.0 or (self.hw_requests >= 1 and self.reheat_valve > 85.0):
            self.hw_requests = 1
        else:
            self.hw_requests = 0
        # Guideline 36 heating hot-water plant requests (5.6.8.4): 1 while the valve is over 95 %, until under 10 %
        if self.reheat_valve > 95.0:
            self.hw_plant_requests = 1
        elif self.reheat_valve < 10.0:
            self.hw_plant_requests = 0
        # hot-water pump and its flow switch; the heat pump's own flow switch trips it if it runs without flow
        self.hwp_on = self.hwp_cmd and not self.hwp_fault
        self.hwp_run_s = self.hwp_run_s + dt if self.hwp_on else 0.0
        self.hwp_flow = self.hwp_run_s >= self.HWP_FLOW_S
        running = self.hp.mode in (heatpump.HEATING, heatpump.DEFROST)
        self.hp_noflow_s = self.hp_noflow_s + dt if running and not self.hwp_flow else 0.0
        if self.hp_noflow_s >= self.HP_FLOW_TRIP_S:
            self.hp.inject = heatpump.ALARM_FLOW
            self.hp_noflow_s = 0.0
        if self.hp_trip_every:
            self.hp_trip_next -= dt
            if self.hp_trip_next <= 0.0:
                self.hp_trip_next = self.hp_trip_every
                self.hp.inject = heatpump.ALARM_FLOW
        self.hp.step(dt, oat, rh, load)

    def step(self, dt):
        # pump: drive ramps 5 Hz/s toward the command; affinity laws for flow and power
        target = self.speed_cmd / 100.0 * self.RATED_HZ if (self.run_cmd and not self.fault) else 0.0
        self.hz += max(-5 * dt, min(5 * dt, target - self.hz))
        r = self.hz / self.RATED_HZ
        self.flow = max(0.0, self.RATED_FLOW * r * (1 + random.gauss(0, 0.005)))
        self.kpa = self.STATIC_KPA * (r > 0.05) + (self.MAX_KPA - self.STATIC_KPA) * r * r + random.gauss(0, 1)
        self.kw = max(0.0, self.RATED_KW * r ** 3 * (1 + random.gauss(0, 0.01)))
        self.amps = self.kw * 1000 / (math.sqrt(3) * 400 * 0.85)
        self.volume += self.flow * dt / 3600.0
        # AHU: fan follows its command after 3 s; PI loop on the cooling valve
        now = time.monotonic()
        if self.fan_cmd != self.fan_on and now - self.fan_since > 3:
            self.fan_on = self.fan_cmd
        if self.fan_cmd == self.fan_on:
            self.fan_since = now
        day = (now - self.t0) / 600.0 * 2 * math.pi                    # 10-minute "day" so trends move in a demo
        w = self.weather
        if w and w.ok:
            # real weather on the real clock: return air warms with the outdoor temperature, the sun on the
            # building and people in it (08-18 local time), plus a small fast wiggle so a short demo still moves
            hour = w.local_hour()
            occupied = 1.0 if 8.0 <= hour < 18.0 else 0.0
            self.return_t = (21.0 + 0.3 * (w.outdoor_t - 20.0) + 0.003 * w.solar + 1.2 * occupied
                             + 0.3 * math.sin(day) + random.gauss(0, 0.05))
            self.return_t = max(17.0, min(32.0, self.return_t))
        else:
            self.return_t = 24.0 + 1.5 * math.sin(day) + random.gauss(0, 0.05)
        if self.fan_on:
            err = self.supply_t - self.setpoint
            self.integral = max(-200, min(200, self.integral + err * dt))
            self.valve = max(0.0, min(100.0, 8.0 * err + 0.5 * self.integral))
            target_t = self.return_t - 12.0 * self.valve / 100.0
        else:
            self.valve, self.integral = 0.0, 0.0
            target_t = self.return_t
        self.supply_t += (target_t - self.supply_t) * min(1.0, dt / 20.0)
        # main meter: base load + pump + fan + chiller + heat pump
        hour = w.local_hour() if w and w.ok else 12.0
        self.step_hp(dt, 8.0 <= hour < 18.0)
        self.meter_kw = (12.0 + self.kw + (5.5 if self.fan_on else 0.0) + self.chiller_kw + self.hp.kw
                         + random.gauss(0, 0.2))
        self.energy += self.meter_kw * dt / 3600.0
        self.volts = 230.0 + random.gauss(0, 0.8)
        # tank: the pump fills it, the town draws 120 +- 50 m3/h over the "day"; the node's battery charges by day
        if w and w.ok:
            # town water use: morning and evening peaks on the real clock, more on hot days
            h = w.local_hour()
            peaks = math.exp(-((h - 7.5) / 1.5) ** 2) + 0.8 * math.exp(-((h - 18.5) / 2.0) ** 2)
            demand = 90.0 + 90.0 * peaks + 2.0 * max(0.0, w.outdoor_t - 22.0)
        else:
            demand = 120.0 + 50.0 * math.sin(day)
        self.tank_level = max(0.0, min(100.0, self.tank_level + (self.flow - demand) * dt / 3600.0 / self.TANK_M3 * 100))
        self.tank_temp = 17.0 + 1.0 * math.sin(day - 1.0) + random.gauss(0, 0.02)
        self.battery = max(3.3, min(4.15, self.battery + (0.0004 if math.sin(day) > 0 else -0.0002) * dt))
        # UPS: 1000 VA unit carrying ~37 % (gateway, switch, field I/O); 28 min on battery at that load, 4 h recharge
        el = now - self.t0
        self.ups_on_battery = bool(self.outage_every) and el % self.outage_every >= self.outage_every - self.outage_for
        self.ups_load = 37.0 + 2.0 * (self.valve > 50) + random.gauss(0, 0.3)
        self.ups_in_v = 0.0 if self.ups_on_battery else 230.0 + random.gauss(0, 0.8)
        if self.ups_on_battery:
            self.ups_charge = max(0.0, self.ups_charge - 100.0 * dt / (60.0 * self.ups_full_runtime()))
        else:
            self.ups_charge = min(100.0, self.ups_charge + 100.0 * dt / (4 * 3600.0))
        self.step_chw(dt)
        step = 10.0 * dt                                   # blind motor: 10 % per second
        self.office_blind += max(-step, min(step, self.office_blind_target - self.office_blind))
        self.office_presence = math.sin(day * 3.0) > 0.3   # someone in the office now and then
        self.office_temp = (21.5 + 1.2 * math.sin(day - 0.5) + (0.4 if self.office_light else 0.0)
                            + (0.3 if self.office_presence else 0.0) + random.gauss(0, 0.02))
        self.ups_batt_t = 24.0 + 1.0 * math.sin(day) + (1.5 if self.ups_on_battery else 0.0) + random.gauss(0, 0.05)

    def step_chw(self, dt):
        on = self.fan_on
        self.chw_supply = 7.0 + random.gauss(0, 0.03)
        self.chw_lph = (400.0 + 3200.0 * self.valve / 100.0) * (1 + random.gauss(0, 0.01)) if on else 0.0
        rise = (0.8 + 5.0 * self.valve / 100.0) if on else 0.0
        self.chw_return = self.chw_supply + rise + random.gauss(0, 0.03)
        self.chw_w = self.chw_lph * 4186.0 * (self.chw_return - self.chw_supply) / 3600.0 if on else 0.0
        self.chw_kwh += self.chw_w * dt / 3.6e6
        self.chw_litres += self.chw_lph * dt / 3600.0
        self.chiller_on = on
        self.chiller_kw = (self.chw_w / 1000.0 / 3.0 + 0.8 + random.gauss(0, 0.05)) if on else 0.05

    def chw_records(self):
        """EN 13757-3 records in answer order (the point file's record numbers): energy kWh (VIF 06), volume l
        (VIF 13), power W (VIF 2B), flow l/h (VIF 3B), flow and return temperature in 0.1 C (VIF 5A, 5E)."""
        return [(0x04, 0x06, self.chw_kwh), (0x04, 0x13, self.chw_litres), (0x04, 0x2B, self.chw_w),
                (0x04, 0x3B, self.chw_lph), (0x02, 0x5A, self.chw_supply * 10), (0x02, 0x5E, self.chw_return * 10)]

    def ups_full_runtime(self):
        return 28.0 * 37.0 / max(5.0, self.ups_load)        # minutes from full charge at the present load

    def ups_runtime(self):
        return self.ups_charge / 100.0 * self.ups_full_runtime()

    def ups_battery_status(self):
        """UPS-MIB upsBatteryStatus: normal(2), batteryLow(3), batteryDepleted(4)."""
        if self.ups_charge <= 0:
            return 4
        return 3 if self.ups_on_battery and self.ups_runtime() < self.ups_low_batt_min else 2

    def value(self, path):
        return {
            'pump-1/running': self.hz > 0.5, 'pump-1/fault': self.fault, 'pump-1/speed': self.hz,
            'pump-1/power': self.kw, 'pump-1/current': self.amps,
            'flow-meter-1/flow': self.flow, 'flow-meter-1/volume-total': self.volume,
            'flow-meter-1/discharge-pressure': self.kpa,
            'main-meter/active-power': self.meter_kw, 'main-meter/energy': self.energy, 'main-meter/voltage': self.volts,
            'ahu-1/supply-air-temp': self.supply_t, 'ahu-1/return-air-temp': self.return_t,
            'ahu-1/cooling-valve': self.valve, 'ahu-1/supply-fan-status': self.fan_on,
            'tank-1/level': self.tank_level, 'tank-1/water-temp': self.tank_temp, 'tank-1/battery': self.battery,
            'chiller-1/running': self.chiller_on, 'chiller-1/fault': False,
            'chiller-1/leaving-water-temp': self.chw_supply, 'chiller-1/entering-water-temp': self.chw_return,
            'chiller-1/power': self.chiller_kw,
            **self.hp.values(),
            'reheat-1/valve': self.reheat_valve, 'reheat-1/hw-reset-requests': self.hw_requests,
            'reheat-1/hw-plant-requests': self.hw_plant_requests,
            'hw-pump-1/running': self.hwp_on, 'hw-pump-1/flow-switch': self.hwp_flow, 'hw-pump-1/fault': self.hwp_fault,
        }.get(path)

    # commands the gateway writes over Modbus, read back into the model: path -> (get, set)
    def commands(self):
        return {
            'pump-1/run-command': (lambda: self.run_cmd, lambda v: setattr(self, 'run_cmd', bool(v))),
            'pump-1/speed-command': (lambda: self.speed_cmd,
                                     lambda v: setattr(self, 'speed_cmd', max(0.0, min(100.0, v)))),
            'hp-1/run-command': (lambda: self.hp.run_cmd, lambda v: setattr(self.hp, 'run_cmd', bool(v))),
            'hw-pump-1/run-command': (lambda: self.hwp_cmd, lambda v: setattr(self, 'hwp_cmd', bool(v))),
            'hp-1/supply-temp-setpoint': (lambda: self.hp.sp_cmd,
                                          lambda v: setattr(self.hp, 'sp_cmd', max(25.0, min(65.0, v)))),
        }


def encode(p, v):
    if p['type'] == 'bool':
        return [bool(v)]
    if p['encoding'] == 'float32-abcd':
        hi, lo = struct.unpack('>HH', struct.pack('>f', float(v)))
        return [hi, lo]
    raw = int(round(float(v) / p['scale']))
    if p['encoding'] == 'uint32-abcd':
        raw = max(0, min(0xFFFFFFFF, raw))
        return [raw >> 16, raw & 0xFFFF]
    if p['encoding'] == 'int16':
        return [raw & 0xFFFF]
    return [max(0, min(0xFFFF, raw))]


def decode(p, regs):
    if p['type'] == 'bool':
        return bool(regs[0])
    return regs[0] * p['scale']


async def run_modbus(plant, points, args):
    from pymodbus.datastore import ModbusDeviceContext, ModbusSequentialDataBlock, ModbusServerContext
    from pymodbus.framer import FramerType
    from pymodbus.server import ModbusSerialServer, ModbusTcpServer

    def device():
        return ModbusDeviceContext(co=ModbusSequentialDataBlock(1, [0] * 64), di=ModbusSequentialDataBlock(1, [0] * 64),
                                   hr=ModbusSequentialDataBlock(1, [0] * 64), ir=ModbusSequentialDataBlock(1, [0] * 64))

    servers = []
    rtu = [p for p in points if p['protocol'] == 'modbus-rtu']
    tcp = [p for p in points if p['protocol'] == 'modbus-tcp']
    if rtu and not args.no_rtu:
        ctx = ModbusServerContext(devices={u: device() for u in sorted({p['device'] for p in rtu})}, single=False)
        srv = ModbusSerialServer(ctx, framer=FramerType.RTU, port=args.serial, baudrate=args.baud,
                                 bytesize=8, parity='N', stopbits=1)
        servers.append((srv, rtu))
    if tcp and not args.no_tcp:
        ctx = ModbusServerContext(devices={u: device() for u in sorted({p['device'] for p in tcp})}, single=False)
        srv = ModbusTcpServer(ctx, address=('0.0.0.0', args.tcp_port))
        servers.append((srv, tcp))
    for srv, _ in servers:
        await srv.serve_forever(background=True)
    # seed the command registers so the first read matches the model
    cmds = plant.commands()
    for srv, pts in servers:
        for p in pts:
            if p['writable'] and p['path'] in cmds:
                table, addr = p['locator'].split(':')
                await srv.async_setValues(p['device'], FC[table], int(addr), encode(p, cmds[p['path']][0]()))
    log.info('modbus: %s', ', '.join(f'{type(s).__name__} ({len(p)} points)' for s, p in servers))
    return servers


async def sync_modbus(plant, servers):
    cmds = plant.commands()
    for srv, pts in servers:
        for p in pts:
            table, addr = p['locator'].split(':')
            addr = int(addr)
            if p['writable']:      # the gateway writes commands; read them back into the model
                if p['path'] in cmds:
                    regs = await srv.async_getValues(p['device'], FC[table], addr, 1)
                    cmds[p['path']][1](decode(p, regs))
                continue
            v = plant.value(p['path'])
            if v is not None:
                await srv.async_setValues(p['device'], FC[table], addr, encode(p, v))


def run_bacnet(plant, points, args):
    from argparse import Namespace

    from bacpypes3.app import Application
    from bacpypes3.local.analog import AnalogInputObject, AnalogOutputObject, AnalogValueObjectCmd
    from bacpypes3.local.binary import BinaryInputObject, BinaryOutputObject

    bac = [p for p in points if p['protocol'] == 'bacnet-ip']
    if not bac:
        return None, {}
    instance = bac[0]['device']
    app = Application.from_args(Namespace(name='AHU-1', instance=instance, address=args.bacnet_address,
                                          network=None, foreign=None, bbmd=None, vendoridentifier=999))
    classes = {'analog-input': AnalogInputObject, 'analog-output': AnalogOutputObject,
               'analog-value': AnalogValueObjectCmd, 'binary-input': BinaryInputObject,
               'binary-output': BinaryOutputObject}
    objs = {}
    for p in bac:
        otype, inst = p['locator'].split(':')
        kw = dict(objectIdentifier=(camel(otype), int(inst)), objectName=p['point'], statusFlags=[0, 0, 0, 0],
                  description=p['display'])
        if p['type'] == 'real':
            v = plant.setpoint if p['path'] == 'ahu-1/supply-air-temp-setpoint' else (plant.value(p['path']) or 0.0)
            kw.update(presentValue=float(v), units=camel(p['units']), covIncrement=0.1)
        else:
            v = plant.fan_cmd if p['path'] == 'ahu-1/supply-fan-command' else plant.value(p['path'])
            kw.update(presentValue='active' if v else 'inactive')
            if otype == 'binary-output':
                kw.update(polarity='normal')
        obj = classes[otype](**kw)
        app.add_object(obj)
        objs[p['path']] = obj
    log.info('bacnet: device %s at %s, %d objects', instance, args.bacnet_address, len(objs))
    return app, objs


def sync_bacnet(plant, objs):
    for path, obj in objs.items():
        if path == 'ahu-1/supply-air-temp-setpoint':
            plant.setpoint = float(obj.presentValue)
        elif path == 'ahu-1/supply-fan-command':
            plant.fan_cmd = str(obj.presentValue) == 'active'
        else:
            v = plant.value(path)
            if v is None:
                continue
            if isinstance(v, bool):
                obj.presentValue = 'active' if v else 'inactive'
            else:
                obj.presentValue = round(float(v), 2)


class LoraDongle:
    """iFrogLab LoRa USB dongle (SX1272 behind a microcontroller; IL-LORA1272 UART data spec): header 0xC1, command,
    length, data, XOR of all bytes. Replies the same way; 0xAA is an acknowledgement."""

    HDR = 0xC1

    def __init__(self, port):
        import serial
        self.s = serial.Serial(port, 115200, timeout=0.5)

    def cmd(self, code, data=b''):
        frame = bytes([self.HDR, code, len(data)]) + bytes(data)
        x = 0
        for b in frame:
            x ^= b
        self.s.reset_input_buffer()
        self.s.write(frame + bytes([x]))
        head = self.s.read(3)
        if len(head) < 3 or head[0] != self.HDR:
            raise IOError(f'no reply to command 0x{code:02x}: {head.hex()}')
        body = self.s.read(head[2] + 1)
        return head[1], body[:-1]

    def setup_tx(self, mhz, bw_khz, sf, cr, dbm):
        f = round(mhz * 100)            # in 10 kHz: the firmware reports 915 MHz as 91500
        steps = [(0x01, b''), (0x04, bytes([{125: 1, 250: 2, 500: 3}[bw_khz], cr - 4, sf - 5])),
                 (0x03, bytes([0x02, f >> 16 & 0xFF, f >> 8 & 0xFF, f & 0xFF, dbm - 2]))]
        for code, data in steps:
            r, _ = self.cmd(code, data)
            if r != 0xAA:
                raise IOError(f'command 0x{code:02x} refused: reply 0x{r:02x}')

    def send(self, payload):
        r, body = self.cmd(0x05, payload)
        if r != 0xAA:
            raise IOError(f'send refused: reply 0x{r:02x} {body.hex()}')


def lora_frame(node, readings, key, now=None):
    """16 bytes: version 1, node id, UTC seconds (big-endian), three 16-bit readings, HMAC-SHA256 tag (4 bytes)."""
    body = struct.pack('>BBI3H', 1, node, int(now if now is not None else time.time()), *readings)
    return body + hmac.new(key, body, hashlib.sha256).digest()[:4]


def run_lora(plant, points, args):
    """Send the remote node's readings every poll-ms from a thread (the dongle is a blocking serial device)."""
    lp = [p for p in points if p['protocol'] == 'lora']
    if not lp or not args.lora:
        return None
    with open(args.lora_key_file, encoding='ascii') as f:
        key = bytes.fromhex(f.read().strip())
    if len(key) != 32:
        raise SystemExit('--lora-key-file: need 64 hex digits')
    nodes = sorted({p['device'] for p in lp})
    every = min(p['poll_ms'] for p in lp) / 1000.0
    radio = LoraDongle(args.lora)
    radio.setup_tx(args.lora_mhz, args.lora_bw, args.lora_sf, args.lora_cr, args.lora_dbm)
    log.info('lora: node(s) %s on %s, %.3f MHz %d kHz SF%d, every %.0f s', nodes, args.lora, args.lora_mhz,
             args.lora_bw, args.lora_sf, every)

    def loop():
        while True:
            for node in nodes:
                readings = [0, 0, 0]
                for p in lp:
                    if p['device'] == node:
                        raw = int(round(float(plant.value(p['path']) or 0.0) / p['scale']))
                        lo, hi = (-0x8000, 0x7FFF) if p['encoding'] == 'int16' else (0, 0xFFFF)
                        readings[int(p['locator'])] = max(lo, min(hi, raw)) & 0xFFFF
                try:
                    radio.send(lora_frame(node, readings, key))
                except (IOError, OSError) as e:
                    log.warning('lora: %s', e)
                    try:
                        radio.setup_tx(args.lora_mhz, args.lora_bw, args.lora_sf, args.lora_cr, args.lora_dbm)
                    except (IOError, OSError):
                        pass
            time.sleep(every)

    t = threading.Thread(target=loop, name='lora', daemon=True)
    t.start()
    return t


ENGINE_ID = '80001f8804' + b'fieldsim-ups-1'.hex()     # fixed, so the gateway's USM keys stay valid across restarts


def run_snmp(plant, points, args):
    """SNMPv3 agent (pysnmp, authPriv: HMAC-SHA-256 + AES-128) serving the UPS-MIB objects of the point file plus
    upsIdent; upsConfigLowBattTime is writable. Runs on fieldsim's asyncio loop."""
    sp = [p for p in points if p['protocol'] == 'snmp']
    if not sp or not args.snmp_key_file:
        return None
    from pysnmp.carrier.asyncio.dgram import udp
    from pysnmp.entity import config, engine
    from pysnmp.entity.rfc3413 import cmdrsp, context
    from pysnmp.proto.api import v2c
    from pyasn1.type import constraint

    with open(args.snmp_key_file, encoding='ascii') as f:
        auth_key, priv_key = (f.readline().strip(), f.readline().strip())
    if len(auth_key) < 8 or len(priv_key) < 8:
        raise SystemExit('--snmp-key-file: two passphrases of at least 8 characters, one per line')
    user = args.snmp_user
    eng = engine.SnmpEngine(snmpEngineID=v2c.OctetString(hexValue=ENGINE_ID))
    config.add_transport(eng, udp.DOMAIN_NAME, udp.UdpTransport().open_server_mode((args.snmp_address, args.snmp_port)))
    config.add_v3_user(eng, user, config.USM_AUTH_HMAC192_SHA256, auth_key, config.USM_PRIV_CFB128_AES, priv_key)
    # read the MIB-2 tree (system, UPS-MIB); write only the UPS's configuration group
    config.add_vacm_user(eng, 3, user, 'authPriv', (1, 3, 6, 1, 2, 1), (1, 3, 6, 1, 2, 1, 33, 1, 9))
    ctx = context.SnmpContext(eng)
    mib = ctx.get_mib_instrum().get_mib_builder()
    MibScalar, MibScalarInstance = mib.import_symbols('SNMPv2-SMI', 'MibScalar', 'MibScalarInstance')

    UPS = (1, 3, 6, 1, 2, 1, 33, 1)
    values = {   # instance OID -> (syntax, getter); INTEGER and Gauge32 as in RFC 1628
        UPS + (1, 1, 0): (v2c.OctetString('fieldsim'), None),                         # upsIdentManufacturer
        UPS + (1, 2, 0): (v2c.OctetString('Simulated 1000 VA UPS'), None),            # upsIdentModel
        UPS + (2, 1, 0): (v2c.Integer32(2), plant.ups_battery_status),               # upsBatteryStatus
        UPS + (2, 3, 0): (v2c.Integer32(0), lambda: round(plant.ups_runtime())),     # upsEstimatedMinutesRemaining
        UPS + (2, 4, 0): (v2c.Integer32(0), lambda: round(plant.ups_charge)),        # upsEstimatedChargeRemaining
        UPS + (2, 7, 0): (v2c.Integer32(0), lambda: round(plant.ups_batt_t)),        # upsBatteryTemperature
        UPS + (3, 3, 1, 3, 1): (v2c.Integer32(0), lambda: round(plant.ups_in_v)),     # upsInputVoltage.1
        UPS + (4, 1, 0): (v2c.Integer32(3), lambda: 5 if plant.ups_on_battery else 3),   # upsOutputSource
        UPS + (4, 4, 1, 5, 1): (v2c.Integer32(0), lambda: round(plant.ups_load)),     # upsOutputPercentLoad.1
        # upsAlarmsPresent: onBattery and inputBad during an outage, plus lowBattery
        UPS + (6, 1, 0): (v2c.Gauge32(0), lambda: 2 * plant.ups_on_battery + (plant.ups_battery_status() >= 3)),
    }

    class Live(MibScalarInstance):
        def getValue(self, name, **ctx_):
            get = values[tuple(name)][1]
            return self.getSyntax().clone(get()) if get else self.getSyntax().clone()

    class LowBattTime(MibScalarInstance):                      # upsConfigLowBattTime, minutes, writable
        def getValue(self, name, **ctx_):
            return self.getSyntax().clone(plant.ups_low_batt_min)

        def writeCommit(self, varBind, **ctx_):
            MibScalarInstance.writeCommit(self, varBind, **ctx_)
            plant.ups_low_batt_min = int(self.syntax)
            log.info('snmp: upsConfigLowBattTime set to %d min', plant.ups_low_batt_min)

    objs = []
    for oid, (syntax, _) in values.items():
        objs += [MibScalar(oid[:-1], syntax.clone()), Live(oid[:-1], oid[-1:], syntax)]
    low = UPS + (9, 7)
    low_syntax = v2c.Integer32(5).subtype(subtypeSpec=constraint.ValueRangeConstraint(1, 60))
    objs += [MibScalar(low, low_syntax.clone()).set_max_access('read-write'), LowBattTime(low, (0,), low_syntax)]
    mib.export_symbols('__FIELDSIM_UPS', *objs)
    for app in (cmdrsp.GetCommandResponder, cmdrsp.SetCommandResponder, cmdrsp.NextCommandResponder,
                cmdrsp.BulkCommandResponder):
        app(eng, ctx)
    log.info('snmp: UPS-MIB agent on udp %s:%d, SNMPv3 user %s (HMAC-SHA-256, AES-128), outage every %.0f s for %.0f s',
             args.snmp_address, args.snmp_port, user, plant.outage_every, plant.outage_for)
    return eng


async def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--points', required=True)
    ap.add_argument('--serial', default='/dev/ttyAMA0')
    ap.add_argument('--baud', type=int, default=115200)
    ap.add_argument('--tcp-port', type=int, default=1502)
    ap.add_argument('--bacnet-address', help='this board as a.b.c.d/prefix (BACnet/IP binds UDP 47808)')
    ap.add_argument('--no-bacnet', action='store_true')
    ap.add_argument('--no-rtu', action='store_true')
    ap.add_argument('--no-tcp', action='store_true')
    ap.add_argument('--status-every', type=float, default=10.0)
    ap.add_argument('--lora', help='LoRa dongle serial port (e.g. /dev/ttyACM0); the remote tank node sends from it')
    ap.add_argument('--lora-key-file', help='64 hex digits, the same key as the gateway connection\'s key-file')
    ap.add_argument('--lora-mhz', type=float, default=920.0)
    ap.add_argument('--lora-bw', type=int, choices=(125, 250, 500), default=125)
    ap.add_argument('--lora-sf', type=int, choices=range(6, 13), default=9)
    ap.add_argument('--lora-cr', type=int, choices=range(5, 9), default=5)
    ap.add_argument('--lora-dbm', type=int, choices=range(2, 18), default=2)
    ap.add_argument('--snmp-key-file', help="SNMPv3 passphrases (authentication, privacy; one per line), the same file "
                                            "as the gateway connection's key-file; serves the UPS over SNMP")
    ap.add_argument('--snmp-address', default='0.0.0.0')
    ap.add_argument('--snmp-port', type=int, default=1161, help='UDP port (161 needs root)')
    ap.add_argument('--snmp-user', default='gateway')
    ap.add_argument('--ups-outage-every', type=float, default=0.0, help='seconds between simulated mains failures')
    ap.add_argument('--ups-outage-for', type=float, default=180.0, help='seconds each failure lasts')
    ap.add_argument('--hp-trip-every', type=float, default=0.0,
                    help='seconds between simulated heat pump trips (water flow switch), for alarm demos')
    ap.add_argument('--hp-model', choices=('curves', 'table'), default='curves',
                    help="heat pump performance: 'curves', EnergyPlus curves fitted to a real 40 kW unit's data book "
                         "(sim/fit_awhp.py), or 'table', the earlier illustrative map (fallback)")
    ap.add_argument('--mbus-port', type=int, default=10001, help='TCP port of the simulated M-Bus level converter')
    ap.add_argument('--no-mbus', action='store_true')
    ap.add_argument('--knx-ip', help='this board\'s address for KNXnet/IP routing (multicast 224.0.23.12:3671)')
    ap.add_argument('--weather', metavar='LAT,LON',
                    help='drive the AHU load and town water demand by the real weather here (Open-Meteo, every 15 min) '
                         'on the real clock; without it they follow a synthetic 10-minute day')
    args = ap.parse_args(argv)
    if args.lora and not args.lora_key_file:
        ap.error('--lora needs --lora-key-file')
    logging.basicConfig(level=logging.INFO, format='%(asctime)s %(name)s %(message)s')
    _, points = pointgen.load_points(args.points)
    plant = Plant(args.hp_model)
    weather_task = None
    if args.weather:
        lat, lon = (float(x) for x in args.weather.split(','))
        plant.weather = Weather(lat, lon)
        weather_task = asyncio.create_task(plant.weather.run())  # noqa: F841 (kept for the loop's lifetime)
    servers = await run_modbus(plant, points, args)
    app, objs = (None, {})
    if not args.no_bacnet:
        if not args.bacnet_address:
            ap.error('--bacnet-address is required unless --no-bacnet')
        app, objs = run_bacnet(plant, points, args)
    run_lora(plant, points, args)
    plant.hp_trip_every = plant.hp_trip_next = args.hp_trip_every
    plant.outage_every, plant.outage_for = args.ups_outage_every, min(args.ups_outage_for, args.ups_outage_every)
    snmp_engine = run_snmp(plant, points, args)  # noqa: F841 (kept alive for the loop's lifetime)
    mbus_server = None
    addresses = sorted({p['device'] for p in points if p['protocol'] == 'mbus'})
    if addresses and not args.no_mbus:
        import mbusslave
        meters = [mbusslave.Meter(a, 70000000 + a, plant.chw_records) for a in addresses]
        mbus_server, _ = await mbusslave.serve(meters, '0.0.0.0', args.mbus_port)  # noqa: F841
    knx = None
    if args.knx_ip:
        import knxsim
        knx = await knxsim.run(plant, points, args.knx_ip)  # noqa: F841
    last, last_status = time.monotonic(), 0.0
    while True:
        await asyncio.sleep(0.5)
        now = time.monotonic()
        plant.step(now - last)
        last = now
        await sync_modbus(plant, servers)
        sync_bacnet(plant, objs)
        if now - last_status >= args.status_every:
            last_status = now
            log.info('pump %s %.1f Hz %.1f m3/h %.2f kW %.0f kPa | ahu fan %s supply %.1f C sp %.1f valve %.0f%% | '
                     'meter %.1f kW | tank %.1f%% | ups %s %.0f%% %.0f min | chw %.1f kW', 'run' if plant.run_cmd else 'stop',
                     plant.hz,
                     plant.flow, plant.kw, plant.kpa, 'on' if plant.fan_on else 'off', plant.supply_t, plant.setpoint,
                     plant.valve, plant.meter_kw, plant.tank_level, 'battery' if plant.ups_on_battery else 'mains',
                     plant.ups_charge, plant.ups_runtime(), plant.chw_w / 1000)


if __name__ == '__main__':
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
