// Alarm engine of the operator workstation (host/ops/server.mjs), after ANSI/ISA-18.2. No dependencies, no I/O: the
// server feeds it every poll's values and persists its shelf. Host test: node --test host/ops/test_alarms.mjs
//
// Rules come from pointgen's <site>-alarms.json:
//   alarmIf  {path: "true" | "false" | ">N"}   state alarms (the same rule askd and usdd use), id = path
//   priority {path: 1|2|3}, text {path: "..."} their priority and operator text
//   limits   {path: {low?, high?, units, deadband, delay, priority, text}}   analog limits, one alarm per side:
//            id "high:<path>" / "low:<path>"; raised once the value has been beyond the limit for delay seconds,
//            cleared once it is back inside by the deadband
//   proof    {status: {command, delay, priority, states?, text}}   proof of run: the status point disagrees with its
//            command for delay seconds (commanded on and not running, or commanded off and still running; states: the
//            words for the status off and on, e.g. ["no flow", "flow"] for a flow switch); id "proof:<status>"
//   offline  {equipment: {name, points: [...], delay, priority}}   loss of communication: every one of the
//            equipment's field points stale (bmsd: no update for three poll periods), in comm-failure or never read,
//            for delay seconds; id "offline:<equipment>"
// A point whose quality is not "ok" neither raises nor clears its own alarm (its state is unknown); the offline alarm
// says why.
//
// States (ISA-18.2): active and unacknowledged, active and acknowledged, cleared and unacknowledged; an alarm leaves
// the list once it has both cleared and been acknowledged. Shelving (ISA-18.2: suppressing a nuisance alarm temporarily,
// under the operator's control and with a record): an operator shelves an alarm with a reason for a limited
// time (at most MAX_SHELF_MIN); while shelved it is kept and tracked but not announced or listed with the others, the
// shelved list shows it with who shelved it, why and until when, and it returns by itself when the time is up.
// SPDX-License-Identifier: Apache-2.0

export const MAX_SHELF_MIN = 12 * 60;
const OFFLINE_Q = new Set(['stale', 'comm-failure', 'uninitialized']);
const fmt = v => typeof v === 'number' ? String(Math.round(v * 100) / 100) : String(v);

export function createAlarms(rules, { event = () => {}, now = () => Date.now(), hpText = null } = {}) {
  const alarms = new Map();     // id -> {path (id), point, kind, name, equipment, priority, active, acked, since, cleared, value, text}
  const pending = new Map();    // id -> ms when its condition was first seen (on-delay)
  const shelf = new Map();      // id -> {reason, by, at, until}
  const iso = t => new Date(t).toISOString();
  const shelved = id => shelf.has(id);

  function raise(id, a, t) {
    const n = { path: id, active: true, acked: false, since: iso(t), cleared: null, ...a };
    alarms.set(id, n);
    event({ kind: 'alarm', path: id, name: n.name, priority: n.priority, value: n.value, writer: n.equipment,
      reason: n.text, alarm: true, ...(shelved(id) ? { shelved: true } : {}) });
  }
  function clear(id, value, t) {
    const a = alarms.get(id);
    if (!a?.active) return;
    a.active = false; a.cleared = iso(t); a.value = value;
    event({ kind: 'cleared', path: id, name: a.name, priority: a.priority, value, writer: a.equipment, reason: a.text,
      alarm: true, ...(shelved(id) ? { shelved: true } : {}) });
    if (a.acked) alarms.delete(id);
  }
  // cond: true (in alarm), false (normal), null (unknown: keep the state). Raised after delay seconds of true.
  function judge(id, cond, delayS, make, value, t) {
    if (cond === null) return;
    const a = alarms.get(id);
    if (cond) {
      if (a?.active) { a.value = value; const m = make(); a.text = m.text; return; }
      if (!pending.has(id)) pending.set(id, t);
      if (t - pending.get(id) >= delayS * 1000) { pending.delete(id); raise(id, make(), t); }
    } else {
      pending.delete(id);
      clear(id, value, t);
    }
  }

  const ok = pv => pv && pv.quality === 'ok' && pv.value !== null && pv.value !== undefined;
  function stateRule(rule, pv) {
    if (!ok(pv)) return null;
    if (rule === 'true') return pv.value === true;
    if (rule === 'false') return pv.value === false;
    return rule[0] === '>' && pv.value > Number(rule.slice(1));
  }

  function check(values) {
    const t = now();
    // shelf time up: the alarm returns to the list
    for (const [id, s] of shelf) if (Date.parse(s.until) <= t) {
      shelf.delete(id);
      const a = alarms.get(id);
      event({ kind: 'unshelved', path: id, name: a?.name ?? id, priority: a?.priority ?? 3, value: a?.value ?? null,
        writer: 'shelf', reason: `shelf time ended (shelved by ${s.by}: ${s.reason})`, alarm: true });
    }
    for (const [path, rule] of Object.entries(rules.alarmIf ?? {})) {
      const pv = values[path];
      judge(path, stateRule(rule, pv), 0, () => ({
        point: path, kind: 'state', name: pv.display ?? path, equipment: pv.equipment ?? '',
        priority: rules.priority?.[path] ?? 2, value: pv.value,
        text: (hpText && hpText(path, values)) || rules.text?.[path] ||
          (rule[0] === '>' ? `${fmt(pv.value)} (alarm above ${rule.slice(1)})` : '') }), pv?.value, t);
    }
    for (const [path, L] of Object.entries(rules.limits ?? {})) {
      const pv = values[path], db = L.deadband ?? 0;
      for (const side of ['high', 'low']) {
        if (typeof L[side] !== 'number') continue;
        const id = `${side}:${path}`, active = alarms.get(id)?.active;
        let cond = null;
        if (ok(pv) && typeof pv.value === 'number') {
          const v = pv.value;
          cond = side === 'high' ? (active ? v > L.high - db : v > L.high) : (active ? v < L.low + db : v < L.low);
        }
        judge(id, cond, L.delay ?? 0, () => ({
          point: path, kind: side, name: `${pv.display ?? path} ${side === 'high' ? 'high' : 'low'}`,
          equipment: pv.equipment ?? '', priority: L.priority ?? 2, value: pv.value,
          text: `${fmt(pv.value)}${L.units ? ' ' + L.units : ''}, ${side === 'high' ? 'above' : 'below'} ${fmt(L[side])}` +
            (L.text ? `. ${L.text}` : '') }), pv?.value, t);
      }
    }
    for (const [status, P] of Object.entries(rules.proof ?? {})) {
      const pv = values[status], cmd = values[P.command];
      const cond = ok(pv) && ok(cmd) ? Boolean(pv.value) !== Boolean(cmd.value) : null;
      judge(`proof:${status}`, cond, P.delay ?? 30, () => ({
        point: status, kind: 'proof', name: `${pv.display ?? status}: not as commanded`, equipment: pv.equipment ?? '',
        priority: P.priority ?? 2, value: pv.value,
        text: `commanded ${cmd.value ? 'on' : 'off'}, ${(P.states ?? ['not running', 'running'])[pv.value ? 1 : 0]} ` +
          `after ${P.delay ?? 30} s` +
          (P.text ? `. ${P.text}` : '') }), pv?.value, t);
    }
    for (const [eq, O] of Object.entries(rules.offline ?? {})) {
      const pvs = O.points.map(p => values[p]).filter(Boolean);
      const cond = pvs.length ? pvs.every(pv => OFFLINE_Q.has(pv.quality)) : null;
      judge(`offline:${eq}`, cond, O.delay ?? 300, () => ({
        point: eq, kind: 'offline', name: 'No communication', equipment: O.name, priority: O.priority ?? 2,
        value: null, text: `all ${O.points.length} of its points unreadable for over ${Math.round((O.delay ?? 300) / 60)} ` +
          `min (${[...new Set(pvs.map(pv => pv.quality))].join(', ')}); its own alarms cannot be raised until it is ` +
          'back. Check the device, its power and its network or bus' }), null, t);
    }
  }

  function ack(id, by) {
    const list = id ? [alarms.get(id)].filter(Boolean) : [...alarms.values()].filter(a => !shelved(a.path));
    for (const a of list.filter(x => !x.acked)) {
      a.acked = true; a.ackedAt = iso(now()); a.ackedBy = by;
      event({ kind: 'acked', path: a.path, name: a.name, priority: a.priority, value: a.value, writer: by, reason: a.text,
        alarm: true });
      if (!a.active) alarms.delete(a.path);
    }
    return list.length;
  }

  function shelve(id, { reason, minutes, by }) {
    const a = alarms.get(id);
    if (!a) throw new Error('no such alarm');
    if (!reason) throw new Error('give a reason for shelving the alarm');
    const m = Number(minutes);
    if (!Number.isFinite(m) || m < 1 || m > MAX_SHELF_MIN) throw new Error(`shelve for 1 to ${MAX_SHELF_MIN} minutes`);
    const t = now(), s = { reason, by, at: iso(t), until: iso(t + m * 60e3) };
    shelf.set(id, s);
    event({ kind: 'shelved', path: id, name: a.name, priority: a.priority, value: a.value, writer: by,
      reason: `${reason} (until ${s.until})`, alarm: true });
    return s;
  }
  function unshelve(id, by) {
    const s = shelf.get(id);
    if (!s) throw new Error('not shelved');
    shelf.delete(id);
    const a = alarms.get(id);
    event({ kind: 'unshelved', path: id, name: a?.name ?? id, priority: a?.priority ?? 3, value: a?.value ?? null,
      writer: by, reason: `returned to the list (shelved by ${s.by}: ${s.reason})`, alarm: true });
  }

  const order = (a, b) => a.priority - b.priority || (a.since < b.since ? 1 : -1);
  return {
    map: alarms,
    check, ack, shelve, unshelve,
    // the alarm list: everything not shelved
    list: () => [...alarms.values()].filter(a => !shelved(a.path)).sort(order),
    // the shelved list: each shelved alarm with its present state (or none, if it has cleared and been acknowledged)
    shelved: () => [...shelf].map(([id, s]) => ({ id, ...s, alarm: alarms.get(id) ?? null }))
      .sort((x, y) => (x.until < y.until ? -1 : 1)),
    isShelved: shelved,
    saveShelf: () => Object.fromEntries(shelf),
    loadShelf: o => { for (const [id, s] of Object.entries(o ?? {})) if (s?.until && s?.reason) shelf.set(id, s); },
  };
}
