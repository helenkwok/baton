// The street around the site: roads, neighbouring buildings, trees and parked cars, so the plot reads as a building in
// a town. Decoration only: none of it is in the gateway's stage (IFC / IFCX / USD) and none of it carries points.
// Models: Kenney's City Kit (Roads, Commercial, Suburban trees) and Car Kit, CC0 (public/context/README.md), toned down
// towards the twin's own greys so the plant stays what the eye goes to.
// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';
import { GLTFLoader } from 'three/addons/loaders/GLTFLoader.js';

const T = 10;          // one road tile: 10 m
const CAR = 1.8;       // Car Kit units to metres (a sedan is 4.6 m long)

type Item = [file: string, x: number, z: number, rotY: number, scale: number | [number, number, number]];

// tiles, buildings and cars around a plot from (x0, z0) to (x1, z1), in world metres (Y up). The camera looks from
// -x/+z, so the tall commercial row stands on the far sides (+x, -z) and low houses on the near sides.
function layout(x0: number, z0: number, x1: number, z1: number): Item[] {
  const it: Item[] = [];
  const ax0 = x0 - T / 2, ax1 = x1 + T / 2, az0 = z0 - T / 2, az1 = z1 + T / 2;     // road centre lines
  // straight tiles between two corners, stretched to fit; road-straight runs along its own X axis
  const run = (a: number, b: number, fixed: number, alongX: boolean) => {
    const n = Math.max(1, Math.round((b - a) / T) - 1), step = (b - a) / (n + 1);
    for (let i = 1; i <= n; i++) {
      const p = a + i * step;
      it.push(['roads-road-straight', alongX ? p : fixed, alongX ? fixed : p, alongX ? 0 : Math.PI / 2, [step, T, T]]);
    }
  };
  run(ax0, ax1, az0, true); run(ax0, ax1, az1, true);
  run(az0, az1, ax0, false); run(az0, az1, ax1, false);
  for (const [x, z] of [[ax0, az0], [ax1, az0], [ax0, az1], [ax1, az1]]) it.push(['roads-road-crossroad', x, z, 0, T]);
  // the streets carry on past the corners, out of the picture
  for (const [x, z, dx, dz] of [[ax0, az0, -1, 0], [ax0, az0, 0, -1], [ax1, az0, 1, 0], [ax1, az0, 0, -1],
    [ax0, az1, -1, 0], [ax0, az1, 0, 1], [ax1, az1, 1, 0], [ax1, az1, 0, 1]]) {
    for (let k = 1; k <= 5; k++) it.push(['roads-road-straight', x + dx * k * T, z + dz * k * T, dx ? 0 : Math.PI / 2, T]);
  }
  // far rows: commercial, fronts to the road
  const shops = ['commercial-building-a', 'commercial-building-g', 'commercial-building-d', 'commercial-building-l',
    'commercial-building-b', 'commercial-building-h', 'commercial-building-skyscraper-a'];
  const tall = ['commercial-building-skyscraper-c', 'commercial-building-l', 'commercial-building-g',
    'commercial-building-skyscraper-a', 'commercial-building-h', 'commercial-building-a'];
  const B = 8;                                         // buildings a little smaller than the road scale
  const zFar = az0 - T / 2 - 5;
  for (let i = 0, x = ax0 + T / 2 + 5; x <= ax1 - T / 2 - 4; x += 10, i++) it.push([shops[i % shops.length], x, zFar, 0, B]);
  const xFar = ax1 + T / 2 + 5;
  for (let i = 0, z = az0 + T / 2 + 5; z <= az1 - T / 2 - 4; z += 11, i++) it.push([tall[i % tall.length], xFar, z, -Math.PI / 2, B]);
  // near sides (towards the camera): only trees, so nothing hides the plot
  const zNear = az1 + T / 2 + 3;
  for (let i = 0, x = ax0 + T / 2 + 4; x <= ax1 - T / 2 - 2; x += 10, i++) it.push([i % 2 ? 'suburban-tree-large' : 'suburban-tree-small', x, zNear, 0, B]);
  const xNear = ax0 - T / 2 - 3;
  for (let i = 0, z = az0 + T / 2 + 4; z <= az1 - T / 2 - 2; z += 10, i++) it.push([i % 2 ? 'suburban-tree-small' : 'suburban-tree-large', xNear, z, 0, B]);
  // street lights along the plot's near edges, and a few parked cars
  for (let x = ax0 + T; x < ax1; x += 2 * T) it.push(['roads-light-square', x, az1 - T * 0.42, 0, T]);
  const lane = T * 0.22;
  it.push(['car-kit-sedan', ax0 + 14, az1 + lane, Math.PI / 2, CAR]);
  it.push(['car-kit-taxi', ax1 - 18, az1 - lane, -Math.PI / 2, CAR]);
  it.push(['car-kit-van', ax0 - lane, az0 + 20, 0, CAR]);
  it.push(['car-kit-delivery', ax1 + lane, az1 - 12, Math.PI, CAR]);
  it.push(['car-kit-sedan', ax0 + 30, az0 - lane, -Math.PI / 2, CAR]);
  return it;
}

// the Kenney colour atlas, faded towards grey (light theme) or dimmed (dark theme), once per texture
function toned(tex: THREE.Texture, dark: boolean, cache: Map<THREE.Texture, THREE.Texture>): THREE.Texture {
  const hit = cache.get(tex); if (hit) return hit;
  const img = tex.image as CanvasImageSource & { width: number; height: number };
  const c = document.createElement('canvas'); c.width = img.width; c.height = img.height;
  const g = c.getContext('2d')!; g.drawImage(img, 0, 0);
  const d = g.getImageData(0, 0, c.width, c.height), p = d.data;
  const mix = 0.6, base = dark ? 70 : 228, k = dark ? 0.45 : 0.55;
  for (let i = 0; i < p.length; i += 4) {
    const l = 0.2126 * p[i] + 0.7152 * p[i + 1] + 0.0722 * p[i + 2];
    for (let j = 0; j < 3; j++) {
      const v = p[i + j] * (1 - mix) + l * mix;            // less colour
      p[i + j] = v * k + base * (1 - k);                    // towards the scene's grey
    }
  }
  g.putImageData(d, 0, 0);
  const t = new THREE.CanvasTexture(c);
  t.colorSpace = tex.colorSpace; t.flipY = tex.flipY; t.magFilter = tex.magFilter; t.minFilter = tex.minFilter;
  cache.set(tex, t);
  return t;
}

export async function buildStreet(site: THREE.Box3, base: string, dark: boolean): Promise<THREE.Group> {
  const group = new THREE.Group();
  group.name = 'street';
  const items = layout(site.min.x, site.min.z, site.max.x, site.max.z);
  const loader = new GLTFLoader();
  const files = [...new Set(items.map(i => i[0]))];
  const models = new Map<string, THREE.Object3D>();
  const cache = new Map<THREE.Texture, THREE.Texture>();
  await Promise.all(files.map(async f => {
    try {
      const g = await loader.loadAsync(`${base}context/${f}.glb`);
      g.scene.traverse(o => {
        const m = o as THREE.Mesh;
        if (!m.isMesh) return;
        m.castShadow = false; m.receiveShadow = true;
        const mat = (m.material as THREE.MeshStandardMaterial).clone();
        if (mat.map) mat.map = toned(mat.map, dark, cache);
        mat.roughness = 0.9; mat.metalness = 0;
        m.material = mat;
      });
      models.set(f, g.scene);
    } catch { /* a missing model leaves a gap, nothing else */ }
  }));
  const y = site.min.y + 0.02;
  for (const [f, x, z, r, s] of items) {
    const m = models.get(f); if (!m) continue;
    const o = m.clone();
    o.position.set(x, y, z); o.rotation.y = r;
    if (typeof s === 'number') o.scale.setScalar(s); else o.scale.set(...s);
    group.add(o);
  }
  group.traverse(o => { o.userData.street = true; });
  return group;
}
