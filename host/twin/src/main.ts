// The plant as the gateway's live OpenUSD stage. usdd (on QNX) composes the plant layer made by tools/pointgen
// (rooms, walls, the chilled-water loop and a low-poly model of each piece of equipment) with a live layer of values
// from /dev/bms; this page loads the flattened stage and the same values as JSON every few seconds. Each model's
// "status" lamp shows its status; cards on the scene, a top bar and a dock show the values.
import * as THREE from 'three';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';
import { USDLoader } from 'three/addons/loaders/USDLoader.js';
import { buildStreet } from './street';

type PointValue = { value: number | boolean | null; units: string; display: string; quality: string; time: string };
type PrimValues = { display: string; status: string; points: Record<string, PointValue> };
type Values = Record<string, PrimValues>;

const params = new URLSearchParams(location.search);
const sample = params.has('sample');
const base = sample ? 'sample' : 'usd';
const EVERY = 5000;
const $ = (id: string) => document.getElementById(id)!;
const dark = matchMedia('(prefers-color-scheme: dark)').matches;
const css = (name: string) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();

// ---- status: from a point's quality, worst first ----
const RANK = ['alarm', 'fault', 'stale', 'no-data', 'ok'];
function statusOf(q: string): string {
  if (q === 'ok') return 'ok';
  if (q === 'stale') return 'stale';
  if (q === 'uninitialized' || q === '') return 'no-data';
  return 'fault';                                   // comm-failure, out-of-range, invalid, ...
}
const worst = (ss: string[]) => ss.reduce((a, b) => (RANK.indexOf(b) < RANK.indexOf(a) ? b : a), 'ok');
const statusVar = (s: string) => `var(--${s === 'no-data' ? 'nodata' : s})`;
const STATUS_TEXT: Record<string, string> = { ok: 'ok', stale: 'stale', fault: 'fault', alarm: 'alarm', 'no-data': 'no data yet' };

// ---- the cards on the scene: an element (USD prim name) and its points ----
type Card = { prim: string; title: string; main: string; sub: [string, string][]; el?: HTMLElement };
const CARDS: Card[] = [
  { prim: 'ahu_1', title: 'AHU-1', main: 'ahu-1/supply-air-temp', sub: [['return', 'ahu-1/return-air-temp'], ['valve', 'ahu-1/cooling-valve']] },
  { prim: 'pump_1', title: 'Pump 1', main: 'pump-1/power', sub: [['', 'pump-1/speed'], ['', 'flow-meter-1/discharge-pressure']] },
  { prim: 'flow_meter_1', title: 'Water supply', main: 'flow-meter-1/flow', sub: [['set', 'flow-loop-1/setpoint'], ['output', 'flow-loop-1/output']] },
  { prim: 'chiller_1', title: 'Chiller', main: 'chiller-1/power', sub: [['leaving', 'chiller-1/leaving-water-temp'], ['entering', 'chiller-1/entering-water-temp']] },
  { prim: 'chw_meter_1', title: 'Cooling', main: 'chw-meter-1/power', sub: [['supply', 'chw-meter-1/supply-temp'], ['return', 'chw-meter-1/return-temp']] },
  { prim: 'main_meter', title: 'Building power', main: 'main-meter/active-power', sub: [['', 'main-meter/voltage']] },
  { prim: 'ups_1', title: 'UPS', main: 'ups-1/battery-charge', sub: [['load', 'ups-1/output-load'], ['on battery', 'ups-1/on-battery']] },
  { prim: 'tank_1', title: 'Tank', main: 'tank-1/level', sub: [['water', 'tank-1/water-temp']] },
  { prim: 'room_temp', title: 'Office', main: 'office-1/room-temp', sub: [['occupied', 'office-1/presence'], ['light', 'office-1/light']] },
  { prim: 'basement_leak_1', title: 'Basement leak', main: 'basement-leak-1/leak', sub: [['', 'basement-leak-1/temperature']] },
];
// views: groups of rooms (USD prims under /Plant) to frame, plus equipment that stands outside them (the chiller
// serves the plant room); the basement view hides what is above it
const VIEWS: [string, string, string[]][] = [
  ['all', 'Building', ['plant_room', 'office_1', 'office_north', 'office_core', 'office_west', 'office_east']],
  ['plant_room', 'Plant room', ['plant_room', 'chiller_1']],
  ['offices', 'Offices', ['office_1', 'office_north', 'office_core', 'office_west', 'office_east']],
  ['basement', 'Basement', ['basement']],
  ['site', 'Site', ['site']],
];

// ---- formatting ----
function esc(s: string): string {
  return s.replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]!));
}
function num(v: number): string {
  const a = Math.abs(v);
  if (a >= 10000) return Math.round(v).toLocaleString('en-AU');
  if (a >= 100) return v.toFixed(0);
  if (a >= 10) return v.toFixed(1);
  return String(Number(v.toPrecision(3)));
}
function fmt(p: PointValue | undefined, label = ''): string {
  if (!p || p.value === null) return '–';
  if (typeof p.value === 'boolean') {
    const yes = /leak/i.test(p.display) ? 'leak!' : /occupied|running|on battery/i.test(p.display) ? 'yes' : 'on';
    const no = /leak/i.test(p.display) ? 'dry' : /occupied|running|on battery/i.test(p.display) ? 'no' : 'off';
    return (label ? label + ' ' : '') + (p.value ? yes : no);
  }
  return (label ? label + ' ' : '') + num(p.value) + (p.units ? ' ' + p.units : '');
}
function big(p: PointValue | undefined): string {
  if (!p || p.value === null) return '–';
  if (typeof p.value === 'boolean') return esc(fmt(p));
  return `${num(p.value)}<small>${esc(p.units)}</small>`;
}
function ago(t: string): string {
  if (!t) return '';
  const s = (nowMs() - Date.parse(t)) / 1000;
  if (!isFinite(s)) return '';
  if (s < 90) return `${Math.max(0, Math.round(s))} s ago`;
  if (s < 5400) return `${Math.round(s / 60)} min ago`;
  if (s < 172800) return `${Math.round(s / 3600)} h ago`;
  return `${Math.round(s / 86400)} days ago`;
}

// ---- scene ----
const view = $('view');
const renderer = new THREE.WebGLRenderer({ antialias: true, alpha: true });
renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
renderer.shadowMap.enabled = true;
renderer.shadowMap.type = THREE.PCFSoftShadowMap;
renderer.outputColorSpace = THREE.SRGBColorSpace;
renderer.toneMapping = THREE.ACESFilmicToneMapping;
renderer.toneMappingExposure = dark ? 1.0 : 1.1;
view.appendChild(renderer.domElement);
const scene = new THREE.Scene();
scene.add(new THREE.HemisphereLight(dark ? 0x9fb4d8 : 0xffffff, dark ? 0x0b1220 : 0x8899aa, dark ? 1.3 : 1.8));
const sun = new THREE.DirectionalLight(dark ? 0xc9d8ff : 0xfff3e0, dark ? 1.4 : 2.2);
sun.castShadow = true;
sun.shadow.mapSize.set(2048, 2048);
sun.shadow.bias = -0.0005;
sun.shadow.normalBias = 0.02;
scene.add(sun, sun.target);

const camera = new THREE.OrthographicCamera(-1, 1, 1, -1, -500, 500);
const controls = new OrbitControls(camera, renderer.domElement);
controls.enableDamping = true;
controls.maxPolarAngle = Math.PI * 0.47;
controls.minZoom = 0.3;
controls.maxZoom = 8;
const ISO = new THREE.Vector3(-0.85, 0.95, 1.0).normalize();     // from the south-west, above
// the direction each view looks from: the same bearing as ISO, from higher up for the rooms, so walls and the street
// around do not stand in front of what the view is for (elevation in degrees above the horizon)
function fromAbove(elevation: number): THREE.Vector3 {
  const h = new THREE.Vector3(ISO.x, 0, ISO.z).normalize(), e = THREE.MathUtils.degToRad(elevation);
  return h.multiplyScalar(Math.cos(e)).setY(Math.sin(e));
}
const VIEW_DIR: Record<string, THREE.Vector3> = {
  all: ISO.clone(), site: fromAbove(45), plant_room: fromAbove(62), offices: fromAbove(62), basement: fromAbove(70),
};
// the street is decoration around the plot: shown with the whole building and the site, not in a room view
const STREET_VIEWS = new Set(['all', 'site']);
let viewSize = 20;

function resize() {
  renderer.setSize(innerWidth, innerHeight);
  const a = innerWidth / innerHeight;
  camera.left = -viewSize * a / 2; camera.right = viewSize * a / 2;
  camera.top = viewSize / 2; camera.bottom = -viewSize / 2;
  camera.updateProjectionMatrix();
}
addEventListener('resize', resize);

// ---- loading the stage ----
const loader = new USDLoader();
let plant: THREE.Object3D | null = null;
let values: Values = {};
let points: Record<string, PointValue> = {};       // every point by its /dev/bms path
let framed = false;
let lastOk = 0;

function primPath(o: THREE.Object3D): string | null {
  const names: string[] = [];
  for (let p: THREE.Object3D | null = o; p; p = p.parent) {
    names.unshift(p.name);
    if (p.name === 'Plant') return '/' + names.join('/');
  }
  return null;
}
// the element an object belongs to: the nearest ancestor with a "body" child (a model), or with points
function element(o: THREE.Object3D): THREE.Object3D | null {
  for (let p: THREE.Object3D | null = o; p; p = p.parent) {
    if (p.name === 'body') continue;
    if (p.children.some(c => c.name === 'body')) return p;
    if (p.name === 'Plant') return null;
  }
  return null;
}
// the status of an element: its own points and those of the elements mounted on it
function elementStatus(e: THREE.Object3D): string {
  const path = primPath(e);
  if (!path) return 'no-data';
  const own = Object.entries(values).filter(([k]) => k === path || k.startsWith(path + '/'));
  if (!own.length) return 'no-data';
  if (own.some(([, v]) => v.status === 'alarm')) return 'alarm';
  return worst(own.flatMap(([, v]) => Object.values(v.points).map(p => statusOf(p.quality))));
}
const isWall = (o: THREE.Object3D) => o.name.startsWith('wall_');
const isPipe = (o: THREE.Object3D) => o.name.startsWith('pipe_') || o.name.startsWith('bend_');
const isDuct = (o: THREE.Object3D) => o.name.startsWith('duct_');
const isRoof = (o: THREE.Object3D) => o.name.startsWith('roof_');
// things without points (doors, windows, terminals, boards, fence, trees): under a room's "fixtures"
const isFixture = (o: THREE.Object3D) => { for (let p: THREE.Object3D | null = o; p; p = p.parent) if (p.name === 'fixtures') return true; return false; };

const lamps: { mesh: THREE.Mesh; el: THREE.Object3D }[] = [];
const roomBoxes = new Map<string, THREE.Box3>();
let wallsOn = true, roofOn = false, streetOn = true, view_ = 'all';
let street: THREE.Group | null = null;                // decoration around the site (src/street.ts), not in the stage
// what shows: walls, roof and street by their toggles; in the basement view only the basement
function visibility() {
  if (street) street.visible = streetOn && STREET_VIEWS.has(view_);
  if (!plant) return;
  const plantObj = plant.getObjectByName('Plant') ?? plant;
  for (const r of plantObj.children) r.visible = view_ !== 'basement' || r.name === 'basement';
  plant.traverse(o => {
    if (isWall(o)) o.visible = wallsOn;
    if (isRoof(o)) o.visible = roofOn && view_ !== 'basement';
  });
}

function dress(root: THREE.Object3D) {
  lamps.length = 0;
  const pipe = new THREE.MeshStandardMaterial({ color: dark ? 0x3b82f6 : 0x2563eb, roughness: 0.35, metalness: 0.3 });
  const water = new THREE.MeshStandardMaterial({ color: dark ? 0x14b8a6 : 0x0d9488, roughness: 0.35, metalness: 0.3 });
  const duct = new THREE.MeshStandardMaterial({ color: dark ? 0xc3ccd8 : 0xd5dbe3, roughness: 0.55, metalness: 0.25,
    flatShading: true, transparent: true, opacity: 0.8 });
  const glass = new THREE.MeshStandardMaterial({ color: 0x8fc4e8, roughness: 0.1, metalness: 0.1, transparent: true,
    opacity: 0.35, depthWrite: false });
  const wall = new THREE.MeshStandardMaterial({ color: dark ? 0x93a4bd : 0xc8d0da, roughness: 0.9, transparent: true,
    opacity: dark ? 0.16 : 0.28, depthWrite: false, side: THREE.DoubleSide });
  root.traverse(o => {
    const mesh = o as THREE.Mesh;
    if (!mesh.isMesh) return;
    const old = mesh.material as THREE.MeshStandardMaterial;
    const c = old.color ? old.color.clone() : new THREE.Color(0x9aa3ab);
    let mat: THREE.Material;
    if (isWall(mesh)) {
      mat = wall;
    } else if (isPipe(mesh)) {
      mat = mesh.name.includes('_ws_') ? water : pipe;
      mesh.castShadow = true;
    } else if (isDuct(mesh)) {
      mat = duct;
      mesh.castShadow = true;
    } else if (mesh.name === 'glass') {
      mat = glass;
    } else if (isRoof(mesh)) {
      mat = new THREE.MeshStandardMaterial({ color: c, roughness: 0.85, flatShading: true });
      mesh.castShadow = true;
    } else if (mesh.name === 'floor') {
      // floors: the stage's room colours, darker on a dark page
      if (dark) c.multiplyScalar(0.32);
      mat = new THREE.MeshStandardMaterial({ color: c, roughness: 0.95 });
      mesh.receiveShadow = true;
    } else if (mesh.name === 'status') {
      const el = element(mesh);
      mat = new THREE.MeshStandardMaterial({ color: 0x777777, emissive: 0x000000, roughness: 0.4 });
      if (el) lamps.push({ mesh, el });
    } else {
      mat = new THREE.MeshStandardMaterial({ color: c, roughness: 0.7, metalness: 0.08, flatShading: true });
      mesh.castShadow = true;
      mesh.receiveShadow = true;
    }
    if (old && old !== mat) old.dispose();
    mesh.material = mat;
  });
  roomBoxes.clear();
  const plantObj = root.getObjectByName('Plant') ?? root;
  // a room's box: its floor, 3 m up (its group also holds runs that leave it)
  for (const r of plantObj.children) {
    const floor = r.getObjectByName('floor');
    const box = new THREE.Box3().setFromObject(floor ?? r);
    if (floor) box.expandByVector(new THREE.Vector3(0, 1.5, 0)).translate(new THREE.Vector3(0, 1.5, 0));
    roomBoxes.set(r.name, box);
  }
  visibility();
}

const STATUS_COLOR: Record<string, THREE.Color> = {};
function lampColours() {
  for (const s of ['ok', 'stale', 'fault', 'alarm', 'no-data']) STATUS_COLOR[s] = new THREE.Color(css(`--${s === 'no-data' ? 'nodata' : s}`));
  for (const { mesh, el } of lamps) {
    const s = elementStatus(el);
    const m = mesh.material as THREE.MeshStandardMaterial;
    m.color.copy(STATUS_COLOR[s]);
    m.emissive.copy(STATUS_COLOR[s]).multiplyScalar(s === 'no-data' ? 0.2 : 0.9);
  }
}

// ---- chilled-water flow: particles along the loop ----
type Leg = { a: THREE.Vector3; b: THREE.Vector3; len: number };
type Flow = { prefix: string; order: string[]; point: string; per: number; colour: number; legs: Leg[]; total: number;
  dots: THREE.InstancedMesh; phase: number };
const DOTS = 70;
// per: the flow (m3/h) at which dots move 1 m/s
const FLOWS: Flow[] = [
  { prefix: 'chw', order: ['supply', 'return'], point: 'chw-meter-1/flow', per: 3, colour: dark ? 0x9be7ff : 0x0ea5e9 },
  { prefix: 'ws', order: ['main', 'suction', 'discharge', 'to_tank'], point: 'flow-meter-1/flow', per: 100,
    colour: dark ? 0x99f6e4 : 0x0f766e },
].map(f => {
  const dots = new THREE.InstancedMesh(new THREE.SphereGeometry(0.05, 8, 6), new THREE.MeshBasicMaterial({ color: f.colour }), DOTS);
  dots.frustumCulled = false;
  scene.add(dots);
  return { ...f, legs: [], total: 0, dots, phase: 0 };
});

function buildFlow(root: THREE.Object3D) {
  for (const f of FLOWS) buildOne(root, f);
}

function buildOne(root: THREE.Object3D, flow: Flow) {
  // the segments in run order, each from its bounding box
  const segs: { key: string; a: THREE.Vector3; b: THREE.Vector3 }[] = [];
  const order = flow.order;
  const re = new RegExp(`^pipe_${flow.prefix}_(.+)_segment_(\\d+)$`);
  root.traverse(o => {
    const m = re.exec(o.name);
    if (!m || !(o as THREE.Mesh).isMesh) return;
    const box = new THREE.Box3().setFromObject(o);
    const size = box.getSize(new THREE.Vector3()), c = box.getCenter(new THREE.Vector3());
    const ax = size.x >= size.y && size.x >= size.z ? 'x' : size.y >= size.z ? 'y' : 'z';
    const a = c.clone(), b = c.clone();
    a[ax] -= size[ax] / 2; b[ax] += size[ax] / 2;
    const run = order.indexOf(m[1]);
    segs.push({ key: `${String(run < 0 ? 9 : run)}-${m[2].padStart(3, '0')}`, a, b });
  });
  segs.sort((x, y) => x.key.localeCompare(y.key));
  const legs: Leg[] = [];
  // orient each segment to continue from the previous one (the loop is closed, so start from the second's side)
  for (let i = 0; i < segs.length; i++) {
    let { a, b } = segs[i];
    const prev = legs[i - 1]?.b ?? null;
    const next = segs[(i + 1) % segs.length];
    if (prev ? a.distanceTo(prev) > b.distanceTo(prev)
      : Math.min(b.distanceTo(next.a), b.distanceTo(next.b)) > Math.min(a.distanceTo(next.a), a.distanceTo(next.b))) {
      [a, b] = [b, a];
    }
    legs.push({ a, b, len: a.distanceTo(b) });
  }
  flow.legs = legs;
  flow.total = legs.reduce((s, l) => s + l.len, 0);
}

const tmp = new THREE.Matrix4();
function moveFlow(dt: number) {
  for (const f of FLOWS) moveOne(f, dt);
}

function moveOne(f: Flow, dt: number) {
  const { legs, total, dots } = f;
  const flow = points[f.point];
  const ok = flow && typeof flow.value === 'number' && flow.value > 0.01 && legs.length > 0 && view_ !== 'basement';
  dots.visible = !!ok;
  if (!ok) return;
  f.phase = (f.phase + dt * Math.min(2.5, 0.25 + (flow.value as number) / f.per)) % total;
  const n = Math.min(DOTS, Math.max(8, Math.round(total * 2)));
  for (let i = 0; i < DOTS; i++) {
    if (i >= n) { dots.setMatrixAt(i, tmp.makeScale(0, 0, 0)); continue; }
    let s = (f.phase + i * total / n) % total;
    let j = 0;
    while (j < legs.length - 1 && s > legs[j].len) { s -= legs[j].len; j++; }
    const l = legs[j];
    const p = l.a.clone().lerp(l.b, Math.min(1, s / l.len));
    dots.setMatrixAt(i, tmp.makeTranslation(p.x, p.y, p.z));
  }
  dots.instanceMatrix.needsUpdate = true;
}

// ---- camera views ----
// a move to a view: from where the camera is to the view's centre, zoom and direction in FLY_S seconds, easing in
// and out (zoom on a log scale, so zooming in and out feel the same speed)
const FLY_S = 0.9;
const goal = { target: new THREE.Vector3(), zoom: 1, dir: ISO.clone(), active: false,
  from: { target: new THREE.Vector3(), zoom: 1, dir: ISO.clone() }, t: 0 };
function frame(box: THREE.Box3, now = false, room = false, dir = ISO) {
  const c = box.getCenter(new THREE.Vector3());
  const r = box.getBoundingSphere(new THREE.Sphere()).radius;
  const fit = Math.min(innerWidth / innerHeight, 1);          // on a narrow screen the width limits
  // the free band between the top bar and the dock: the view is fitted into it and centred in it
  const bandTop = $('top').getBoundingClientRect().bottom, bandBottom = $('dock').getBoundingClientRect().top;
  const band = THREE.MathUtils.clamp((bandBottom - bandTop) / innerHeight, 0.4, 1);
  goal.target.copy(c);
  goal.dir.copy(dir);
  goal.zoom = THREE.MathUtils.clamp(viewSize / (r * (room ? 1.9 : 1.45)) * fit * band, controls.minZoom, controls.maxZoom);
  // move the target so the view's centre lands in the middle of the band, not of the screen
  const up = new THREE.Vector3(0, 1, 0).sub(dir.clone().multiplyScalar(dir.y)).normalize();   // screen up, in the world
  const px = (innerHeight / 2 - (bandTop + bandBottom) / 2);                                 // + : band centre above
  goal.target.addScaledVector(up, -px / innerHeight * viewSize / goal.zoom);
  goal.active = true;
  goal.t = 0;
  goal.from.target.copy(controls.target);
  goal.from.zoom = camera.zoom;
  goal.from.dir.copy(camera.position).sub(controls.target).normalize();
  if (now) {
    controls.target.copy(goal.target);
    camera.position.copy(goal.target).addScaledVector(dir, 60);
    camera.zoom = goal.zoom;
    camera.updateProjectionMatrix();
    goal.active = false;
  }
}
function viewBox(name: string): THREE.Box3 {
  const box = new THREE.Box3();
  for (const r of VIEWS.find(v => v[0] === name)?.[2] ?? []) {
    const b = roomBoxes.get(r) ?? (plant?.getObjectByName(r) ? new THREE.Box3().setFromObject(plant.getObjectByName(r)!) : null);
    if (b && !b.isEmpty()) box.union(b);
  }
  return box;
}
function setView(name: string) {
  for (const b of $('views').querySelectorAll('button')) b.setAttribute('aria-pressed', String(b.dataset.v === name));
  view_ = name;
  visibility();
  if (!plant) return;
  const box = viewBox(name);
  if (!box.isEmpty()) frame(box, false, name === 'plant_room' || name === 'basement', VIEW_DIR[name] ?? ISO);
}
$('views').innerHTML = VIEWS.map(([v, t]) => `<button data-v="${v}" aria-pressed="${v === 'all'}">${t}</button>`).join('');
$('views').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.v) setView(b.dataset.v);
});
controls.addEventListener('start', () => { goal.active = false; });
$('walls').addEventListener('click', () => {
  wallsOn = !wallsOn;
  $('walls').setAttribute('aria-pressed', String(wallsOn));
  visibility();
});
$('roof').addEventListener('click', () => {
  roofOn = !roofOn;
  $('roof').setAttribute('aria-pressed', String(roofOn));
  visibility();
});
$('street').addEventListener('click', () => {
  streetOn = !streetOn;
  $('street').setAttribute('aria-pressed', String(streetOn));
  visibility();
});
$('labels').addEventListener('click', () => {
  const on = document.body.classList.toggle('nocards');
  $('labels').setAttribute('aria-pressed', String(!on));
});

// ---- cards and leader lines ----
const cardBox = $('cards');
const leads = $('leads') as unknown as SVGSVGElement;
for (const c of CARDS) {
  const el = document.createElement('div');
  el.className = 'card';
  el.tabIndex = 0;
  el.hidden = true;
  el.addEventListener('click', () => select(c.prim));
  el.addEventListener('keydown', e => { if (e.key === 'Enter') select(c.prim); });
  cardBox.appendChild(el);
  c.el = el;
}
function cardStatus(c: Card): string {
  const o = plant?.getObjectByName(c.prim);
  const own = o ? elementStatus(o) : 'no-data';                 // an alarm on the element (usdd's alarm rules)
  return worst([own === 'alarm' ? 'alarm' : 'ok',
    ...[c.main, ...c.sub.map(s => s[1])].map(k => points[k] ? statusOf(points[k].quality) : 'no-data')]);
}
function fillCards() {
  for (const c of CARDS) {
    const el = c.el!;
    const found = plant?.getObjectByName(c.prim);
    el.hidden = !found;
    if (!found) continue;
    const s = cardStatus(c);
    el.innerHTML = `<div class="hd"><span class="dot" style="background:${statusVar(s)}"></span>${esc(c.title)}</div>` +
      `<div class="big num">${big(points[c.main])}</div>` +
      `<div class="sub num">${esc(c.sub.map(([l, k]) => fmt(points[k], l)).join(' · '))}</div>`;
    el.title = `${c.title}: ${STATUS_TEXT[s]}`;
    el.classList.toggle('sel', selected === c.prim);
  }
}
// The layout is solved only when the camera has come to rest (SETTLE_MS without a change). While the camera moves,
// each card keeps its offset from its part and moves with it, so cards never swap places from one frame to the next;
// after a solve they glide to their new places and a card that no longer fits fades out.
const v3 = new THREE.Vector3();
const SETTLE_MS = 250;
const lay = new Map<Card, { x: number; y: number; dx: number; dy: number; vis: boolean }>();
let camKey = '', camMoved = 0, solved = false, snap = true;
// in a room view, only the cards of parts inside its rooms
const inView = new Map<string, Set<Card>>();
function viewCards(): Set<Card> | null {
  if (view_ === 'all' || view_ === 'site' || !plant) return null;
  let set = inView.get(view_);
  if (!set) {
    const vb = viewBox(view_).expandByScalar(0.3);
    set = new Set(CARDS.filter(c => {
      const o = plant!.getObjectByName(c.prim);
      return !!o && vb.containsPoint(new THREE.Box3().setFromObject(o).getCenter(new THREE.Vector3()));
    }));
    if (!vb.isEmpty()) inView.set(view_, set);
  }
  return set;
}
let cardSet = '';
addEventListener('resize', () => { solved = false; camMoved = performance.now(); });
function placeCards(dt = 0) {
  if (!plant || document.body.classList.contains('nocards')) return;
  // a move to a view hides the cards; when it ends the camera is at rest, so they are laid out at once and fade in
  // where they belong
  document.body.classList.toggle('flying', goal.active || snap);
  if (goal.active) { snap = true; return; }
  const now = performance.now();
  const key = [camera.position.x, camera.position.y, camera.position.z, camera.zoom].map(v => v.toFixed(3)).join();
  if (key !== camKey) { camKey = key; camMoved = now; solved = false; }
  const only = viewCards();
  const set = view_ + CARDS.map(c => (c.el!.hidden ? 0 : 1)).join('');
  if (set !== cardSet) { cardSet = set; solved = false; }
  const top = $('top').getBoundingClientRect().bottom + 8;
  const bottom = $('dock').getBoundingClientRect().top - 8;
  type P = { c: Card; ax: number; ay: number; x: number; y: number; w: number; h: number };
  const placed: P[] = [];
  for (const c of CARDS) {
    const o = c.el!.hidden ? null : plant.getObjectByName(c.prim);
    if (!o) continue;
    if (only && !only.has(c)) { c.el!.classList.add('off'); continue; }
    const box = new THREE.Box3().setFromObject(o);
    v3.set((box.min.x + box.max.x) / 2, box.max.y, (box.min.z + box.max.z) / 2).project(camera);
    const ax = (v3.x + 1) / 2 * innerWidth, ay = (1 - v3.y) / 2 * innerHeight;
    placed.push({ c, ax, ay, w: c.el!.offsetWidth, h: c.el!.offsetHeight, x: 0, y: 0 });
  }
  const resting = snap || now - camMoved >= SETTLE_MS;
  if (resting && !solved) { solveCards(placed, top, bottom); solved = true; }
  // where each card goes: its part plus its offset from the last solve; shown at once while the camera moves,
  // eased there after a solve
  const k = !resting || snap ? 1 : 1 - Math.pow(0.0005, dt);
  let svg = '';
  const lead = css('--lead');
  for (const p of placed) {
    const l = lay.get(p.c);
    if (!l) continue;
    const tx = THREE.MathUtils.clamp(p.ax + l.dx, 8, innerWidth - p.w - 8);
    const ty = THREE.MathUtils.clamp(p.ay + l.dy, top, Math.max(top, bottom - p.h));
    l.x += (tx - l.x) * k; l.y += (ty - l.y) * k;
    const el = p.c.el!;
    el.style.transform = `translate(${Math.round(l.x)}px, ${Math.round(l.y)}px)`;
    el.classList.toggle('off', !l.vis);
    const col = statusVar(cardStatus(p.c));
    if (l.vis) {
      const ex = THREE.MathUtils.clamp(p.ax, l.x, l.x + p.w), ey = THREE.MathUtils.clamp(p.ay, l.y, l.y + p.h);
      svg += `<line x1="${p.ax}" y1="${p.ay}" x2="${ex}" y2="${ey}" stroke="${lead}" stroke-width="1.5"/>`;
    }
    svg += `<circle cx="${p.ax}" cy="${p.ay}" r="4.5" fill="${col}" stroke="${css('--card-solid')}" stroke-width="2"/>`;
  }
  leads.innerHTML = svg;
  if (solved) snap = false;
}
// one layout for the camera at rest: each card out from the plant's centre past its part, kept on screen and apart;
// a card that still overlaps one already shown goes to the free spot nearest its part, or is left out (its dot stays;
// a tap on the part shows its points)
function solveCards(placed: { c: Card; ax: number; ay: number; x: number; y: number; w: number; h: number }[],
  top: number, bottom: number) {
  type P = typeof placed[number];
  const centre = new THREE.Box3().setFromObject(plant!).getCenter(new THREE.Vector3()).project(camera);
  const cx = (centre.x + 1) / 2 * innerWidth, cy = (1 - centre.y) / 2 * innerHeight;
  for (const p of placed) {
    let dx = p.ax - cx, dy = p.ay - cy;
    const n = Math.hypot(dx, dy) || 1;
    dx /= n; dy /= n;
    p.x = p.ax + dx * (70 + p.w / 2) - p.w / 2;
    p.y = p.ay + dy * (40 + p.h / 2) - p.h / 2 - 30;
    // a card already shown starts halfway between its last offset and that spot, so the cards keep their order
    const l = lay.get(p.c);
    if (l?.vis) { p.x = (p.x + p.ax + l.dx) / 2; p.y = (p.y + p.ay + l.dy) / 2; }
  }
  // keep them on screen and apart
  const clamp = (p: P) => {
    p.x = THREE.MathUtils.clamp(p.x, 8, innerWidth - p.w - 8);
    p.y = THREE.MathUtils.clamp(p.y, top, Math.max(top, bottom - p.h));
  };
  const overlap = (a: P, b: P) =>
    Math.min(a.x + a.w, b.x + b.w) - Math.max(a.x, b.x) + 8 > 0 && Math.min(a.y + a.h, b.y + b.h) - Math.max(a.y, b.y) + 8 > 0;
  for (let it = 0; it < 12; it++) {
    placed.forEach(clamp);
    for (let i = 0; i < placed.length; i++) for (let j = i + 1; j < placed.length; j++) {
      const a = placed[i], b = placed[j];
      const ox = Math.min(a.x + a.w, b.x + b.w) - Math.max(a.x, b.x) + 8;
      const oy = Math.min(a.y + a.h, b.y + b.h) - Math.max(a.y, b.y) + 8;
      if (ox <= 0 || oy <= 0) continue;
      if (oy < ox) { const s = (a.y < b.y ? -1 : 1) * oy / 2; a.y += s; b.y -= s; }
      else { const s = (a.x < b.x ? -1 : 1) * ox / 2; a.x += s; b.x -= s; }
    }
  }
  // the separation may push a card off its band again: clamp last, then leave out a card that still overlaps one
  // already shown or does not fit between the top bar and the dock (its dot stays; a tap on the part shows its points)
  placed.forEach(clamp);
  const shown: P[] = [];
  const free = (p: P) => p.y + p.h <= bottom + 0.5 && !shown.some(s => overlap(p, s));
  for (const p of placed) {
    if (!free(p)) {
      // the free spot nearest its part, if there is one
      let best: { x: number; y: number; d: number } | null = null;
      const q = { ...p };
      for (q.y = top; q.y + q.h <= bottom; q.y += 12) for (q.x = 8; q.x + q.w <= innerWidth - 8; q.x += 16) {
        if (!free(q)) continue;
        const d = Math.hypot(q.x + q.w / 2 - p.ax, q.y + q.h / 2 - p.ay);
        if (!best || d < best.d) best = { x: q.x, y: q.y, d };
      }
      if (best) { p.x = best.x; p.y = best.y; }
    }
    const fits = free(p);
    if (fits) shown.push(p);
    const l = lay.get(p.c);
    // a card seen for the first time starts where it belongs; one that was hidden and returns starts there too
    // a card left out keeps its old offset: it fades out where it is
    if (!l || (!l.vis && fits)) lay.set(p.c, { x: p.x, y: p.y, dx: p.x - p.ax, dy: p.y - p.ay, vis: fits });
    else if (fits) Object.assign(l, { dx: p.x - p.ax, dy: p.y - p.ay, vis: true });
    else l.vis = false;
  }
}

// ---- detail panel ----
let selected: string | null = null;
function select(prim: string | null) {
  selected = prim;
  fillCards();
  fillDetail();
}
function fillDetail() {
  const d = $('detail');
  const o = selected && plant ? plant.getObjectByName(selected) : null;
  const path = o ? primPath(o) : null;
  if (!o || !path) { d.style.display = 'none'; return; }
  const own = Object.entries(values).filter(([k]) => k === path || k.startsWith(path + '/'));
  const fixtureNote = isFixture(o) ? 'Part of the building, without points.' : 'No points on this part.';
  const rows = own.flatMap(([, v]) => Object.entries(v.points)).map(([k, p]) => {
    const s = statusOf(p.quality);
    return `<tr><td>${esc(p.display || k)}<div class="cls">${esc(k)}${p.time ? ' · ' + esc(ago(p.time)) : ''}</div></td>` +
      `<td class="v num">${esc(fmt(p))}</td><td class="q"><span class="dot" title="${esc(p.quality)}" ` +
      `style="background:${statusVar(s)};display:inline-block"></span></td></tr>`;
  }).join('');
  const main = values[path]?.display || own[0]?.[1].display || o.name;
  d.innerHTML = `<button class="x" aria-label="Close">×</button><h2>${esc(main)}</h2>` +
    `<div class="cls">${esc(path)} · ${esc(STATUS_TEXT[elementStatus(o)])}</div>` +
    (rows ? `<table>${rows}</table>` : `<div class="cls">${fixtureNote}</div>`);
  d.style.display = 'block';
  d.querySelector('.x')!.addEventListener('click', () => select(null));
}
addEventListener('keydown', e => { if (e.key === 'Escape') select(null); });

// ---- picking ----
function visibleUp(o: THREE.Object3D): boolean {
  for (let p: THREE.Object3D | null = o; p; p = p.parent) if (!p.visible) return false;
  return true;
}
const ray = new THREE.Raycaster();
const mouse = new THREE.Vector2();
let down = { x: 0, y: 0 };
renderer.domElement.addEventListener('pointerdown', e => { down = { x: e.clientX, y: e.clientY }; });
renderer.domElement.addEventListener('pointerup', e => {
  if (Math.hypot(e.clientX - down.x, e.clientY - down.y) > 5 || !plant) return;     // a drag, not a click
  mouse.set((e.clientX / innerWidth) * 2 - 1, -(e.clientY / innerHeight) * 2 + 1);
  ray.setFromCamera(mouse, camera);
  const hit = ray.intersectObject(plant, true).find(h => visibleUp(h.object) && !isWall(h.object) && !isPipe(h.object)
    && !isDuct(h.object) && !isRoof(h.object) && h.object.name !== 'floor' && h.object.name !== 'glass' && element(h.object));
  select(hit ? element(hit.object)!.name : null);
});
renderer.domElement.addEventListener('pointermove', e => {
  if (!plant || e.buttons) return;
  mouse.set((e.clientX / innerWidth) * 2 - 1, -(e.clientY / innerHeight) * 2 + 1);
  ray.setFromCamera(mouse, camera);
  const hit = ray.intersectObject(plant, true).find(h => visibleUp(h.object) && !isWall(h.object) && !isRoof(h.object)
    && h.object.name !== 'floor' && h.object.name !== 'glass' && element(h.object));
  renderer.domElement.style.cursor = hit ? 'pointer' : 'grab';
});

// ---- top bar ----
function fillTop() {
  const live = $('live');
  const fresh = Date.now() - lastOk < EVERY * 3;
  live.innerHTML = sample
    ? `<span class="dot" style="background:var(--nodata)"></span><span>Sample data</span>`
    : rp.on ? `<span class="dot" style="background:var(--accent)"></span><span>Replay</span>` +
      `<small class="num">${rp.loaded ? esc(when(nowMs())) : 'loading…'}</small>`
    : `<span class="dot ${fresh ? 'live' : ''}" style="background:${fresh ? 'var(--ok)' : 'var(--fault)'}"></span>` +
      `<span>${fresh ? 'Live' : 'Gateway not answering'}</span><small class="num">${lastOk ? new Date(lastOk).toLocaleTimeString() : ''}</small>`;
  const t = points['weather/outdoor-air-temp'], h = points['weather/outdoor-humidity'], sol = points['weather/solar-radiation'];
  $('weather').hidden = !t;
  if (t) $('weather').innerHTML = `${esc(fmt(t))} <small>outside · ${esc(fmt(h))} RH · sun ${esc(fmt(sol))}</small>`;
  const pr = points['grid/sa1-price'], dm = points['grid/sa1-demand'];
  $('grid').hidden = !pr;
  if (pr) $('grid').innerHTML = `${esc(fmt(pr))} <small>SA1 · demand ${esc(fmt(dm))}</small>`;
  // one sentence: what needs attention
  // the top-level elements: those mounted on another (the AHU's sensors) count with it
  const els: [string, string][] = [];
  plant?.traverse(o => {
    const path = primPath(o);
    const monitored = !!path && Object.keys(values).some(k => k === path || k.startsWith(path + '/'));
    if (monitored && o.children.some(c => c.name === 'body') && !isFixture(o) && !(o.parent && element(o.parent)))
      els.push([o.name, elementStatus(o)]);
  });
  const bad = els.filter(([, s]) => s !== 'ok');
  const name = (n: string) => CARDS.find(c => c.prim === n)?.title ?? n.replace(/_/g, '-');
  const n = Object.keys(points).length;
  $('summary').textContent = !plant ? 'Loading the gateway’s stage…'
    : bad.length === 0 ? `All ${els.length} parts reporting · ${n} points from /dev/bms on QNX`
    : `${bad.length} of ${els.length} parts need a look: ` +
      bad.slice(0, 3).map(([k, s]) => `${name(k)} (${STATUS_TEXT[s]})`).join(', ') + (bad.length > 3 ? ', …' : '');
}

// ---- dock ----
const TABS: [string, string][] = [['now', 'Now'], ['forecast', 'Forecast'], ['alarms', 'Alarms'], ['health', 'Health']];
let tab = 'now';
$('tabs').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.t) { tab = b.dataset.t; fillDock(); }
});
function tile(k: string, value: string, sub: string, frac?: number, colour = 'var(--accent)') {
  const bar = frac === undefined ? '' :
    `<div class="bar"><i style="width:${Math.round(THREE.MathUtils.clamp(frac, 0, 1) * 100)}%;background:${colour}"></i></div>`;
  return `<div class="tile"><div class="k">${esc(k)}</div><div class="big num">${value}</div><div class="sub num">${sub}</div>${bar}</div>`;
}
const val = (k: string) => { const p = points[k]; return p && typeof p.value === 'number' ? p.value : null; };
function fillDock() {
  const notOk = Object.entries(points).filter(([, p]) => p.quality !== 'ok');
  const alarms = Object.values(values).filter(v => v.status === 'alarm');
  const issues = notOk.length + alarms.length;
  $('tabs').innerHTML = TABS.map(([t, n]) => `<button role="tab" data-t="${t}" aria-selected="${t === tab}">${n}` +
    (t === 'alarms' && issues ? `<span class="badge">${issues}</span>` : '') + '</button>').join('') +
    `<span class="note">${sample ? 'recorded 19 Nov 2026, gaps filled in' : rp.on ? 'history store, one sample a minute'
      : `values every ${EVERY / 1000} s`} · OpenUSD stage by usdd on QNX</span>`;
  let html = '';
  if (tab === 'now') {
    const supply = val('chw-meter-1/supply-temp'), ret = val('chw-meter-1/return-temp');
    const flow = val('flow-meter-1/flow'), set = val('flow-loop-1/setpoint'), level = val('tank-1/level');
    html = tile('Building power', big(points['main-meter/active-power']), `${esc(fmt(points['main-meter/energy']))} imported`) +
      tile('Cooling', big(points['chw-meter-1/power']),
        supply !== null && ret !== null ? `ΔT ${num(ret - supply)} K · ${num(supply)} → ${num(ret)} °C` : '–') +
      tile('Water-supply flow', big(points['flow-meter-1/flow']), set !== null ? `setpoint ${num(set)} m³/h` : '',
        flow !== null && set ? flow / (set * 1.25) : undefined) +
      tile('Tank level', big(points['tank-1/level']), esc(fmt(points['tank-1/water-temp'], 'water')),
        level !== null ? level / 100 : undefined, 'var(--accent)');
  } else if (tab === 'forecast') {
    const now = val('grid/sa1-demand');
    const f1 = val('forecast/sa1-demand-1h'), f3 = val('forecast/sa1-demand-3h');
    const rnow = val('ahu-1/return-air-temp');
    const pct = (a: number | null) => (a !== null && now ? `${a >= now ? '+' : ''}${num((a / now - 1) * 100)} % vs now` : '');
    html = tile('SA1 demand now', big(points['grid/sa1-demand']), esc(fmt(points['grid/sa1-price']))) +
      tile('SA1 demand in 1 h', big(points['forecast/sa1-demand-1h']),
        `${pct(f1)} · ±${esc(fmt(points['forecast/sa1-demand-1h-error']))}`) +
      tile('SA1 demand in 3 h', big(points['forecast/sa1-demand-3h']), pct(f3)) +
      tile('AHU return air in 3 h', big(points['forecast/ahu-return-air-temp-3h']),
        `now ${rnow !== null ? num(rnow) + ' °C' : '–'} · 6 h ${esc(fmt(points['forecast/ahu-return-air-temp-6h']))}`);
  } else if (tab === 'alarms') {
    const alarmRows = alarms.map(v => {
      const on = Object.values(v.points).filter(p => p.value === true || (/alarms/i.test(p.display) && typeof p.value === 'number' && p.value > 0));
      return `<div><span class="dot" style="background:var(--alarm)"></span><span><b>${esc(v.display)}</b>: alarm</span>` +
        `<span class="cls" style="color:var(--muted)">${esc(on.map(p => p.display + ' ' + fmt(p)).join(' · '))}</span></div>`;
    }).join('');
    html = `<div class="list">${alarmRows}${issues === 0 ? '<div>Every point is ok.</div>' : notOk
      .sort((a, b) => RANK.indexOf(statusOf(a[1].quality)) - RANK.indexOf(statusOf(b[1].quality)))
      .map(([k, p]) => `<div><span class="dot" style="background:${statusVar(statusOf(p.quality))}"></span>` +
        `<span>${esc(p.display)}</span><span class="cls" style="color:var(--muted)">${esc(k)} · ${esc(p.quality)}</span>` +
        `<span class="t">${esc(p.time ? 'last ' + ago(p.time) : 'never')}</span></div>`).join('')}</div>`;
  } else {
    const all = Object.values(points);
    const count = (s: string) => all.filter(p => statusOf(p.quality) === s).length;
    const n = all.length || 1;
    html = tile('Points ok', `${count('ok')}<small>of ${all.length}</small>`, 'from /dev/bms', count('ok') / n, 'var(--ok)') +
      tile('Stale', `${count('stale')}`, 'no update in time', count('stale') / n, 'var(--stale)') +
      tile('Faults', `${count('fault')}`, 'comm failure, out of range', count('fault') / n, 'var(--fault)') +
      tile('No data', `${count('no-data')}`, 'never reported yet', count('no-data') / n, 'var(--nodata)');
  }
  $('tiles').innerHTML = html;
}

// ---- replay: the last 24 h from the history store (host/bento's twin updater), one sample a minute ----
// The live values give the parts, names and units; the history gives value and quality per minute. A part's alarm
// follows the point file's alarm rules (pointgen's <site>-alarms.json), as usdd's does. Minutes in which the store
// recorded almost nothing (gateway or network down) show every point as no data, grey on the time line.
type History = { site: string; from: string; minutes: number; step: number; paths: string[]; qualities: string[];
  initial: [number, number | null, number, number][]; rows: [number, number, number | null, number][] };
type Sample = [number, number | null, string, string];          // minute (-1: before the window), value, quality, time
const SITE = params.get('site') ?? 'demo-plant';
const GAP = 10;                                                   // fewer points than this in a minute: a gap
const rp = { on: false, playing: false, loaded: false, minute: 0, speed: 600, from: 0, minutes: 0, fetched: 0,
  series: new Map<string, Sample[]>(), gap: [] as boolean[], alarmIf: {} as Record<string, string> };
let liveValues: Values = {};

function setValues(v: Values) {
  values = v;
  points = {};
  // the control loops' timer-latency points are diagnostics of QNX itself, not plant data: not shown (licence 4.6(i))
  for (const x of Object.values(values)) {
    for (const k of Object.keys(x.points)) if (k.endsWith('/latency')) delete x.points[k];
    Object.assign(points, x.points);
  }
}
function nowMs(): number {
  return rp.on && rp.loaded ? (rp.from + (Math.floor(rp.minute) + 1) * 60) * 1000 : Date.now();
}
function when(ms: number): string {
  return new Date(ms).toLocaleString(undefined, { weekday: 'short', hour: '2-digit', minute: '2-digit' });
}

// the history, asked for again once if the first try fails (the store's first read after a quiet spell is slow)
async function fetchHistory(): Promise<History> {
  for (let i = 0; ; i++) {
    try {
      const r = await fetch(`bento/twin/${SITE}-history.json?hours=24`, { cache: 'no-store' });
      if (!r.ok) throw new Error(`the history service answered ${r.status}`);
      return await r.json() as History;
    } catch (e) {
      if (i >= 1) throw e;
      $('rtime').textContent = 'loading the history (second try)…';
    }
  }
}
async function loadHistory() {
  const [h, a] = await Promise.all([
    fetchHistory(),
    fetch(`bento/twin/${SITE}-alarms.json`, { cache: 'no-store' }).then(r => r.ok ? r.json() : { alarmIf: {} }),
  ]);
  rp.alarmIf = a.alarmIf ?? {};
  rp.from = Date.parse(h.from) / 1000;
  rp.minutes = h.minutes;
  const q = (i: number) => (h.qualities[i] === 'unknown' ? 'uninitialized' : h.qualities[i]);
  const iso = (s: number) => new Date(s * 1000).toISOString();
  const series = new Map<string, Sample[]>();
  const add = (p: number, s: Sample) => { const k = h.paths[p]; (series.get(k) ?? series.set(k, []).get(k)!).push(s); };
  for (const [p, v, qi, t] of h.initial) add(p, [-1, v, q(qi), iso(t)]);
  const count = new Array<number>(h.minutes).fill(0);
  for (const [p, m, v, qi] of h.rows) {
    if (m < 0 || m >= h.minutes) continue;
    add(p, [m, v, q(qi), iso(rp.from + m * 60 + 59)]);
    count[m]++;
  }
  for (const s of series.values()) s.sort((x, y) => x[0] - y[0]);
  rp.series = series;
  // the current minute is still filling: not a gap
  rp.gap = count.map((n, i) => n < GAP && i < h.minutes - 1);
  rp.fetched = Date.now();
  rp.loaded = true;
  coverage();
  const first = rp.gap.findIndex(g => !g);
  rp.minute = first < 0 ? 0 : first;
  (($('scrub') as HTMLInputElement).max = String(rp.minutes - 1));
}
// the state of a point at the end of minute m: its last sample up to m
function at(path: string, m: number): Sample | undefined {
  const s = rp.series.get(path);
  if (!s || !s.length || s[0][0] > m) return undefined;
  let lo = 0, hi = s.length - 1;
  while (lo < hi) { const mid = (lo + hi + 1) >> 1; if (s[mid][0] <= m) lo = mid; else hi = mid - 1; }
  return s[lo];
}
function alarmOn(path: string, p: PointValue): boolean {
  const r = rp.alarmIf[path];
  if (!r || p.quality !== 'ok' || p.value === null) return false;
  if (r === 'true') return p.value === true;
  if (r === 'false') return p.value === false;
  return r.startsWith('>') && typeof p.value === 'number' && p.value > Number(r.slice(1));
}
function replayValues(m: number): Values {
  const gap = rp.gap[m];
  const out: Values = {};
  for (const [prim, v] of Object.entries(liveValues)) {
    const pts: Record<string, PointValue> = {};
    for (const [k, p] of Object.entries(v.points)) {
      const s = gap ? undefined : at(k, m);
      const isBool = typeof p.value === 'boolean' || rp.alarmIf[k] === 'true' || rp.alarmIf[k] === 'false';
      pts[k] = { ...p, value: !s || s[1] === null ? null : isBool ? s[1] !== 0 : s[1], quality: s ? s[2] : '',
        time: s ? s[3] : '' };
    }
    const alarm = Object.entries(pts).some(([k, p]) => alarmOn(k, p));
    out[prim] = { display: v.display, points: pts,
      status: alarm ? 'alarm' : worst(Object.values(pts).map(p => statusOf(p.quality))) };
  }
  return out;
}
function applyReplay(redraw: boolean) {
  if (!rp.loaded) return;
  setValues(replayValues(Math.floor(rp.minute)));
  const scrub = $('scrub') as HTMLInputElement;
  if (document.activeElement !== scrub) scrub.value = String(Math.floor(rp.minute));
  const m = Math.floor(rp.minute);
  $('rtime').innerHTML = `${esc(when(nowMs()))}` + (rp.gap[m] ? ' <small>nothing recorded</small>' : '');
  if (redraw) { lampColours(); fillCards(); fillTop(); fillDock(); if (selected) fillDetail(); }
}
// the time line: recorded minutes in the accent colour, gaps left grey
function coverage() {
  const stops: string[] = [];
  const n = rp.gap.length;
  for (let i = 0; i < n;) {
    let j = i;
    while (j < n && rp.gap[j] === rp.gap[i]) j++;
    const c = rp.gap[i] ? 'var(--track)' : 'color-mix(in srgb, var(--accent) 45%, transparent)';
    stops.push(`${c} ${(i / n * 100).toFixed(2)}% ${(j / n * 100).toFixed(2)}%`);
    i = j;
  }
  $('cover').style.background = stops.length ? `linear-gradient(to right, ${stops.join(', ')})` : '';
}
function setPlaying(on: boolean) {
  rp.playing = on;
  $('play').textContent = on ? '❚❚' : '▶';
  $('play').setAttribute('aria-label', on ? 'Pause' : 'Play');
  $('play').setAttribute('aria-pressed', String(on));
}
async function setMode(replay: boolean) {
  rp.on = replay;
  for (const b of $('mode').querySelectorAll('button')) b.setAttribute('aria-pressed', String((b.dataset.m === 'replay') === replay));
  $('replay').hidden = !replay;
  if (!replay) {
    setPlaying(false);
    setValues(liveValues);
  } else {
    if (!rp.loaded || Date.now() - rp.fetched > 5 * 60_000) {
      rp.loaded = false;
      $('rtime').textContent = 'loading the history…';
      try { await loadHistory(); } catch (e) { $('rtime').textContent = `history not available: ${(e as Error).message ?? e}`; return; }
      if (!rp.on) return;
    }
    applyReplay(false);
    setPlaying(true);
  }
  lampColours(); fillCards(); fillTop(); fillDock(); if (selected) fillDetail();
}
if (sample) { $('mode').hidden = true; ($('ops-link') as HTMLAnchorElement).href = 'operator.html?sample'; }
$('mode').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (b?.dataset.m) setMode(b.dataset.m === 'replay');
});
$('play').addEventListener('click', () => {
  if (!rp.loaded) return;
  if (!rp.playing && rp.minute >= rp.minutes - 1) rp.minute = Math.max(0, rp.gap.findIndex(g => !g));
  setPlaying(!rp.playing);
  applyReplay(true);
});
$('scrub').addEventListener('input', () => {
  rp.minute = Number(($('scrub') as HTMLInputElement).value);
  applyReplay(true);
});
$('speeds').addEventListener('click', e => {
  const b = (e.target as HTMLElement).closest('button');
  if (!b?.dataset.s) return;
  rp.speed = Number(b.dataset.s);
  for (const x of $('speeds').querySelectorAll('button')) x.setAttribute('aria-pressed', String(x === b));
});

// ---- the loop ----
async function load() {
  try {
    const [usda, json] = await Promise.all([
      fetch(`${base}/view.usda`, { cache: 'no-store' }).then(r => { if (!r.ok) throw new Error(`view.usda ${r.status}`); return r.text(); }),
      fetch(`${base}/values.json`, { cache: 'no-store' }).then(r => { if (!r.ok) throw new Error(`values.json ${r.status}`); return r.json(); }),
    ]);
    liveValues = json as Values;
    if (rp.on) applyReplay(false);
    else setValues(liveValues);
    if (!plant || usda.length !== stageSize) {           // the stage only changes when the plant layer does
      stageSize = usda.length;
      const group = loader.parse(usda, '');
      if (plant) {
        scene.remove(plant);
        plant.traverse(o => { if ((o as THREE.Mesh).isMesh) (o as THREE.Mesh).geometry.dispose(); });
      }
      plant = group;
      scene.add(plant);
      plant.updateMatrixWorld(true);            // world boxes below need it before the first render
      dress(plant);
      buildFlow(plant);
      const box = new THREE.Box3().setFromObject(plant);
      const c = box.getCenter(new THREE.Vector3()), r = box.getBoundingSphere(new THREE.Sphere()).radius;
      sun.position.copy(c).add(new THREE.Vector3(-0.6, 1.4, 0.8).normalize().multiplyScalar(r * 2));
      sun.target.position.copy(c);
      const sc = sun.shadow.camera as THREE.OrthographicCamera;
      sc.left = sc.bottom = -r; sc.right = sc.top = r; sc.near = 0.1; sc.far = r * 4;
      sc.updateProjectionMatrix();
      if (!framed) { viewSize = r * 1.6; resize(); const b = viewBox('all'); frame(b.isEmpty() ? box : b, true); framed = true; }
      const site = plant.getObjectByName('site');
      if (site && !street) {
        street = new THREE.Group();                     // placeholder until the models arrive, so this runs once
        buildStreet(new THREE.Box3().setFromObject(site), import.meta.env.BASE_URL, dark).then(g => {
          street = g; scene.add(g); visibility();
        });
      }
    }
    lastOk = Date.now();
    $('msg').textContent = '';
  } catch (e) {
    if (!plant) $('msg').textContent = sample ? `Sample not found (${e}).` : `Gateway not reachable (${e}). Try ?sample.`;
  }
  lampColours();
  fillCards();
  fillTop();
  fillDock();
  if (selected) fillDetail();
}
let stageSize = 0;

resize();
const clock = new THREE.Clock();
renderer.setAnimationLoop(() => {
  const dt = Math.min(clock.getDelta(), 0.1);
  if (goal.active) {
    goal.t = Math.min(1, goal.t + dt / FLY_S);
    const u = goal.t * goal.t * (3 - 2 * goal.t);                // smoothstep: starts and ends at rest
    const f = goal.from;
    controls.target.lerpVectors(f.target, goal.target, u);
    camera.zoom = Math.exp(THREE.MathUtils.lerp(Math.log(f.zoom), Math.log(goal.zoom), u));
    camera.updateProjectionMatrix();
    const d = f.dir.clone().lerp(goal.dir, u).normalize();
    camera.position.copy(controls.target).addScaledVector(d, 60);
    if (goal.t >= 1) goal.active = false;
  }
  controls.update();
  if (rp.on && rp.playing && rp.loaded) {
    const before = Math.floor(rp.minute);
    rp.minute = Math.min(rp.minutes - 1, rp.minute + dt * rp.speed / 60);
    if (rp.minute >= rp.minutes - 1) setPlaying(false);
    if (Math.floor(rp.minute) !== before) applyReplay(true);
  }
  moveFlow(dt);
  renderer.render(scene, camera);
  placeCards(dt);
});
load();
if (!sample) setInterval(load, EVERY);
