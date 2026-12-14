// Operator workstation (operator.html), drawn after ANSI/ISA-101.01: a level-1 overview of every system, a level-2
// display for heating hot water with the supply-water setpoint's priority array (who wrote each slot and when) and an
// override's measured cost, the plant's manual overrides, and the event log. Data from host/ops (/ops/*), every 3 s.
// SPDX-License-Identifier: Apache-2.0
type Pv = { value: number | boolean | null; units: string; display?: string; quality: string; time?: string };
type Slot = { priority: number; value: number; origin: string; writer: string; since?: string; expires?: string; overdue?: boolean };
type Note = { t: string; by: string; text: string };
type Ov = Slot & { path: string; name: string; units: string; reason: string | null; mine: boolean;
  by?: string | null; set?: string | null; notes?: Note[]; autoRelease?: boolean };
type Ev = { t: string; kind: string; path: string; name: string; priority: number; value: number | boolean;
  writer: string; heldBy?: string; reason: string | null };
type Alarm = { path: string; name: string; equipment: string; priority: number; active: boolean; acked: boolean;
  since: string; cleared: string | null; value: unknown; text: string };
type Shelf = { id: string; reason: string; by: string; at: string; until: string; alarm: Alarm | null };
type Avg = { power: number; cop: number | null; minutes: number };
type State = {
  now: string; error: string | null; operatorPriority: number;
  values: Record<string, Pv>; all?: Record<string, Pv>;
  command: { value?: number; command?: { value: number; priority: number }; slots?: Slot[] } | null;
  override: { start: number; priority: number; kwhExtra: number;
    baseline: Avg | null; now: Avg | null; settled?: boolean } | null;
  history: [number, number | null, number | null, number | null, number | null, number][];
  overrides: Ov[]; events: Ev[]; alarms?: Alarm[]; shelved?: Shelf[];
};

const $ = (id: string) => document.getElementById(id)!;
const num = (v: unknown, d = 1) => typeof v === 'number' && isFinite(v) ? v.toFixed(d) : '–';
const esc = (x: unknown) => String(x ?? '').replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]!));
const LEVELS: Record<number, string> = {
  1: 'Manual life safety', 2: 'Automatic life safety', 5: 'Critical equipment control', 6: 'Minimum on/off',
  8: 'Manual operator', 16: 'Automatic (lowest)',
};
// an operator override is a software command at priority 1-8 (OVR); HAND would be a switch on the panel itself
const MAN = '<span class="tag">OVR</span>';
const DUE = '<span class="tag due">OVERDUE</span>';
// hp-1/operating-mode (the unit's input register 7) and hp-1/alarm-code (register 8)
const HP_MODE = ['OFF', 'STANDBY', 'HEATING', 'DEFROST', 'START DELAY', 'TRIPPED', 'LOCKED OUT'];
const HP_ALARM: Record<number, string> = { 11: 'high refrigerant pressure', 21: 'outdoor air below -20 °C',
  31: 'water flow switch open', 90: 'three trips in an hour: locked out' };
const AUTO = '<span class="tag auto">AUTO</span>';
// ISA-18.2 priority 1 high, 2 medium, 3 low: red diamond, amber triangle, yellow square, each with its number
function almIcon(prio: number, unack = false): string {
  const shape = prio === 1 ? '<path d="M9 1 L17 9 L9 17 L1 9 Z" fill="var(--alm1)"/>'
    : prio === 2 ? '<path d="M9 1.5 L17 16 H1 Z" fill="var(--alm2)"/>' : '<rect x="2" y="2" width="14" height="14" fill="var(--alm3)"/>';
  const ty = prio === 2 ? 14 : 13;
  return `<svg class="alm${unack ? ' unack' : ''}" viewBox="0 0 18 18" role="img" aria-label="priority ${prio} alarm">${shape}` +
    `<text x="9" y="${ty}" text-anchor="middle" font-size="10" font-weight="700" fill="${prio === 1 ? '#fff' : '#000'}">${prio}</text></svg>`;
}
const PRIO_NAME: Record<number, string> = { 1: 'high', 2: 'medium', 3: 'low' };

function ago(ms: number): string {
  const s = Math.max(0, Math.round(ms / 1000));
  if (s < 60) return `${s} s`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min ${String(s % 60).padStart(2, '0')} s`;
  const h = Math.floor(m / 60);
  return h < 48 ? `${h} h ${m % 60} min` : `${Math.floor(h / 24)} days`;
}
const left = (st: State, s: Slot) => s.expires ? ago(Date.parse(s.expires) - Date.parse(st.now)) : '';
// the gateway marks an override overdue once its review time has passed; it is kept and escalated, not dropped
const isDue = (st: State, s: Slot) => !!s.overdue || (!!s.expires && Date.parse(s.expires) <= Date.parse(st.now));
const review = (st: State, s: Slot) => !s.expires ? 'no review time'
  : isDue(st, s) ? `review overdue by ${ago(Date.parse(st.now) - Date.parse(s.expires))}` : `review due in ${left(st, s)}`;
const opName = () => (($('op-name') as HTMLInputElement).value || '').trim();
const fmtv = (v: unknown, u = '') => typeof v === 'boolean' ? (v ? 'on' : 'off') : typeof v === 'number' ? `${num(v)}${u ? ' ' + u : ''}` : '–';
function who(s: Slot): string {
  // the gateway's own words, shortened for a table row
  return s.writer.replace(/ \(through the gateway's BACnet server\)/, '').replace(/^a |^the /, m => m === 'a ' ? 'A ' : 'The ');
}

// ---- level 1: systems and the points each shows. Ranges and normal bands are this demo plant's, set here.
type Row = { p: string; l: string; lo?: number; hi?: number; n?: [number, number]; sp?: string; band?: number;
  on?: [string, string]; d?: number; u?: string; names?: string[] };
type Sys = { title: string; href?: string; rows: Row[] };
const SYSTEMS: Sys[] = [
  { title: 'Heating hot water', href: '#hhw', rows: [
    { p: 'hp-1/operating-mode', l: 'Heat pump 1', names: HP_MODE },
    { p: 'hp-1/leaving-water-temp', l: 'Supply water', lo: 20, hi: 70, sp: 'hp-1/supply-temp-setpoint', band: 3 },
    { p: 'hp-1/supply-temp-setpoint', l: 'Supply setpoint', lo: 20, hi: 70 },
    { p: 'hp-1/cop', l: 'Efficiency (COP)', lo: 0, hi: 7, n: [2.5, 7], d: 2, u: '' },
    { p: 'hp-1/power', l: 'Electric power', lo: 0, hi: 30, d: 2 },
  ] },
  { title: 'Chilled water', rows: [
    { p: 'chiller-1/running', l: 'Chiller 1', on: ['RUN', 'STOP'] },
    { p: 'chiller-1/leaving-water-temp', l: 'Supply water', lo: 0, hi: 20, n: [5.5, 8.5] },
    { p: 'chiller-1/entering-water-temp', l: 'Return water', lo: 0, hi: 20, n: [8, 14] },
    { p: 'chiller-1/power', l: 'Electric power', lo: 0, hi: 30, d: 2 },
    { p: 'chw-meter-1/power', l: 'AHU-1 coil load', lo: 0, hi: 30, d: 2 },
  ] },
  { title: 'Air-handling unit 1', rows: [
    { p: 'ahu-1/supply-fan-status', l: 'Supply fan', on: ['RUN', 'STOP'] },
    { p: 'ahu-1/supply-air-temp', l: 'Supply air', lo: 10, hi: 30, sp: 'ahu-1/supply-air-temp-setpoint', band: 1.5 },
    { p: 'ahu-1/return-air-temp', l: 'Return air', lo: 15, hi: 30, n: [20, 25] },
    { p: 'ahu-1/cooling-valve', l: 'Cooling valve', lo: 0, hi: 100, d: 0 },
  ] },
  { title: 'Pumping · flow loop', rows: [
    { p: 'flow-loop-1/enable', l: 'Flow control', on: ['AUTO', 'OFF'] },
    { p: 'pump-1/running', l: 'Pump 1', on: ['RUN', 'STOP'] },
    { p: 'flow-meter-1/flow', l: 'Flow', lo: 0, hi: 200, sp: 'flow-loop-1/setpoint', band: 12, d: 0 },
    { p: 'flow-meter-1/discharge-pressure', l: 'Discharge pressure', lo: 0, hi: 400, n: [150, 250], d: 0 },
    { p: 'pump-1/speed', l: 'Drive speed', lo: 0, hi: 50 },
  ] },
  { title: 'Office 1', rows: [
    { p: 'office-1/room-temp', l: 'Room temperature', lo: 15, hi: 30, n: [20, 25] },
    { p: 'office-1/presence', l: 'Occupancy', on: ['OCCUPIED', 'EMPTY'] },
    { p: 'office-1/light', l: 'Light', on: ['ON', 'OFF'] },
    { p: 'office-1/blind-position', l: 'Blind closed', lo: 0, hi: 100, d: 0 },
  ] },
  { title: 'Electrical', rows: [
    { p: 'main-meter/active-power', l: 'Building demand', lo: 0, hi: 60, d: 1 },
    { p: 'main-meter/voltage', l: 'Supply voltage', lo: 200, hi: 260, n: [216, 253], d: 0 },
    { p: 'ups-1/on-battery', l: 'Controls UPS', on: ['ON BATTERY', 'MAINS'] },
    { p: 'ups-1/battery-charge', l: 'UPS battery', lo: 0, hi: 100, n: [50, 100], d: 0 },
    { p: 'grid/sa1-price', l: 'Grid price (SA1)', d: 0 },
  ] },
  { title: 'Site', rows: [
    { p: 'weather/outdoor-air-temp', l: 'Outside air', lo: -5, hi: 45, d: 1 },
    { p: 'tank-1/level', l: 'Rainwater tank', lo: 0, hi: 100, n: [20, 95], d: 0 },
    { p: 'basement-leak-1/leak', l: 'Basement leak sensor', on: ['LEAK', 'DRY'] },
  ] },
];

let st: State | null = null;
let busy = false;
const sample = new URLSearchParams(location.search).has('sample');
// ?sample=auto starts with the heat pump under its automatic reset (no override held in the last hour)
const sampleAuto = new URLSearchParams(location.search).get('sample') === 'auto';
const val = (k: string) => (st?.all?.[k] ?? st?.values[k]) as Pv | undefined;
const manPaths = () => new Set((st?.overrides ?? []).map(o => o.path));

function makeSampleState(): State {
  const now = Date.now(), iso = (t: number) => new Date(t).toISOString();
  const pv = (v: number | boolean, u = '', d = ''): Pv => ({ value: v, units: u, display: d, quality: 'ok', time: iso(now - 3000) });
  const ovStart = now - 22 * 60e3, ovExp = now + 98 * 60e3;
  const all: Record<string, Pv> = {
    'hp-1/operating-mode': pv(2, '', 'Operating mode'),
    'hp-1/leaving-water-temp': pv(59.4, '°C', 'Hot water leaving temperature'),
    'hp-1/entering-water-temp': pv(52.1, '°C', 'Hot water entering temperature'),
    'hp-1/outdoor-air-temp': pv(11.4, '°C', 'Outdoor air temperature'),
    'hp-1/compressor-speed': pv(84, '%', 'Compressor speed'),
    'hp-1/heat-output': pv(33.4, 'kW', 'Heat output'),
    'hp-1/power': pv(11.5, 'kW', 'Heat pump electrical power'),
    'hp-1/cop': pv(2.9, 'COP', 'Coefficient of performance'),
    'hp-1/running': pv(true, '', 'Compressor running'),
    'hp-1/supply-temp-setpoint': pv(60.0, '°C', 'Supply water temperature setpoint'),
    'hp-1/max-supply-temp': pv(75.0, '°C', 'Hottest water the unit can make now'),
    'hp-1/starts-last-hour': pv(1, '', 'Compressor starts in the last hour'),
    'hp-1/run-hours': pv(412, 'h', 'Compressor run hours'),
    'hp-1/run-command': pv(true, '', 'Run command'),
    'hw-pump-1/run-command': pv(true, '', 'Run command'),
    'hw-pump-1/running': pv(true, '', 'Running'),
    'hw-pump-1/flow-switch': pv(true, '', 'Flow proven'),
    'hw-pump-1/fault': pv(false, '', 'Pump fault'),
    'hw-plant-1/output': pv(1, '', 'Plant enabled'),
    'hw-plant-1/setpoint': pv(23.9, '°C', 'Outdoor-air lockout'),
    'hw-reset-1/setpoint': pv(41.5, '°C', 'Supply water target from the reset'),
    'hw-reset-1/enable': pv(true, '', 'Reset enable'),
    'reheat-1/valve': pv(64, '%', 'Reheat valve position'),
    'reheat-1/hw-reset-requests': pv(0, '', 'Heating hot-water reset requests'),
    'reheat-1/hw-plant-requests': pv(1, '', 'Heating hot-water plant requests'),
    'chiller-1/running': pv(true, '', 'Chiller running'),
    'chiller-1/leaving-water-temp': pv(7.1, '°C'),
    'chiller-1/entering-water-temp': pv(11.8, '°C'),
    'chiller-1/power': pv(6.4, 'kW'),
    'chw-meter-1/power': pv(19.2, 'kW'),
    'ahu-1/supply-fan-status': pv(true, ''),
    'ahu-1/supply-air-temp': pv(13.2, '°C'),
    'ahu-1/supply-air-temp-setpoint': pv(13.0, '°C'),
    'ahu-1/return-air-temp': pv(22.4, '°C'),
    'ahu-1/cooling-valve': pv(48, '%'),
    'flow-loop-1/enable': pv(true, ''),
    'flow-loop-1/setpoint': pv(120, 'm³/h'),
    'pump-1/running': pv(true, ''),
    'flow-meter-1/flow': pv(119.6, 'm³/h'),
    'flow-meter-1/discharge-pressure': pv(198, 'kPa'),
    'pump-1/speed': pv(38.5, 'Hz'),
    'office-1/room-temp': pv(22.1, '°C'),
    'office-1/presence': pv(true, ''),
    'office-1/light': pv(true, ''),
    'office-1/blind-position': pv(20, '%'),
    'main-meter/active-power': pv(34.2, 'kW'),
    'main-meter/voltage': pv(236, 'V'),
    'ups-1/on-battery': pv(false, ''),
    'ups-1/battery-charge': pv(98, '%'),
    'grid/sa1-price': pv(142, '$/MWh'),
    'weather/outdoor-air-temp': pv(11.4, '°C'),
    'tank-1/level': pv(68, '%'),
    'basement-leak-1/leak': pv(false, ''),
  };
  const slots: Slot[] = [
    { priority: 8, value: 60.0, origin: 'bacnet 192.168.1.20:47809', writer: 'a BACnet client at 192.168.1.20:47809 (through the gateway\'s BACnet server)', since: iso(ovStart), expires: iso(ovExp) },
    { priority: 16, value: 41.5, origin: 'ctrld', writer: 'the hw-reset-1 trim-and-respond reset on the gateway (ctrld)', since: iso(now - 3600e3) },
  ];
  const bacWriter = slots[0].writer;
  const history: State['history'] = [];
  for (let m = 59; m >= 0; m--) {
    const t = now - m * 60e3, over = !sampleAuto && m <= 22;
    const pwr = over ? 11.4 + Math.sin(m) * 0.3 : 7.0 + Math.cos(m * 0.5) * 0.3;     // sim/heatpump.py curves at 11.4 C outside
    history.push([t, Number(pwr.toFixed(2)), over ? 2.9 : 4.3, over ? 59.2 : 41.6, over ? 60.0 : 41.5, over ? 8 : 16]);
  }
  if (sampleAuto) {
    // the reset at priority 16 is in control: 41.5 °C, 7.0 kW at COP 4.3, heat 30.1 kW, return ~6.5 K below the supply
    slots.shift();
    Object.assign(all['hp-1/supply-temp-setpoint'], { value: 41.5 });
    Object.assign(all['hp-1/leaving-water-temp'], { value: 41.3 });
    Object.assign(all['hp-1/entering-water-temp'], { value: 34.8 });
    Object.assign(all['hp-1/heat-output'], { value: 30.1 });
    Object.assign(all['hp-1/power'], { value: 7.0 });
    Object.assign(all['hp-1/cop'], { value: 4.3 });
  }
  return {
    now: iso(now),
    error: null,
    operatorPriority: 8,
    values: all,
    all,
    command: sampleAuto ? { value: 41.5, command: { value: 41.5, priority: 16 }, slots }
      : { value: 60.0, command: { value: 60.0, priority: 8 }, slots },
    override: sampleAuto ? null : {
      start: ovStart,
      priority: 8,
      kwhExtra: 1.7,
      baseline: { power: 7.0, cop: 4.3, minutes: 60 },
      now: { power: 11.5, cop: 2.9, minutes: 22 },
      settled: true,
    },
    history,
    overrides: [...(sampleAuto ? [] : [{
      ...slots[0],
      path: 'hp-1/supply-temp-setpoint',
      name: 'Supply water temperature setpoint',
      units: 'degrees-celsius',
      reason: 'Cold complaint on north wing during morning warm-up',
      by: 'J. Tan (FM day shift)', set: iso(ovStart), notes: [],
      mine: true,
    }]), {
      // a forgotten one: set two days ago, its review long past, so the gateway escalates it (OVERDUE + alarm)
      priority: 8, value: 13.0, origin: 'bacnet 192.168.1.20:47809', writer: bacWriter,
      since: iso(now - 50 * 3600e3), expires: iso(now - 48 * 3600e3), overdue: true,
      path: 'ahu-1/supply-air-temp-setpoint', name: 'Supply air temperature setpoint', units: 'degrees-celsius',
      reason: 'Hot complaint, level 2 meeting room (WO-4471)', by: 'night shift', set: iso(now - 50 * 3600e3), notes: [],
      mine: true,
    }],
    events: [
      ...(sampleAuto ? [] : [{ t: iso(ovStart), kind: 'set', path: 'hp-1/supply-temp-setpoint', name: 'Supply water temperature setpoint', priority: 8, value: 60.0, writer: bacWriter, reason: 'Cold complaint on north wing during morning warm-up' }]),
      { t: iso(now - 41 * 60e3), kind: 'cleared', path: 'ups-1/on-battery', name: 'On battery', priority: 2, value: false, writer: 'ups-1', reason: 'Mains restored' },
      { t: iso(now - 48 * 3600e3), kind: 'overdue', path: 'ahu-1/supply-air-temp-setpoint', name: 'Supply air temperature setpoint', priority: 8, value: 13.0, writer: bacWriter, reason: 'Hot complaint, level 2 meeting room (WO-4471)' },
    ],
    alarms: [
      { path: 'override:ahu-1/supply-air-temp-setpoint@8', name: 'Override overdue: Supply air temperature setpoint', equipment: 'Override register', priority: 3, active: true, acked: false, since: iso(now - 48 * 3600e3), cleared: null, value: 13.0, text: '13 at priority 8, held by night shift for 2 days (Hot complaint, level 2 meeting room (WO-4471)); justify it to keep it, or release it' },
      { path: 'ups-1/on-battery', name: 'On battery', equipment: 'Controls UPS', priority: 2, active: false, acked: false, since: iso(now - 46 * 60e3), cleared: iso(now - 41 * 60e3), value: false, text: 'Cleared after 5 min test transfer' },
      { path: 'offline:tank-1', name: 'No communication', equipment: 'Storage tank (remote, LoRa)', priority: 2, active: true, acked: true, since: iso(now - 25 * 60e3), cleared: null, value: null, text: 'all 3 of its points unreadable for over 5 min (stale); its own alarms cannot be raised until it is back. Check the device, its power and its network or bus' },
    ],
    shelved: [{
      id: 'low:basement-leak-1/battery', reason: 'Battery ordered, fitting tomorrow (WO-5133)', by: 'night shift',
      at: iso(now - 3 * 3600e3), until: iso(now + 9 * 3600e3),
      alarm: { path: 'low:basement-leak-1/battery', name: 'Sensor battery low', equipment: 'Basement leak sensor (LoRaWAN)', priority: 3, active: true, acked: true, since: iso(now - 5 * 3600e3), cleared: null, value: 2.9, text: "2.9 V, below 3. Replace the leak sensor's battery: without it a leak goes unreported" },
    }],
  };
}

// sample mode: add the heat pump's current power, COP, supply, setpoint and winning priority to the chart history,
// as the gateway's own once-a-minute history would (at most one point every 20 s, or at once when `force`)
function sampleHistory(force = false) {
  if (!st) return;
  const now = Date.parse(st.now), last = st.history[st.history.length - 1];
  if (!force && last && now - last[0] < 20e3) return;
  const n = (k: string) => Number(st!.values[k]?.value);
  st.history.push([now, n('hp-1/power'), n('hp-1/cop'), n('hp-1/leaving-water-temp'), n('hp-1/supply-temp-setpoint'),
    st.command?.command?.priority ?? 16]);
}

function sampleAction(path: string, body?: Record<string, unknown>) {
  if (!st) return;
  // close the run before this action at the current values, so the step (and the end of an override band) shows here
  const step = !path.endsWith('ack') && !path.endsWith('shelve') && !path.endsWith('renew');
  if (step) sampleHistory(true);
  try { sampleChange(path, body); } finally {
    if (step && st) { st.now = new Date(Date.parse(st.now) + 1).toISOString(); sampleHistory(true); }
  }
}

function sampleChange(path: string, body?: Record<string, unknown>) {
  if (!st) return;
  const now = Date.now(), iso = new Date(now).toISOString(), by = String(body?.by || 'operator at this workstation');
  st.now = iso;
  if (path.endsWith('shelve')) {
    const id = String(body?.path ?? '');
    st.shelved = st.shelved ?? [];
    if (path.endsWith('unshelve')) {
      const x = st.shelved.find(y => y.id === id);
      st.shelved = st.shelved.filter(y => y.id !== id);
      if (x?.alarm) st.alarms = [...(st.alarms ?? []), x.alarm];
      st.events.unshift({ t: iso, kind: 'unshelved', path: id, name: x?.alarm?.name ?? id, priority: x?.alarm?.priority ?? 3, value: null as unknown as number, writer: by, reason: 'returned to the list' });
    } else {
      const a = (st.alarms ?? []).find(y => y.path === id);
      if (!a) return;
      const reason = String(body?.reason ?? '');
      st.alarms = (st.alarms ?? []).filter(y => y !== a);
      st.shelved.push({ id, reason, by, at: iso, until: new Date(now + Number(body?.minutes ?? 60) * 60e3).toISOString(), alarm: a });
      st.events.unshift({ t: iso, kind: 'shelved', path: id, name: a.name, priority: a.priority, value: a.value as number, writer: by, reason });
    }
    return;
  }
  if (path.endsWith('ack')) {
    const target = body?.path as string | undefined;
    st.alarms = (st.alarms ?? []).filter(a => {
      if (target && a.path !== target) return true;
      if (!a.acked) st!.events.unshift({ t: iso, kind: 'acked', path: a.path, name: a.name, priority: a.priority, value: a.value as number | boolean, writer: by, reason: a.text });
      a.acked = true;
      return a.active;
    });
    return;
  }
  const HPP = 'hp-1/supply-temp-setpoint', target = String(body?.path ?? HPP);
  const ov = st.overrides.find(o => o.path === target && o.priority === 8);
  // the register's overdue alarm for a point clears once it is kept or released
  const clearAlarm = (why: string) => {
    for (const a of st!.alarms ?? []) if (a.path === `override:${target}@8` && a.active) {
      a.active = false; a.cleared = iso;
      st!.events.unshift({ t: iso, kind: 'cleared', path: a.path, name: a.name, priority: 3, value: a.value as number, writer: 'Override register', reason: why });
    }
    st!.alarms = (st!.alarms ?? []).filter(a => a.active || !a.acked);
  };
  const slots = st.command?.slots ?? [];
  const autoVal = slots.find(s => s.priority === 16)?.value ?? 41.5;
  if (path.endsWith('release')) {
    if (!ov) return;
    st.overrides = st.overrides.filter(o => o !== ov);
    st.events.unshift({ t: iso, kind: 'released', path: target, name: ov.name, priority: 8, value: ov.value, writer: by, reason: ov.reason });
    clearAlarm('released');
    if (target === HPP) {
      st.command = { value: autoVal, command: { value: autoVal, priority: 16 }, slots: slots.filter(s => s.priority !== 8) };
      st.override = null;
      st.values['hp-1/supply-temp-setpoint'].value = autoVal;
      st.values['hp-1/leaving-water-temp'].value = autoVal - 0.2;
      // heat = COP x power (4.3 x 7.0 = 30.1 kW); same flow as the override (~1.1 kg/s), so the return is ~6.5 K below the supply
      st.values['hp-1/heat-output'].value = 30.1;
      st.values['hp-1/entering-water-temp'].value = Math.round((autoVal - 0.2 - 6.5) * 10) / 10;
      st.values['hp-1/power'].value = 7.0;
      st.values['hp-1/cop'].value = 4.3;
    } else if (st.values[target]) st.values[target].value = 15.0;
  } else if (path.endsWith('renew')) {
    if (!ov) return;
    ov.since = iso;
    ov.expires = new Date(now + 7200e3).toISOString();
    ov.overdue = false;
    ov.notes = [...(ov.notes ?? []), { t: iso, by, text: String(body?.reason ?? '') }];
    const slot = slots.find(s => s.priority === 8);
    if (target === HPP && slot) { slot.since = ov.since; slot.expires = ov.expires; slot.overdue = false; }
    st.events.unshift({ t: iso, kind: 'renewed', path: target, name: ov.name, priority: 8, value: ov.value, writer: by, reason: String(body?.reason ?? '') });
    clearAlarm('justified: review starts over');
  } else {
    const v = Number(body?.value ?? 60), reason = String(body?.reason ?? 'Operator override');
    const exp = new Date(now + 7200e3).toISOString();
    const writer = 'a BACnet client at 192.168.1.20:47809 (through the gateway\'s BACnet server)';
    const s8: Slot = { priority: 8, value: v, origin: 'bacnet 192.168.1.20:47809', writer, since: iso, expires: exp };
    st.command = { value: v, command: { value: v, priority: 8 }, slots: [s8, ...slots.filter(s => s.priority !== 8)] };
    st.overrides = [{ ...s8, path: HPP, name: 'Supply water temperature setpoint', units: 'degrees-celsius', reason, by, set: iso, notes: [], mine: true },
      ...st.overrides.filter(o => o.path !== HPP)];
    st.override = { start: now - 12 * 60e3, priority: 8, kwhExtra: 0.9, baseline: { power: 7.0, cop: 4.3, minutes: 60 }, now: { power: v > 48 ? 11.5 : 8.0, cop: v > 48 ? 2.9 : 3.8, minutes: 12 }, settled: true };
    st.values['hp-1/supply-temp-setpoint'].value = v;
    st.values['hp-1/leaving-water-temp'].value = v - 0.5;
    st.values['hp-1/heat-output'].value = v > 48 ? 33.4 : 30.4;
    st.values['hp-1/entering-water-temp'].value = Math.round((v - 0.5 - (v > 48 ? 7.3 : 6.6)) * 10) / 10;
    st.values['hp-1/power'].value = v > 48 ? 11.5 : 8.0;
    st.values['hp-1/cop'].value = v > 48 ? 2.9 : 3.8;
    st.events.unshift({ t: iso, kind: 'set', path: HPP, name: 'Supply water temperature setpoint', priority: 8, value: v, writer: by, reason });
  }
}

function row(r: Row, man: Set<string>): string {
  const pv = val(r.p), v = pv?.value, ok = !!pv && pv.quality === 'ok' && v !== null && v !== undefined;
  const units = r.u ?? (pv?.units ?? '');
  const tag = man.has(r.p) ? ` ${MAN}` : '';
  let shown: string;
  if (!ok) shown = 'no data';
  else if (r.names) shown = `<span class="state-txt">${r.names[v as number] ?? `code ${v}`}</span>`;
  else if (typeof v === 'boolean') shown = `<span class="state-txt">${r.on ? r.on[v ? 0 : 1] : v ? 'ON' : 'OFF'}</span>`;
  else if (r.p === 'hp-1/cop' && v === 0) shown = '<span class="state-txt">OFF</span>';     // the unit reports 0 while stopped
  else shown = `${num(v, r.d ?? 1)}${units ? ` <small>${esc(units)}</small>` : ''}`;
  const al = st?.alarms?.find(a => a.path === r.p && a.active);
  if (al) shown = almIcon(al.priority, !al.acked) + ' ' + shown;
  return `<div class="pt${ok ? '' : ' bad'}"><span class="l" title="${esc(pv?.display ?? r.p)}">${esc(r.l)}${tag}</span>` +
    `<span class="v num">${shown}</span></div>`;
}

function overview() {
  const man = manPaths();
  $('sys').innerHTML = SYSTEMS.map(s => {
    const n = s.rows.some(r => man.has(r.p));
    const al = (st?.alarms ?? []).filter(a => a.active && s.rows.some(r => r.p === a.path)).sort((a, b) => a.priority - b.priority)[0];
    const go = s.href ? `<a class="go" href="${s.href}">Open display →</a>` : '';
    return `<section class="panel"><h2>${go}${al ? almIcon(al.priority, !al.acked) + ' ' : ''}${esc(s.title)}${n ? ` ${MAN}` : ''}</h2>${s.rows.map(r => row(r, man)).join('')}</section>`;
  }).join('');
}

function render() {
  if (!st) return;
  const v = (k: string) => st!.values[k]?.value as number | undefined;
  const live = !st.error && st.values['hp-1/power']?.quality === 'ok';
  $('live').innerHTML = sample ? `<span title="No gateway connected: values made up in the browser">Sample data</span> <b>${new Date(st.now).toLocaleTimeString()}</b>`
    : live ? `Live <b>${new Date(st.now).toLocaleTimeString()}</b>`
    : `<b>NO DATA</b>${st.error ? ' · ' + esc(st.error) : ''} · <a href="?sample">try ?sample</a>`;
  $('live').classList.toggle('stale', !live);
  $('oat').textContent = num(v('hp-1/outdoor-air-temp'));
  $('price').textContent = num(v('grid/sa1-price'), 0);
  const ovs = st.overrides ?? [];
  $('ov-count').textContent = String(ovs.length);
  $('ov-count').className = `count num${ovs.length ? ' man' : ''}`;
  alarmsView();
  overview();
  hhw(v);
  lists();
}

/* flow proven to the heat pump: its pump's status and its flow switch, both read and on */
function flowProven(): boolean {
  const on = (p?: Pv) => !!p && p.quality === 'ok' && p.value === true;
  return on(val('hw-pump-1/running')) && on(val('hw-pump-1/flow-switch'));
}

/* the heat pump's hot-water pump on the schematic: state in words (ISA-101: no colour for normal states) */
function pumpState(): string {
  const run = val('hw-pump-1/running'), fault = val('hw-pump-1/fault'), cmd = val('hw-pump-1/run-command');
  if (!run || run.quality !== 'ok') return 'NO DATA';
  if (fault?.quality === 'ok' && fault.value === true) return 'FAULT';
  if (run.value !== true) return cmd?.value === true ? 'NOT RUNNING' : 'OFF';
  return flowProven() ? 'ON · FLOW' : 'ON · NO FLOW';
}

/* the Guideline 36 plant enable (hw-plant-1 on the gateway) and why it is in its state */
function plantRow(man: Set<string>): string {
  const on = val('hw-plant-1/output'), lot = val('hw-plant-1/setpoint'), oat = val('hp-1/outdoor-air-temp');
  const req = val('reheat-1/hw-plant-requests'), run = val('hp-1/run-command');
  const ok = (p?: Pv) => !!p && p.quality === 'ok' && typeof p.value === 'number';
  let shown: string, why = '';
  if (!ok(on) || !ok(lot)) shown = 'no data';
  else if (on!.value) {
    shown = '<span class="state-txt">ENABLED</span>';
    if (!flowProven()) why = 'heat pump waits for proof of flow';
  } else {
    shown = '<span class="state-txt">DISABLED</span>';
    why = ok(oat) && (oat!.value as number) >= (lot!.value as number)
      ? `outside ${num(oat!.value as number)} ≥ ${num(lot!.value as number)} °C lockout`
      : ok(req) && !req!.value ? 'no requests' : 'minimum off time';
  }
  const tag = man.has('hp-1/run-command') ? ` ${MAN}` : '';
  const title = 'Guideline 36 plant enable on the gateway (hw-plant-1): on with a request below the outdoor-air ' +
    `lockout${ok(lot) ? ' ' + num(lot!.value as number) + ' °C' : ''}, at least 15 min on and off; ` +
    'the heat pump only once its pump runs and the flow switch proves flow, the pump running on 3 min after it' +
    (run && typeof run.value === 'boolean' ? `; run command ${run.value ? 'ON' : 'OFF'}` : '');
  return `<div class="pt${shown === 'no data' ? ' bad' : ''}"><span class="l" title="${esc(title)}">Plant enable${tag}</span>` +
    `<span class="v num">${why ? `<small>${esc(why)}</small> ` : ''}${shown}</span></div>`;
}

function hhw(v: (k: string) => number | undefined) {
  const s = st!;
  const mode = val('hp-1/operating-mode')?.value, speed = v('hp-1/compressor-speed') ?? 0;
  const code = val('hp-1/alarm-code')?.value as number | undefined;
  const stTxt = $('s-state') as unknown as SVGTextElement;
  stTxt.textContent = typeof mode === 'number' ? HP_MODE[mode] ?? `MODE ${mode}` : '–';
  // keep long states (START DELAY, LOCKED OUT) inside the unit's box: 100 units from x=150 to its edge at 260
  stTxt.removeAttribute('textLength');
  if (stTxt.getComputedTextLength() > 100) { stTxt.setAttribute('textLength', '100'); stTxt.setAttribute('lengthAdjust', 'spacingAndGlyphs'); }
  $('s-alarm').textContent = code ? `alarm ${code}: ${HP_ALARM[code] ?? 'see the unit'}` : '';
  $('s-speed').textContent = `${num(speed, 0)} %`;
  $('s-power').textContent = `${num(v('hp-1/power'), 2)} kW`;
  $('s-lwt').textContent = `${num(v('hp-1/leaving-water-temp'))} °C`;
  $('s-ewt').textContent = `${num(v('hp-1/entering-water-temp'))} °C`;
  $('s-sp').textContent = `setpoint ${num(v('hp-1/supply-temp-setpoint'))} °C`;
  $('s-heat').textContent = `heat ${num(v('hp-1/heat-output'))} kW`;
  $('s-oat').textContent = `outside ${num(v('hp-1/outdoor-air-temp'))} °C`;
  $('s-pump').textContent = pumpState();
  const man = manPaths();
  const meas: Row[] = [
    { p: 'hp-1/leaving-water-temp', l: 'Supply water', lo: 20, hi: 70, sp: 'hp-1/supply-temp-setpoint', band: 3 },
    { p: 'hp-1/entering-water-temp', l: 'Return water', lo: 20, hi: 70 },
    { p: 'hp-1/heat-output', l: 'Heat out', lo: 0, hi: 40 },
    { p: 'hp-1/power', l: 'Electricity in', lo: 0, hi: 30, d: 2 },
    { p: 'hp-1/cop', l: 'Efficiency (COP)', lo: 0, hi: 7, n: [2.5, 7], d: 2, u: '' },
    { p: 'hw-reset-1/setpoint', l: 'Reset target (trim and respond)', lo: 20, hi: 70 },
    { p: 'hp-1/max-supply-temp', l: 'Hottest water it can make', lo: 20, hi: 70 },
    { p: 'hp-1/starts-last-hour', l: 'Compressor starts, last hour', lo: 0, hi: 10, n: [0, 6], d: 0, u: '' },
    { p: 'hp-1/run-hours', l: 'Compressor run hours', d: 0 },
    { p: 'reheat-1/valve', l: 'AHU-1 reheat valve', d: 0 },
    { p: 'reheat-1/hw-reset-requests', l: 'Requests for hotter water', d: 0, u: '' },
    { p: 'reheat-1/hw-plant-requests', l: 'Requests for the plant', d: 0, u: '' },
  ];
  $('meas').innerHTML = plantRow(man) + meas.map(r => row(r, man)).join('');
  // command
  const cmd = s.command?.command, slots = s.command?.slots ?? [];
  const win = cmd?.priority ?? 0, held = slots.find(x => x.priority === win);
  $('sp').textContent = cmd ? num(cmd.value) : num(s.command?.value);
  $('sp-from').textContent = win ? `°C, priority ${win} wins` : '°C, no command (the unit\'s own value)';
  const over = s.override;
  if (sample) {
    const tag = '';     // the status bar already says it is sample data
    $('v-overview').querySelector('.lede')!.innerHTML = `${tag}Every system the gateway reads. <span class="tag">OVR</span> marks a point held by an operator override.`;
    $('v-hhw').querySelector('.lede')!.textContent = `${tag}Air-to-water, 40 kW · Modbus TCP through the QNX gateway · plant enable with an outdoor-air lockout and supply water reset by trim and respond (ASHRAE Guideline 36)`;
    $('v-hhw').querySelector('footer')!.textContent = 'Sample data (60 °C priority-8 override vs 41.5 °C automatic reset). Overrides: BACnet writes at priority 8 to the gateway (device 2600); its own controls write at 16.';
  }
  if (over && held) {
    const due = isDue(s, held), reg = s.overrides.find(o => o.path === 'hp-1/supply-temp-setpoint' && o.priority === held.priority);
    $('state').className = due ? 'over due' : 'over';
    $('state-tag').innerHTML = MAN + (due ? ' ' + DUE : '');
    $('state-head').textContent = `Overridden at priority ${win} · held ${ago(Date.parse(s.now) - over.start)}`;
    $('state-sub').textContent = `${reg?.by ? reg.by + ' (' + who(held) + ')' : who(held)} holds ${num(held.value)} °C` +
      `${reg?.reason ? ': ' + reg.reason : ''}; the automatic reset at 16 would give ${num(v('hw-reset-1/setpoint'))} °C and waits.` +
      (held.expires ? (due ? ` Its review is overdue by ${ago(Date.parse(s.now) - Date.parse(held.expires))}: keep it with a ` +
        'justification, or release it.' : ` Its review is due in ${left(s, held)}.`) : '');
    const imp = $('impact');
    const b = over.baseline, n = over.now, price = v('grid/sa1-price');
    imp.hidden = false;
    if (b && n && n.minutes >= 3) {
      const extra = n.power - b.power, pct = extra / b.power * 100;
      const perDay = typeof price === 'number' ? Math.max(0, extra) * 24 * price / 1000 : null;
      const month = Math.max(0, extra) * 24 * 30;
      const cop = (c: number | null) => c ? num(c, 1) : '–';
      imp.title = `Averages of the unit's power and heat readings: the ${n.minutes} min of the override against the ` +
        `${b.minutes} min of automatic control before it.`;
      imp.innerHTML =
        `<div><small>Extra electricity (${n.minutes} vs ${b.minutes} min)</small><b class="num">${extra >= 0 ? '+' : ''}${num(extra, 2)} kW</b> ` +
        (b.power >= 0.5 ? `<span class="num">(${pct >= 0 ? '+' : ''}${num(pct, 0)} %)</span>` : '') + '</div>' +
        `<div><small>Average COP</small><b class="num">${cop(b.cop)} → ${cop(n.cop)}</b></div>` +
        (over.settled
          ? `<div><small>If it stays for a month</small><b class="num">${num(month, 0)} kWh</b>` +
            `${perDay !== null ? ` <span class="num">≈ $${num(perDay * 30, 0)}</span>` : ''}</div>`
          : `<div><small>If it stays for a month</small>after the tank warm-up</div>`);
    } else {
      imp.innerHTML = `<div style="grid-column:1/-1"><small>Extra electricity</small>${b ? 'measuring: needs 3 minutes of the ' +
        'override' : 'needs an hour of automatic control before the override to compare against (the unit cycles about hourly)'}</div>`;
    }
  } else {
    $('state').className = '';
    $('state-tag').innerHTML = win === 16 ? AUTO : '';
    $('impact').hidden = true;
    $('state-head').textContent = win === 16 ? 'Automatic: trim and respond (Guideline 36)' : win ? `Priority ${win}` : 'No command';
    $('state-sub').textContent = held ? `${who(held)} writes ${num(held.value)} °C${held.since ? ', ' + ago(Date.parse(s.now) - Date.parse(held.since)) + ' ago' : ''}` : '';
  }
  // priority array: all 16 levels; unnamed empty levels fold into one row ("9–15") so the held ones stand out
  let rows = '', gap: number[] = [];
  const flush = () => {
    if (gap.length) rows += `<tr class="empty"><td>${gap.length > 1 ? `${gap[0]}–${gap[gap.length - 1]}` : gap[0]}</td>` +
      `<td class="w">empty</td><td class="v">–</td></tr>`;
    gap = [];
  };
  for (let p = 1; p <= 16; p++) {
    const x = slots.find(y => y.priority === p);
    const label = LEVELS[p] ?? '';
    if (!x) { gap.push(p); continue; }
    flush();
    const since = (x.since ? `since ${new Date(x.since).toLocaleTimeString()}` : '') +
      (x.expires ? ` · ${review(s, x)}` : '');
    rows += `<tr class="held${p === win ? ' win' : ''}"><td>${p}</td><td class="w">${p <= 8 ? MAN + ' ' : ''}${p <= 8 && isDue(s, x) ? DUE + ' ' : ''}${esc(who(x))}` +
      `<small>${label}${label && since ? ' · ' : ''}${since}</small></td><td class="v num">${num(x.value)} °C</td></tr>`;
  }
  flush();
  $('pa').innerHTML = rows;
  const mine = slots.some(x => x.priority === s.operatorPriority);
  ($('btn-rel') as HTMLButtonElement).disabled = busy || !mine;
  ($('btn-over') as HTMLButtonElement).disabled = busy;
  ($('btn-renew') as HTMLButtonElement).disabled = busy || !mine;
  chart();
}

function alarmsView() {
  const s = st!, list = s.alarms ?? [];
  const unack = list.filter(a => !a.acked);
  $('al-count').textContent = String(list.length);
  $('al-count').className = `count num${unack.length ? ' alm-on' : ''}`;
  const top = [...unack].sort((a, b) => a.priority - b.priority || (a.since < b.since ? 1 : -1))[0];
  const banner = $('al-banner');
  banner.hidden = !top;
  if (top) banner.innerHTML = `${almIcon(top.priority, true)}<span>${esc(top.equipment)}: ${esc(top.name)}${top.active ? '' : ' (cleared)'}</span>` +
    (unack.length > 1 ? `<small>+${unack.length - 1}</small>` : '');
  $('al').innerHTML = list.length ? list.map(a => {
    const state = a.active ? (a.acked ? 'ACTIVE, ACKNOWLEDGED' : 'ACTIVE, NOT ACKNOWLEDGED') : 'CLEARED, NOT ACKNOWLEDGED';
    return `<tr><td>${almIcon(a.priority, !a.acked)}</td><td class="num">${new Date(a.since).toLocaleTimeString()}</td>` +
      `<td>${esc(a.equipment)}</td><td><b>${esc(a.name)}</b><br><small>priority ${a.priority} (${PRIO_NAME[a.priority] ?? ''})</small></td>` +
      `<td>${esc(a.text) || '–'}</td><td class="alm-state">${state}</td>` +
      `<td>${a.acked ? '' : `<button class="btn small" data-ack="${esc(a.path)}">Acknowledge</button> `}` +
      `<button class="btn small" data-shelve="${esc(a.path)}">Shelve</button></td></tr>`;
  }).join('') : '<tr><td colspan="7">No alarms.</td></tr>';
  ($('btn-ackall') as HTMLButtonElement).disabled = !unack.length || busy;
  const sh = s.shelved ?? [];
  $('sh-count').textContent = String(sh.length);
  $('sh').innerHTML = sh.length ? sh.map(x => {
    const a = x.alarm;
    const state = !a ? 'CLEARED' : a.active ? 'ACTIVE' : 'CLEARED, NOT ACKNOWLEDGED';
    return `<tr><td>${a ? almIcon(a.priority) : ''}</td><td>${a ? `${esc(a.equipment)}: <b>${esc(a.name)}</b>` : esc(x.id)}</td>` +
      `<td class="alm-state">${state}</td><td>${esc(x.by)}<br><small class="num">${new Date(x.at).toLocaleString()}</small></td>` +
      `<td>${esc(x.reason)}</td><td class="num">in ${ago(Date.parse(x.until) - Date.parse(s.now))}</td>` +
      `<td><button class="btn small" data-unshelve="${esc(x.id)}">Return now</button></td></tr>`;
  }).join('') : '<tr><td colspan="7">Nothing shelved.</td></tr>';
}

function lists() {
  const s = st!, ovs = s.overrides ?? [];
  // overdue first, then oldest first
  const sorted = [...ovs].sort((a, b) => Number(isDue(s, b)) - Number(isDue(s, a)) || Date.parse(a.since ?? '0') - Date.parse(b.since ?? '0'));
  $('ov').innerHTML = sorted.length ? sorted.map(o => {
    const due = isDue(s, o), note = o.notes?.[o.notes.length - 1];
    const set = o.set ?? o.since;
    return `<tr${due ? ' class="due"' : ''}><td>${MAN} <b>${esc(o.name)}</b><br><small class="num">${esc(o.path)} · priority ${o.priority}</small></td>` +
      `<td class="num"><b>${fmtv(o.value, o.units === 'degrees-celsius' ? '°C' : '')}</b></td>` +
      `<td>${esc(o.by ?? who(o))}${o.by ? `<br><small>${esc(who(o))}</small>` : ''}</td>` +
      `<td class="num">${set ? ago(Date.parse(s.now) - Date.parse(set)) + ' ago' : '–'}</td>` +
      `<td class="num lease">${due ? DUE + '<br>' : ''}${esc(review(s, o))}${o.autoRelease ? '<br><small>the gateway releases it when overdue</small>' : ''}</td>` +
      `<td>${esc(o.reason ?? '') || '<i>no reason recorded (set from another tool)</i>'}` +
      `${note ? `<br><small>kept: ${esc(note.text)} (${esc(note.by)}, ${new Date(note.t).toLocaleString()})</small>` : ''}</td>` +
      `<td>${o.mine ? `<button class="btn small" data-renew="${esc(o.path)}">Keep</button> <button class="btn small" data-release="${esc(o.path)}">Release</button>` : ''}</td></tr>`;
  }).join('') : '<tr><td colspan="7">No manual overrides: every point is under automatic control.</td></tr>';
  const KIND: Record<string, string> = { set: 'Override set', renewed: 'Override kept (justified)', changed: 'Override changed',
    overdue: 'Override OVERDUE for review', released: 'Released', expired: 'Released by the gateway: overdue (auto-release point)',
    alarm: 'Alarm', acked: 'Alarm acknowledged', cleared: 'Alarm cleared', shelved: 'Alarm shelved',
    unshelved: 'Alarm returned from the shelf' };
  $('ev').innerHTML = (s.events ?? []).slice(0, 14).map(e => `<tr><td class="num">${new Date(e.t).toLocaleTimeString()}</td>` +
    `<td>${e.kind === 'alarm' ? almIcon(e.priority) + ' ' : ''}${['expired', 'alarm', 'overdue'].includes(e.kind) ? '<b>' : ''}${KIND[e.kind] ?? esc(e.kind)}${['expired', 'alarm', 'overdue'].includes(e.kind) ? '</b>' : ''} (priority ${e.priority})</td>` +
    `<td>${esc(e.name)}</td><td class="num">${fmtv(e.value)}</td><td>${esc(e.kind === 'expired' ? 'gateway; held by ' + (e.heldBy ?? '').replace(/ \(through.*\)/, '') : who(e as unknown as Slot))}</td>` +
    `<td>${esc(e.reason ?? '')}</td></tr>`).join('') || '<tr><td colspan="6">No events since this workstation started.</td></tr>';
}

function chart() {
  const svg = $('ch'), now = Date.parse(st!.now), h = st!.history.filter(x => x[0] > now - 3600e3);
  // the legend lists only what the chart draws: the dashed baseline while an override is held, the band when one was
  $('lg-base').hidden = !st!.override?.baseline;
  $('lg-ovr').hidden = !h.some(x => x[5] > 0 && x[5] < 16);
  if (h.length < 2) { svg.innerHTML = ''; return; }
  const t0 = now - 3600e3, t1 = now;
  const ps = h.map(x => x[1]).filter((y): y is number => typeof y === 'number');
  const hi = Math.max(1, ...ps) * 1.2;
  const X = (t: number) => (t - t0) / (t1 - t0) * 1000, Y = (y: number) => 104 - y / hi * 90;
  let out = '';
  // override bands: runs of samples whose winning priority is above 16
  let start: number | null = null;
  const band = (a: number, b: number) => `<rect x="${X(a)}" y="0" width="${X(b) - X(a)}" height="104" fill="var(--man-bg)"/>`;
  for (const x of h) {
    if (x[5] > 0 && x[5] < 16) { if (start === null) start = x[0]; }
    else if (start !== null) { out += band(start, x[0]); start = null; }
  }
  if (start !== null) out += band(start, t1);
  for (let k = 0; k <= 2; k++) {
    const y = hi * k / 2;
    out += `<line x1="0" x2="1000" y1="${Y(y)}" y2="${Y(y)}" stroke="var(--line)"/>` +
      `<text x="4" y="${Y(y) - 3}" font-size="11" fill="var(--muted)">${y.toFixed(1)} kW</text>`;
  }
  const b = st!.override?.baseline;
  if (b) out += `<line x1="0" x2="1000" y1="${Y(b.power)}" y2="${Y(b.power)}" stroke="var(--muted)" stroke-dasharray="6 5"/>`;
  const pts = h.filter(x => typeof x[1] === 'number').map(x => `${X(x[0]).toFixed(1)},${Y(x[1]!).toFixed(1)}`).join(' ');
  out += `<polyline points="${pts}" fill="none" stroke="var(--ink)" stroke-width="2" vector-effect="non-scaling-stroke"/>`;
  svg.innerHTML = out;
}

// ---- displays: #overview (level 1), #hhw (level 2), #overrides, #events; the address keeps the display on reload
const VIEWS = ['overview', 'alarms', 'hhw', 'overrides', 'events'];
function route() {
  const want = location.hash.slice(1), view = VIEWS.includes(want) ? want : 'overview';
  for (const x of VIEWS) ($(`v-${x}`) as HTMLElement).hidden = x !== view;
  for (const a of document.querySelectorAll<HTMLAnchorElement>('nav a[data-view]')) {
    if (a.dataset.view === view) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current');
  }
  const name = document.querySelector(`nav a[data-view="${view}"]`)?.firstChild?.textContent?.trim();
  document.title = `${name} · Plant operator`;
}
window.addEventListener('hashchange', route);
route();

async function refresh() {
  if (sample) {
    if (!st) st = makeSampleState();
    else { st.now = new Date().toISOString(); sampleHistory(); }
    render();
    return;
  }
  try {
    const r = await fetch('ops/state', { cache: 'no-store' });
    st = await r.json();
  } catch (e) {
    st = st ? { ...st, error: String(e) } : { now: new Date().toISOString(), error: 'ops backend not reachable', operatorPriority: 8, values: {}, all: {}, command: null, override: null, history: [], overrides: [], events: [], alarms: [] };
  }
  render();
}

function say(text: string) {
  $('msg').textContent = text;
  $('ov-msg').textContent = text;
}

async function act(path: string, body?: Record<string, unknown>) {
  busy = true; render();
  const ackOnly = path.endsWith('ack') || path.endsWith('shelve');
  if (!ackOnly) say(path.endsWith('release') ? 'Releasing priority 8…' : path.endsWith('renew') ? 'Keeping it…' : 'Writing priority 8…');
  try {
    if (sample) {
      sampleAction(path, body);
    } else {
      const r = await fetch(path, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body ?? {}) });
      const j = await r.json();
      if (!r.ok) throw new Error(j.error ?? r.status);
      st = j;
    }
    if (!ackOnly) say(path.endsWith('release') ? 'Released: the next priority down takes over.' :
      path.endsWith('renew') ? 'Kept: the justification is in the override register and its review starts over.' :
      'Written over BACnet at priority 8 and entered in the override register. When its review falls due the gateway ' +
      'marks it overdue and raises an alarm until someone keeps it with a justification or releases it.');
    if (path.endsWith('unshelve')) $('al-msg').textContent = 'Returned to the alarm list.';
    else if (path.endsWith('shelve')) $('al-msg').textContent = 'Shelved: it is tracked and comes back when the time is up.';
  } catch (e) {
    say(`Not done: ${e instanceof Error ? e.message : e}`);
    if (ackOnly) $('al-msg').textContent = `Not done: ${e instanceof Error ? e.message : e}`;
  }
  busy = false; render();
}

$('btn-over').addEventListener('click', () => {
  const reason = ($('reason') as HTMLInputElement).value.trim();
  if (!reason) { say('Give a reason: it goes into the override register with the override.'); return; }
  act('ops/override', { value: Number(($('val') as HTMLInputElement).value), reason, by: opName() });
});
// keeping an override needs a justification ("released or justified"): the heating display's reason field, or the
// register's justification field
function keep(path: string | undefined, field: string) {
  const reason = ($(field) as HTMLInputElement).value.trim();
  if (!reason) { say('Give a justification to keep the override (e.g. the work order it waits for).'); return; }
  act('ops/renew', { ...(path ? { path } : {}), reason, by: opName() });
}
$('btn-renew').addEventListener('click', () => keep(undefined, 'reason'));
$('btn-rel').addEventListener('click', () => act('ops/release', { by: opName() }));
$('btn-ackall').addEventListener('click', () => act('ops/ack', { by: opName() }));
$('al').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.ack) act('ops/ack', { path: b.dataset.ack, by: opName() });
  if (b?.dataset.shelve) {
    const reason = ($('sh-reason') as HTMLInputElement).value.trim();
    if (!reason) { $('al-msg').textContent = 'Give a reason to shelve the alarm (e.g. the work order that fixes it).'; return; }
    act('ops/shelve', { path: b.dataset.shelve, reason, minutes: Number(($('sh-min') as HTMLSelectElement).value), by: opName() });
  }
});
$('sh').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.unshelve) act('ops/unshelve', { path: b.dataset.unshelve, by: opName() });
});
$('ov').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.renew) keep(b.dataset.renew, 'ov-note');
  if (b?.dataset.release) act('ops/release', { path: b.dataset.release, by: opName() });
});
// the operator's name stays on this workstation until changed
const nameField = $('op-name') as HTMLInputElement;
// the sample's operator is the one named in its override register, unless this browser has saved a name
nameField.value = localStorage.getItem('op-name') ?? (sample ? 'J. Tan (FM day shift)' : '');
nameField.addEventListener('change', () => localStorage.setItem('op-name', nameField.value.trim()));
const tick = () => {
  $('clock').textContent = new Date().toLocaleString(undefined, { weekday: 'short', day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit' });
};
tick();
setInterval(tick, 15000);
if (sample) ($('twin-link') as HTMLAnchorElement).href = './?sample';
refresh();
setInterval(refresh, 3000);
document.querySelector('.alm-key')!.innerHTML = `${almIcon(1)}high ${almIcon(2)}medium ${almIcon(3)}low.`;
