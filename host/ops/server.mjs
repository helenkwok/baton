// Operator workstation backend for the twin's operator screen (host/twin/operator.html). Node 22, no dependencies.
//   GET  /ops/state                       every point's value and the heat pump's (usdd), its setpoint's priority array with who wrote each
//                                         slot, when, and when its review is due (askd), the override being held and its
//                                         extra power against automatic control just before it; the override register
//                                         (every manual override in the plant, with reason, who set it and its review);
//                                         the event log
//   POST /ops/override {path?, value, reason, by?}   BACnet WriteProperty at priority 8 (manual operator); a reason is
//                                         required and goes into the override register with who set it
//   POST /ops/renew    {path?, reason, by?}   keep it: write the same value again at 8, so its review starts over; a
//                                         justification is required and kept in the register ("released or justified")
//   POST /ops/release  {path?, by?}       WriteProperty NULL at 8: hands the point back
//   POST /ops/ack      {path?, by?}       acknowledge one alarm, or every one shown (ISA-18.2 states, below)
//   POST /ops/shelve   {path, reason, minutes, by?}   shelve a nuisance alarm with a reason, for at most 12 h
//   POST /ops/unshelve {path, by?}        return a shelved alarm to the list before its time is up
// Override review: the gateway (bmsd -L) marks an override OVERDUE when nobody has renewed it by its review time. It
// is not dropped (a pump may be held off for a reason); this server raises an "override overdue" alarm that stays
// until the override is justified (renew) or released. Only points pointgen lists in override-release.conf (RELEASE)
// are handed back by the gateway itself. The register is kept in REGISTER (default: beside EVENTS), so reasons
// survive a restart of this server.
// path defaults to the heat pump's supply-water setpoint. Reads: usdd (:8098/values.json) and askd (TCP 8097); both
// answer only this host. Writes: BACnet/IP to the gateway's BACnet server from UDP 47809 (Home Assistant holds
// 47808 here), so bmsd records the writer as "bacnet <this host>:47809". Objects: bacnet-objects.conf (pointgen).
// Alarms (alarms.mjs): the rules pointgen writes (<site>-alarms.json, ALARMS: states, analog limits, proof of run,
// loss of communication), checked against every poll. The shelf is kept in SHELF (default: beside EVENTS).
// usage: GATEWAY=192.168.1.26 PORT=8091 OBJECTS=bacnet-objects.conf ALARMS=demo-plant-alarms.json node server.mjs
// SPDX-License-Identifier: Apache-2.0
import { createServer } from 'node:http';
import { createSocket } from 'node:dgram';
import { connect } from 'node:net';
import { readFileSync, appendFileSync, writeFileSync, renameSync, existsSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { createAlarms } from './alarms.mjs';

const GW = process.env.GATEWAY ?? '192.0.2.26';
const PORT = Number(process.env.PORT ?? 8091);
const BACNET_LOCAL = Number(process.env.BACNET_LOCAL_PORT ?? 47809);
const EVENTS_FILE = process.env.EVENTS ?? '';           // optional: append each event as a JSON line
const REGISTER_FILE = process.env.REGISTER ?? (EVENTS_FILE ? join(dirname(EVENTS_FILE), 'override-register.json') : '');
const RELEASE_FILE = process.env.RELEASE ?? 'override-release.conf';
const SHELF_FILE = process.env.SHELF ?? (EVENTS_FILE ? join(dirname(EVENTS_FILE), 'alarm-shelf.json') : '');
// points whose overdue overrides the gateway releases itself (pointgen, bmsd -A)
const AUTO_RELEASE = new Set(existsSync(RELEASE_FILE)
  ? readFileSync(RELEASE_FILE, 'utf8').split('\n').map(l => l.trim()).filter(l => l && !l.startsWith('#')) : []);
const OPERATOR_PRIORITY = 8;
const ANON = 'operator at this workstation';
const HP = 'hp-1/supply-temp-setpoint';
const TYPES = { 'analog-value': 2, 'binary-value': 5 };
// commandable objects of the gateway's BACnet server: "<type>\t<instance>\t<path>\t<units>\tyes\t<name>"
const OBJECTS = new Map();
for (const line of readFileSync(process.env.OBJECTS ?? 'bacnet-objects.conf', 'utf8').split('\n')) {
  const c = line.split('\t');
  if (c.length >= 6 && c[4] === 'yes' && TYPES[c[0]] !== undefined)
    OBJECTS.set(c[2], { type: TYPES[c[0]], instance: Number(c[1]), bool: c[0] === 'binary-value', units: c[3], name: c[5] });
}
const LIVE = ['hp-1/leaving-water-temp', 'hp-1/entering-water-temp', 'hp-1/outdoor-air-temp', 'hp-1/compressor-speed',
  'hp-1/heat-output', 'hp-1/power', 'hp-1/cop', 'hp-1/running', HP, 'hw-reset-1/setpoint', 'hw-reset-1/enable',
  'grid/sa1-price'];

// ---- reads ----
async function usdd() {
  const r = await fetch(`http://${GW}:8098/values.json`, { signal: AbortSignal.timeout(4000) });
  if (!r.ok) throw new Error(`usdd ${r.status}`);
  const j = await r.json(), out = {};
  for (const prim of Object.values(j)) for (const [k, v] of Object.entries(prim.points ?? {})) out[k] = { ...v, equipment: prim.display };
  return out;
}

function askd(request) {
  return new Promise((resolve, reject) => {
    const s = connect(8097, GW);
    let buf = '';
    s.setTimeout(6000, () => { s.destroy(); reject(new Error('askd timeout')); });
    s.on('connect', () => s.end(request + '\n'));
    s.on('data', d => { buf += d; });
    s.on('end', () => { try { resolve(JSON.parse(buf)); } catch (e) { reject(e); } });
    s.on('error', reject);
  });
}

// ---- BACnet/IP WriteProperty (ASHRAE 135 clause 15.9), confirmed, to the gateway's device ----
const sock = createSocket('udp4');
sock.bind(BACNET_LOCAL);
let invoke = 0;
const pending = new Map();
sock.on('message', m => {
  if (m.length < 9 || m[0] !== 0x81) return;               // BVLC, then NPDU (2 octets from a local device), APDU
  const apdu = m.subarray(6), kind = apdu[0] >> 4, p = pending.get(apdu[1]);
  if (!p) return;
  pending.delete(apdu[1]);
  if (kind === 2) p.resolve();                             // Simple-ACK
  else p.reject(new Error(kind === 5 ? `BACnet error (class ${apdu[4]}, code ${apdu[6]})` : `BACnet PDU type ${kind}`));
});

function writeProperty(obj, value, priority) {
  const id = (invoke = (invoke + 1) & 0xff), oid = Buffer.alloc(4);
  oid.writeUInt32BE(((obj.type & 0x3ff) << 22) | (obj.instance & 0x3fffff));
  let val;
  if (value === null) val = Buffer.from([0x00]);                                   // NULL: relinquish
  else if (obj.bool) val = Buffer.from([0x91, value ? 1 : 0]);                     // ENUMERATED active/inactive
  else { val = Buffer.alloc(5); val[0] = 0x44; val.writeFloatBE(value, 1); }       // REAL
  const apdu = Buffer.concat([Buffer.from([0x00, 0x05, id, 0x0f, 0x0c]), oid, Buffer.from([0x19, 0x55, 0x3e]), val,
    Buffer.from([0x3f, 0x49, priority])]);
  const len = 6 + apdu.length;
  const pkt = Buffer.concat([Buffer.from([0x81, 0x0a, len >> 8, len & 0xff, 0x01, 0x04]), apdu]);
  return new Promise((resolve, reject) => {
    const t = setTimeout(() => { pending.delete(id); reject(new Error('no BACnet reply in 3 s')); }, 3000);
    pending.set(id, { resolve: () => { clearTimeout(t); resolve(); }, reject: e => { clearTimeout(t); reject(e); } });
    sock.send(pkt, 47808, GW, e => { if (e) { clearTimeout(t); pending.delete(id); reject(e); } });
  });
}

// ---- state: the heat pump's history, every commandable point's slots, the event log ----
const hist = [];                   // {t, power, cop, lwt, sp, prio}, every 5 s, two hours
let override = null;               // the heat pump setpoint's override: {start, priority, baseline, kwhExtra}
let last = { values: {}, command: null, error: null };
const slotsByPath = new Map();     // path -> slots[] (askd)
// the override register: `${path}@${priority}` -> {reason, by, set, notes: [{t, by, text}]} (notes: justifications)
const register = new Map();
if (REGISTER_FILE && existsSync(REGISTER_FILE))
  try { for (const [k, v] of Object.entries(JSON.parse(readFileSync(REGISTER_FILE, 'utf8')))) register.set(k, v); } catch { /* start empty */ }
function saveRegister() {
  if (!REGISTER_FILE) return;
  try {
    writeFileSync(REGISTER_FILE + '.tmp', JSON.stringify(Object.fromEntries(register), null, 1));
    renameSync(REGISTER_FILE + '.tmp', REGISTER_FILE);
  } catch { /* the register still holds it in memory */ }
}
const reasonOf = key => register.get(key)?.reason ?? null;
// a slot is overdue once its review time has passed (askd marks it; an older askd gives only the time)
const overdue = (slot, now = Date.now()) => !!slot && (slot.overdue === true || (!!slot.expires && Date.parse(slot.expires) <= now));
const events = [];                 // newest last; {t, kind, path, name, priority, value, writer, reason}

function event(e) {
  events.push({ t: new Date().toISOString(), ...e });
  while (events.length > 200) events.shift();
  if (EVENTS_FILE) try { appendFileSync(EVENTS_FILE, JSON.stringify(events[events.length - 1]) + '\n'); } catch { /* */ }
}
// ---- alarms (ANSI/ISA-18.2, alarms.mjs): states, analog limits, proof of run, loss of communication; shelving
const RULES = JSON.parse(readFileSync(process.env.ALARMS ?? 'demo-plant-alarms.json', 'utf8'));
const HP_ALARM = { 11: 'high refrigerant pressure', 21: 'outdoor air below -20 °C', 31: 'water flow switch open',
  90: 'three trips in an hour: locked out (cycle the run command)' };
// the heat pump's trip carries its alarm code
function hpText(path, values) {
  if (path !== 'hp-1/fault') return '';
  const code = values['hp-1/alarm-code']?.value;
  return code ? `tripped, alarm ${code}: ${HP_ALARM[code] ?? 'see the unit'}` : 'tripped';
}
const engine = createAlarms(RULES, { event, hpText });
const alarms = engine.map;         // id -> alarm (the override register's overdue alarms are kept here too)
if (SHELF_FILE && existsSync(SHELF_FILE))
  try { engine.loadShelf(JSON.parse(readFileSync(SHELF_FILE, 'utf8'))); } catch { /* start with an empty shelf */ }
function saveShelf() {
  if (!SHELF_FILE) return;
  try {
    writeFileSync(SHELF_FILE + '.tmp', JSON.stringify(engine.saveShelf(), null, 1));
    renameSync(SHELF_FILE + '.tmp', SHELF_FILE);
  } catch { /* the shelf still holds it in memory */ }
}
let shelfCount = engine.shelved().length;
function checkAlarms(values) {
  engine.check(values);
  if (engine.shelved().length !== shelfCount) { shelfCount = engine.shelved().length; saveShelf(); }   // time up
}
const ack = (path, by = ANON) => engine.ack(path, by);

const integ = { e: 0, q: 0 };       // kWh of electricity and heat integrated from the 5 s readings since start
const BASELINE_MS = 60 * 60e3;      // automatic operation before an override to compare against
// average electric kW and COP between two counter readings {t, e (kWh electricity), q (kWh heat)}
function rate(a, b) {
  const h = (b.t - a.t) / 3600e3, de = b.e - a.e, dq = b.q - a.q;
  return h > 0 && de >= 0 ? { power: de / h, cop: de > 0.005 && typeof dq === 'number' ? dq / de : null,
    minutes: Math.round(h * 60) } : null;
}
// the same over a run of history samples (at least 55 minutes of them), or null
function span(xs) {
  if (xs.length < 2 || xs[xs.length - 1].t - xs[0].t < 55 * 60e3) return null;      // the unit cycles about hourly: a whole cycle
  return rate(xs[0], xs[xs.length - 1]);
}

// compare a point's manual slots (1..8) with the last poll: set, renewed, overdue, released, or released by the
// gateway (auto-release points only: every other overdue override stays until someone acts on it)
function diff(path, before, after) {
  const name = OBJECTS.get(path)?.name ?? path, now = Date.now();
  for (const s of after.filter(x => x.priority <= 8)) {
    const b = before?.find(x => x.priority === s.priority), key = `${path}@${s.priority}`;
    if (!before) continue;                                       // first poll: state, not events
    if (!b) event({ kind: 'set', path, name, priority: s.priority, value: s.value, writer: s.writer, reason: reasonOf(key) });
    else if (b.since !== s.since) event({ kind: b.value === s.value ? 'renewed' : 'changed', path, name,
      priority: s.priority, value: s.value, writer: s.writer, reason: reasonOf(key) });
    else if (overdue(s, now) && !overdue(b, now - 15e3)) event({ kind: 'overdue', path, name, priority: s.priority,
      value: s.value, writer: s.writer, since: s.since, reason: reasonOf(key) });
  }
  for (const b of (before ?? []).filter(x => x.priority <= 8)) {
    if (after.some(x => x.priority === b.priority)) continue;
    const key = `${path}@${b.priority}`, auto = AUTO_RELEASE.has(path) && overdue(b, now + 6000);
    event({ kind: auto ? 'expired' : 'released', path, name, priority: b.priority, value: b.value,
      writer: auto ? 'the gateway (overdue on an auto-release point)' : releasedBy.get(key) ?? 'another writer',
      heldBy: b.writer, since: b.since, reason: reasonOf(key) });
    releasedBy.delete(key);
    if (register.delete(key)) saveRegister();
  }
  overdueAlarms(path, name, after);
}
const releasedBy = new Map();      // key -> who released it here (a release by another BACnet client is not seen)

// escalation: an overdue override is an alarm (low priority, ISA-18.2 states) until it is justified or released
function overdueAlarms(path, name, slots) {
  const now = Date.now(), iso = new Date(now).toISOString();
  for (const s of slots.filter(x => x.priority <= 8)) {
    const id = `override:${path}@${s.priority}`, a = alarms.get(id), reg = register.get(`${path}@${s.priority}`);
    const held = s.since ? (now - Date.parse(s.since)) / 3600e3 : null;
    const dur = held === null ? '' : held < 48 ? ` for ${Math.floor(held)} h` : ` for ${Math.floor(held / 24)} days`;
    const text = `${s.value} at priority ${s.priority}, held by ${reg?.by ?? s.writer}${dur}` +
      `${reg?.reason ? ` (${reg.reason})` : ''}; justify it to keep it, or release it`;
    if (overdue(s, now) && !a?.active) {
      alarms.set(id, { path: id, name: `Override overdue: ${name}`, equipment: 'Override register', priority: 3,
        active: true, acked: false, since: s.expires ?? iso, cleared: null, value: s.value, text });
      event({ kind: 'alarm', path: id, name: `Override overdue: ${name}`, priority: 3, value: s.value,
        writer: 'Override register', reason: text, alarm: true });
    } else if (overdue(s, now) && a) a.text = text;
  }
  for (const [id, a] of alarms) {
    if (!id.startsWith(`override:${path}@`) || !a.active) continue;
    const s = slots.find(x => `override:${path}@${x.priority}` === id);
    if (s && overdue(s, now)) continue;
    a.active = false; a.cleared = iso;
    event({ kind: 'cleared', path: id, name: a.name, priority: a.priority, value: s?.value ?? null,
      writer: 'Override register', reason: s ? 'justified: review starts over' : 'released', alarm: true });
    if (a.acked) alarms.delete(id);
  }
}

async function pollPoint(path) {
  const ans = await askd(`call command_source ${path}`);
  const pt = (ans.points ?? []).find(p => p.path === path) ?? {};
  const slots = pt.slots ?? [];
  diff(path, slotsByPath.get(path), slots);
  slotsByPath.set(path, slots);
  return pt;
}

async function poll() {
  try {
    const [values, pt] = await Promise.all([usdd(), pollPoint(HP)]);
    const now = Date.now(), v = k => values[k]?.value, prio = pt.command?.priority ?? 0;
    // The unit cycles (minimum speed, buffer tank), so instantaneous power says little: compare averages, over the
    // automatic hour before the override and over the override so far. The averages come from electricity and heat
    // integrated here from the 5 s readings (the unit's own kWh counters reach us in 0.1 kWh steps: too coarse).
    const p = v('hp-1/power'), hq = v('hp-1/heat-output'), prev = hist[hist.length - 1];
    if (typeof p === 'number' && typeof hq === 'number') {
      const dh = prev ? Math.min(30e3, now - prev.t) / 3600e3 : 0;      // a gap longer than 30 s counts as 30 s
      integ.e += p * dh; integ.q += hq * dh;
    }
    const s = { t: now, power: p, cop: v('hp-1/cop'), lwt: v('hp-1/leaving-water-temp'), sp: v(HP), prio,
      e: integ.e, q: integ.q };
    if (prio > 0 && prio < 16) {
      if (!override || override.priority !== prio) {
        const before = hist.filter(h => h.t > now - BASELINE_MS && h.prio === 16 && typeof h.e === 'number');
        const slot = (pt.slots ?? []).find(x => x.priority === prio);
        override = { start: slot?.since ? Date.parse(slot.since) : now, priority: prio, kwhExtra: 0,
          from: typeof s.e === 'number' ? { t: now, e: s.e, q: s.q } : null, now: null,
          baseline: span(before) };
      } else if (override.from && typeof s.e === 'number') {
        override.now = rate(override.from, { t: now, e: s.e, q: s.q });
        // the buffer tank first has to be heated to the new value: until the water is there, the average is mostly
        // that one-off warm-up, so the screen shows no monthly projection yet
        const held = (pt.slots ?? []).find(x => x.priority === prio)?.value;
        if (!override.settledAt && typeof held === 'number' && typeof s.lwt === 'number' && Math.abs(s.lwt - held) < 1.5)
          override.settledAt = now;
        override.settled = !!override.settledAt;
        if (override.baseline) override.kwhExtra = Math.max(0, s.e - override.from.e - override.baseline.power * (now - override.from.t) / 3600e3);
      }
    } else override = null;
    hist.push(s);
    while (hist.length && hist[0].t < now - 2 * 3600e3) hist.shift();
    const live = {};
    for (const k of LIVE) if (values[k]) live[k] = values[k];
    // every point for the overview, without the control loops' own timing (kept off the operator screen)
    const all = Object.fromEntries(Object.entries(values).filter(([k]) => !k.endsWith('/latency')));
    last = { values: live, all, command: pt, error: null };
    checkAlarms(values);
  } catch (e) {
    last = { ...last, error: String(e.message ?? e) };
  }
}
// the other commandable points, one at a time (askd answers one request per connection)
let sweep = 0;
async function pollOthers() {
  const paths = [...OBJECTS.keys()].filter(p => p !== HP);
  for (const p of paths) { try { await pollPoint(p); } catch { /* keep the last answer */ } }
  sweep++;
}
setInterval(poll, 5000);
setInterval(pollOthers, 15000);
poll();
pollOthers();

function overrides() {
  const out = [];
  for (const [path, slots] of slotsByPath)
    for (const s of slots.filter(x => x.priority <= 8))
    {
      const reg = register.get(`${path}@${s.priority}`);
      out.push({ path, name: OBJECTS.get(path)?.name ?? path, units: OBJECTS.get(path)?.units ?? '', ...s,
        reason: reg?.reason ?? null, by: reg?.by ?? null, set: reg?.set ?? s.since ?? null, notes: reg?.notes ?? [],
        overdue: overdue(s), autoRelease: AUTO_RELEASE.has(path), mine: s.priority === OPERATOR_PRIORITY });
    }
  return out.sort((a, b) => Date.parse(a.since ?? 0) - Date.parse(b.since ?? 0));
}

function state() {
  return { now: new Date().toISOString(), point: { path: HP, ...OBJECTS.get(HP) }, operatorPriority: OPERATOR_PRIORITY,
    ...last, override, overrides: overrides(), events: events.slice(-80).reverse(), sweep,
    alarms: engine.list(), shelved: engine.shelved(),
    history: hist.map(h => [h.t, h.power, h.cop, h.lwt, h.sp, h.prio]) };
}

// ---- HTTP ----
function send(res, code, body) {
  res.writeHead(code, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
  res.end(JSON.stringify(body));
}
createServer(async (req, res) => {
  const url = new URL(req.url, 'http://x');
  try {
    if (req.method === 'GET' && url.pathname === '/ops/state') return send(res, 200, state());
    const op = url.pathname.match(/^\/ops\/(override|renew|release|ack|shelve|unshelve)$/)?.[1];
    if (req.method !== 'POST' || !op) return send(res, 404, { error: 'not found' });
    let body = '';
    for await (const c of req) { body += c; if (body.length > 2048) return send(res, 413, { error: 'too long' }); }
    const j = JSON.parse(body || '{}');
    const by = String(j.by ?? '').trim().slice(0, 40) || ANON, t = new Date().toISOString();
    if (op === 'ack') {
      const p = j.path;
      if (p !== undefined && (typeof p !== 'string' || !alarms.has(p))) return send(res, 400, { error: 'no such alarm' });
      ack(p, by);
      return send(res, 200, state());
    }
    if (op === 'shelve' || op === 'unshelve') {
      const p = j.path;
      if (typeof p !== 'string' || !alarms.has(p) && !engine.isShelved(p)) return send(res, 400, { error: 'no such alarm' });
      try {
        if (op === 'shelve') engine.shelve(p, { reason: String(j.reason ?? '').trim().slice(0, 160), minutes: j.minutes, by });
        else engine.unshelve(p, by);
      } catch (e) { return send(res, 400, { error: e.message }); }
      shelfCount = engine.shelved().length;
      saveShelf();
      return send(res, 200, state());
    }
    const path = j.path ?? HP, obj = OBJECTS.get(path);
    if (!obj) return send(res, 400, { error: `${path} cannot be commanded from here` });
    const key = `${path}@${OPERATOR_PRIORITY}`, reason = String(j.reason ?? '').trim().slice(0, 160);
    if (op === 'release') {
      releasedBy.set(key, by);
      await writeProperty(obj, null, OPERATOR_PRIORITY);
    } else if (op === 'renew') {
      const s = (slotsByPath.get(path) ?? []).find(x => x.priority === OPERATOR_PRIORITY);
      if (!s) return send(res, 400, { error: 'nothing at priority 8 to keep' });
      if (!reason) return send(res, 400, { error: 'give a justification for keeping the override' });
      const reg = register.get(key) ?? { reason, by: s.writer, set: s.since ?? t, notes: [] };
      reg.notes = [...(reg.notes ?? []), { t, by, text: reason }].slice(-20);
      register.set(key, reg);
      saveRegister();
      await writeProperty(obj, s.value, OPERATOR_PRIORITY);
    } else {
      if (!reason) return send(res, 400, { error: 'give a reason for the override' });
      const value = obj.bool ? Boolean(j.value) : Number(j.value);
      if (!obj.bool && !Number.isFinite(value)) return send(res, 400, { error: 'value must be a number' });
      register.set(key, { reason, by, set: t, notes: [] });
      saveRegister();
      await writeProperty(obj, value, OPERATOR_PRIORITY);
    }
    await new Promise(r => setTimeout(r, 1500));
    await (path === HP ? poll() : pollPoint(path));
    return send(res, 200, state());
  } catch (e) {
    send(res, 502, { error: String(e.message ?? e) });
  }
}).listen(PORT, '0.0.0.0', () => console.log(`ops: :${PORT}, gateway ${GW}, ${OBJECTS.size} commandable objects`));
