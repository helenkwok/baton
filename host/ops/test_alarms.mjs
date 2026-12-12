// Host test of alarms.mjs: node --test host/ops/test_alarms.mjs
// SPDX-License-Identifier: Apache-2.0
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createAlarms, MAX_SHELF_MIN } from './alarms.mjs';

const RULES = {
  alarmIf: { 'pump-1/fault': 'true', 'ups-1/alarms': '>0' },
  priority: { 'pump-1/fault': 2, 'ups-1/alarms': 3 },
  text: { 'pump-1/fault': 'Drive tripped: reset at the drive' },
  limits: { 'office-1/room-temp': { low: 18, high: 26, units: '°C', deadband: 0.5, delay: 600, priority: 3, text: 'Check heating' } },
  proof: { 'pump-1/running': { command: 'pump-1/run-command', delay: 30, priority: 2 } },
  offline: { 'pump-1': { name: 'Pump 1', points: ['pump-1/running', 'pump-1/fault'], delay: 300, priority: 2 } },
};
const pv = (value, extra = {}) => ({ value, quality: 'ok', display: 'X', equipment: 'Pump 1', units: '', ...extra });

function rig() {
  let t = Date.parse('2026-12-05T00:00:00Z');
  const events = [];
  const e = createAlarms(RULES, { event: x => events.push(x), now: () => t });
  const v = {
    'pump-1/fault': pv(false), 'ups-1/alarms': pv(0), 'office-1/room-temp': pv(21, { display: 'Office temperature', units: '°C' }),
    'pump-1/running': pv(false), 'pump-1/run-command': pv(false),
  };
  return { e, v, events, step: s => { t += s * 1000; }, at: () => t };
}

test('state alarm: raised at once with its text, ISA-18.2 states, leaves once cleared and acknowledged', () => {
  const { e, v, events } = rig();
  v['pump-1/fault'] = pv(true);
  e.check(v);
  const [a] = e.list();
  assert.equal(a.path, 'pump-1/fault');
  assert.equal(a.text, 'Drive tripped: reset at the drive');
  assert.equal(events.at(-1).kind, 'alarm');
  v['pump-1/fault'] = pv(false);
  e.check(v);
  assert.equal(e.list()[0].active, false);
  e.ack('pump-1/fault', 'op');
  assert.equal(e.list().length, 0);
});

test('unknown quality neither raises nor clears', () => {
  const { e, v } = rig();
  v['pump-1/fault'] = pv(true);
  e.check(v);
  v['pump-1/fault'] = { value: false, quality: 'stale' };
  e.check(v);
  assert.equal(e.list()[0].active, true);
});

test('analog limit: on-delay, deadband on return, operator text', () => {
  const { e, v, step } = rig();
  v['office-1/room-temp'] = pv(27, { display: 'Office temperature', units: 'degrees-celsius' });
  e.check(v);
  step(599); e.check(v);
  assert.equal(e.list().length, 0, 'not before the delay');
  step(1); e.check(v);
  const [a] = e.list();
  assert.equal(a.path, 'high:office-1/room-temp');
  assert.equal(a.text, '27 °C, above 26. Check heating');
  v['office-1/room-temp'] = pv(25.8, { display: 'Office temperature', units: '°C' });
  e.check(v);
  assert.equal(e.list()[0].active, true, 'inside the deadband: still active');
  v['office-1/room-temp'] = pv(25.4, { display: 'Office temperature', units: '°C' });
  e.check(v);
  assert.equal(e.list()[0].active, false);
});

test('analog limit: a brief excursion shorter than the delay raises nothing', () => {
  const { e, v, step } = rig();
  v['office-1/room-temp'] = pv(17);
  e.check(v); step(300); e.check(v);
  v['office-1/room-temp'] = pv(19);
  e.check(v); step(400);
  v['office-1/room-temp'] = pv(17);
  e.check(v); step(300); e.check(v);
  assert.equal(e.list().length, 0);
  step(300); e.check(v);
  assert.equal(e.list()[0].path, 'low:office-1/room-temp');
});

test('proof of run: commanded on, not running after the delay', () => {
  const { e, v, step } = rig();
  v['pump-1/run-command'] = pv(true);
  e.check(v); step(29); e.check(v);
  assert.equal(e.list().length, 0);
  step(1); e.check(v);
  assert.equal(e.list()[0].path, 'proof:pump-1/running');
  assert.match(e.list()[0].text, /commanded on, not running/);
  v['pump-1/running'] = pv(true);
  e.check(v);
  assert.equal(e.list()[0].active, false);
});

test('proof with its own words: a flow switch reads "no flow", not "not running"', () => {
  let t = 0;
  const e = createAlarms({ proof: { 'p/flow': { command: 'p/run', delay: 30, priority: 2, states: ['no flow', 'flow'] } } },
    { now: () => t });
  const v = { 'p/flow': pv(false, { display: 'Flow proven' }), 'p/run': pv(true) };
  e.check(v); t += 30e3; e.check(v);
  assert.match(e.list()[0].text, /^commanded on, no flow after 30 s/);
});

test('offline: every point stale or in comm-failure for the delay', () => {
  const { e, v, step } = rig();
  v['pump-1/running'] = { value: false, quality: 'comm-failure' };
  v['pump-1/fault'] = { value: false, quality: 'stale' };
  e.check(v); step(299); e.check(v);
  assert.equal(e.list().length, 0);
  step(1); e.check(v);
  const [a] = e.list();
  assert.equal(a.path, 'offline:pump-1');
  assert.match(a.text, /all 2 of its points unreadable for over 5 min \(comm-failure, stale\)/);
  v['pump-1/fault'] = pv(false);
  e.check(v);
  assert.equal(e.list()[0].active, false, 'one point back: the device answers');
});

test('shelving: reason required, time limited, hidden from the list and from acknowledge all, returns by itself', () => {
  const { e, v, step, events } = rig();
  v['pump-1/fault'] = pv(true);
  e.check(v);
  assert.throws(() => e.shelve('pump-1/fault', { reason: '', minutes: 60, by: 'op' }), /reason/);
  assert.throws(() => e.shelve('pump-1/fault', { reason: 'x', minutes: MAX_SHELF_MIN + 1, by: 'op' }), /minutes/);
  assert.throws(() => e.shelve('nope', { reason: 'x', minutes: 5, by: 'op' }), /no such alarm/);
  e.shelve('pump-1/fault', { reason: 'Drive replaced, commissioning (WO-5120)', minutes: 60, by: 'J. Tan' });
  assert.equal(e.list().length, 0);
  assert.equal(e.shelved()[0].reason, 'Drive replaced, commissioning (WO-5120)');
  assert.equal(e.shelved()[0].alarm.active, true, 'still tracked while shelved');
  e.ack(undefined, 'op');
  assert.equal(e.shelved()[0].alarm.acked, false, 'acknowledge all leaves shelved alarms alone');
  step(3600); e.check(v);
  assert.equal(e.shelved().length, 0);
  assert.equal(e.list()[0].path, 'pump-1/fault');
  assert.equal(events.at(-1).kind, 'unshelved');
});

test('unshelve by hand, and the shelf survives a restart', () => {
  const { e, v } = rig();
  v['pump-1/fault'] = pv(true);
  e.check(v);
  e.shelve('pump-1/fault', { reason: 'nuisance', minutes: 30, by: 'op' });
  const saved = JSON.parse(JSON.stringify(e.saveShelf()));
  const e2 = createAlarms(RULES, { now: () => Date.parse('2026-12-05T00:10:00Z') });
  e2.loadShelf(saved);
  assert.equal(e2.isShelved('pump-1/fault'), true);
  e.unshelve('pump-1/fault', 'op');
  assert.equal(e.list().length, 1);
  assert.throws(() => e.unshelve('pump-1/fault', 'op'), /not shelved/);
});
