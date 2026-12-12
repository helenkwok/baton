// Habitat twin (concept): a low-poly, habitat-style module on the lunar surface, with the same cards as the plant
// twin (value, status, who holds the command). Our own design, not NASA's or ASI's module. View only: the values are
// samples, not read from the gateway. ?tour turns the camera slowly (for the video), ?clean hides the text.
import * as THREE from 'three';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';

const params = new URLSearchParams(location.search);
if (params.has('clean')) document.body.classList.add('clean');
const $ = (id: string) => document.getElementById(id)!;

// ---- scene ----
const renderer = new THREE.WebGLRenderer({ antialias: true });
renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
renderer.setSize(innerWidth, innerHeight);
renderer.shadowMap.enabled = true;
$('view').appendChild(renderer.domElement);
const scene = new THREE.Scene();
scene.background = new THREE.Color(0x000000);
const camera = new THREE.PerspectiveCamera(42, innerWidth / innerHeight, 0.1, 2000);
camera.position.set(7, 6.5, 23);
const controls = new OrbitControls(camera, renderer.domElement);
controls.target.set(0, 2.6, 0);
controls.enableDamping = true;
controls.maxPolarAngle = Math.PI * 0.47;
controls.minDistance = 6;
controls.maxDistance = 60;
controls.autoRotate = params.has('tour');
controls.autoRotateSpeed = 0.6;

// low sun near the South Pole: a few degrees above the horizon, long shadows; little fill (no atmosphere)
const sun = new THREE.DirectionalLight(0xffffff, 3.2);
sun.position.set(-50, 9, 42);
sun.shadow.bias = -0.0004;
sun.shadow.normalBias = 0.04;
sun.castShadow = true;
sun.shadow.mapSize.set(2048, 2048);
Object.assign(sun.shadow.camera, { left: -20, right: 20, top: 20, bottom: -20, near: 1, far: 200 });
scene.add(sun, new THREE.AmbientLight(0xffffff, 0.18));

const flat = (color: number, extra: Partial<THREE.MeshStandardMaterialParameters> = {}) =>
  new THREE.MeshStandardMaterial({ color, flatShading: true, roughness: 0.9, metalness: 0.05, ...extra });
function mesh(geo: THREE.BufferGeometry, mat: THREE.Material, x = 0, y = 0, z = 0): THREE.Mesh {
  const m = new THREE.Mesh(geo, mat);
  m.position.set(x, y, z);
  m.castShadow = m.receiveShadow = true;
  scene.add(m);
  return m;
}

// ground: regolith grey, gently uneven, with a few craters (rim up, bowl down); seeded so every load looks the same
let seed = 7;
const rnd = () => ((seed = (seed * 16807) % 2147483647) / 2147483647);
const ground = new THREE.PlaneGeometry(240, 240, 80, 80);
ground.rotateX(-Math.PI / 2);
const craters = [[-30, -40, 14], [45, -20, 9], [-55, 30, 18], [20, 55, 11], [70, 60, 22], [-14, 16, 4]];
const pos = ground.attributes.position;
for (let i = 0; i < pos.count; i++) {
  const x = pos.getX(i), z = pos.getZ(i);
  let y = (rnd() - 0.5) * 0.35;
  for (const [cx, cz, r] of craters) {
    const d = Math.hypot(x - cx, z - cz) / r;
    if (d < 1) y -= (1 - d * d) * r * 0.22;
    else if (d < 1.35) y += Math.sin((d - 1) / 0.35 * Math.PI) * r * 0.06;
  }
  if (Math.hypot(x, z) < 9) y *= 0.15;                    // the pad under the module is levelled
  pos.setY(i, y);
}
ground.computeVertexNormals();
const g = mesh(ground, flat(0x8d8d8a, { roughness: 1 }));
g.castShadow = false;

// stars
const starPos: number[] = [];
for (let i = 0; i < 900; i++) {
  const t = rnd() * Math.PI * 2, p = Math.acos(rnd() * 0.95), r = 900;
  starPos.push(r * Math.sin(p) * Math.cos(t), r * Math.cos(p), r * Math.sin(p) * Math.sin(t));
}
const stars = new THREE.BufferGeometry();
stars.setAttribute('position', new THREE.Float32BufferAttribute(starPos, 3));
scene.add(new THREE.Points(stars, new THREE.PointsMaterial({ color: 0xffffff, size: 1.4, sizeAttenuation: false })));

// ---- the module: a horizontal pressure vessel on legs, cut open so the racks inside show ----
const R = 2.2, L = 9, CY = 3.2;
const shell = new THREE.CylinderGeometry(R, R, L, 10, 1, true, Math.PI * 0.15, Math.PI * 1.45);
shell.rotateZ(Math.PI / 2);
mesh(shell, flat(0xd9dbe0, { side: THREE.DoubleSide }), 0, CY, 0);
for (const s of [-1, 1]) {
  const cap = new THREE.SphereGeometry(R, 10, 4, 0, Math.PI * 2, 0, Math.PI / 2);
  cap.scale(1, 0.45, 1);
  cap.rotateZ(-s * Math.PI / 2);
  mesh(cap, flat(0xd9dbe0), s * L / 2, CY, 0);
}
mesh(new THREE.BoxGeometry(L - 0.2, 0.12, 3.4), flat(0x6b7280), 0, CY - 1.25, 0);        // floor
for (const x of [-3.4, 3.4]) for (const z of [-1.5, 1.5]) {                                // legs and pads
  mesh(new THREE.CylinderGeometry(0.12, 0.12, CY - 1.3, 6), flat(0x9ca3af), x, (CY - 1.3) / 2, z);
  mesh(new THREE.CylinderGeometry(0.45, 0.5, 0.12, 8), flat(0x9ca3af), x, 0.06, z);
}
// airlock at the -x end, with its hatch
const lock = new THREE.CylinderGeometry(1.15, 1.15, 2.2, 8);
lock.rotateZ(Math.PI / 2);
mesh(lock, flat(0xc7cad1), -L / 2 - 1.6, CY - 0.3, 0);
mesh(new THREE.BoxGeometry(0.1, 1.5, 1.0), flat(0x4b5563), -L / 2 - 2.75, CY - 0.4, 0);
// equipment inside, along the back wall (low-poly boxes and a tank)
const scrubber = mesh(new THREE.BoxGeometry(1.2, 2.0, 0.9), flat(0x3b82f6), -2.8, CY - 0.2, -1.0);
const o2 = mesh(new THREE.CylinderGeometry(0.45, 0.45, 1.9, 8), flat(0x22c55e), -1.2, CY - 0.25, -1.1);
const water = mesh(new THREE.BoxGeometry(1.4, 2.0, 0.9), flat(0x06b6d4), 0.6, CY - 0.2, -1.0);
const crew = mesh(new THREE.BoxGeometry(2.0, 1.0, 1.4), flat(0xa78bfa), 3.0, CY - 0.7, -0.6);
mesh(new THREE.BoxGeometry(2.0, 0.9, 1.4), flat(0xa78bfa), 3.0, CY + 0.5, -0.6);
// outside: solar array on a mast (vertical panels for the low sun), radiator, antenna
const mastX = 1, mastZ = -8;
mesh(new THREE.CylinderGeometry(0.12, 0.15, 7, 6), flat(0x9ca3af), mastX, 3.5, mastZ);
const array = mesh(new THREE.BoxGeometry(0.08, 3.2, 6.5), flat(0x1e3a8a, { metalness: 0.4, roughness: 0.5 }), mastX, 5.4, mastZ);
array.rotation.y = -0.6;
const radiator = mesh(new THREE.BoxGeometry(4.5, 0.06, 1.8), flat(0xf1f5f9), 1.0, CY + R + 0.4, 0.6);
radiator.rotation.x = -0.25;
mesh(new THREE.CylinderGeometry(0.05, 0.05, 1.6, 5), flat(0x9ca3af), -2.5, CY + R + 0.6, 0.3);
mesh(new THREE.ConeGeometry(0.5, 0.35, 8, 1, true), flat(0xe5e7eb, { side: THREE.DoubleSide }), -2.5, CY + R + 1.4, 0.3)
  .rotation.x = Math.PI;

// ---- the cards: sample values, each with a status and, where it is a command, who holds it ----
type Status = 'ok' | 'stale' | 'alarm';
type Card = { at: THREE.Vector3; title: string; big: string; unit: string; sub: string; cmd?: string; status: Status;
  dx: number; dy: number; el?: HTMLElement };
const co2 = 2.1, ppo2 = 151;                                 // sample readings, mmHg
const cards: Card[] = [
  { at: new THREE.Vector3(0, CY + 1.2, 0.5), title: 'Cabin air', big: co2.toFixed(1), unit: 'mmHg CO₂',
    sub: `ppO₂ ${ppo2} mmHg · 101.3 kPa · 22 °C`, status: co2 <= 3 && ppo2 >= 145 && ppo2 <= 155 ? 'ok' : 'alarm',
    dx: -40, dy: -190 },
  { at: scrubber.position.clone(), title: 'CO₂ removal', big: '62', unit: '% fan', sub: 'bed B absorbing',
    cmd: 'priority 8 · crew override · review due', status: 'stale', dx: -260, dy: -60 },
  { at: o2.position.clone(), title: 'Oxygen supply', big: '78', unit: '% tank', sub: 'valve 12 %',
    cmd: 'priority 16 · habitat sequence', status: 'ok', dx: -250, dy: 110 },
  { at: water.position.clone(), title: 'Water recovery', big: '64', unit: '% product water', sub: 'processor running',
    status: 'ok', dx: 60, dy: 120 },
  { at: crew.position.clone(), title: 'Crew quarters', big: '22.4', unit: '°C', sub: 'humidity 46 %', status: 'ok',
    dx: 110, dy: -120 },
  { at: array.position.clone(), title: 'Power', big: '9.6', unit: 'kW solar', sub: 'battery 86 %', status: 'ok',
    dx: 170, dy: -150 },
  { at: new THREE.Vector3(-L / 2 - 1.6, CY - 0.3, 0), title: 'Airlock', big: '101.3', unit: 'kPa',
    sub: 'hatch closed', status: 'ok', dx: -230, dy: -170 },
];
const COLOR: Record<Status, string> = { ok: 'var(--ok)', stale: 'var(--stale)', alarm: 'var(--alarm)' };
for (const c of cards) {
  const el = document.createElement('div');
  el.className = 'card';
  el.innerHTML = `<div class="hd"><span class="dot" style="background:${COLOR[c.status]}"></span>${c.title}</div>` +
    `<div class="big num">${c.big}<small>${c.unit}</small></div><div class="sub num">${c.sub}</div>` +
    (c.cmd ? `<div class="cmd" style="color:${COLOR[c.status]}">${c.cmd}</div>` : '');
  $('cards').appendChild(el);
  c.el = el;
}
const leads = $('leads') as unknown as SVGSVGElement;

function placeCards() {
  let svg = '';
  const v = new THREE.Vector3();
  for (const c of cards) {
    v.copy(c.at).project(camera);
    const behind = v.z > 1;
    const x = (v.x * 0.5 + 0.5) * innerWidth, y = (-v.y * 0.5 + 0.5) * innerHeight;
    const cx = Math.max(8, Math.min(innerWidth - 204, x + c.dx)), cy = Math.max(110, Math.min(innerHeight - 120, y + c.dy));
    c.el!.style.transform = `translate(${cx}px, ${cy}px)`;
    c.el!.classList.toggle('off', behind);
    if (!behind) svg += `<line x1="${x}" y1="${y}" x2="${cx + 98}" y2="${cy + 30}" stroke="var(--lead)" stroke-width="1"/>` +
      `<circle cx="${x}" cy="${y}" r="3" fill="var(--lead)"/>`;
  }
  leads.innerHTML = svg;
}

addEventListener('resize', () => {
  camera.aspect = innerWidth / innerHeight;
  camera.updateProjectionMatrix();
  renderer.setSize(innerWidth, innerHeight);
});
renderer.setAnimationLoop(() => {
  controls.update();
  renderer.render(scene, camera);
  placeCards();
});
