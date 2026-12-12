// Desk view, first step: is the browser's AR steady enough to put the plant on a desk? As in ViroReact's own web
// harness (web-harness/main.tsx, its AR demo): the plant shows as soon as AR starts, fixed in the world a little
// ahead of where the phone was, and a ViroARPlane moves it onto the first surface the tracker finds; pinch to scale.
// Renders with ViroReact's web renderer (WebAssembly + WebGL2), which tracks with its own camera-and-motion
// tracker, so it needs no WebXR and runs in Safari on iOS as well.
// SPDX-License-Identifier: Apache-2.0
import { StrictMode, useRef, useState } from 'react';
import { createRoot } from 'react-dom/client';
// the web components directly: the package index also pulls in native-only modules
import { ViroARSceneNavigator } from '@reactvision/react-viro/dist/components/AR/ViroARSceneNavigator';
import { ViroARScene } from '@reactvision/react-viro/dist/components/AR/ViroARScene';
import { ViroARPlane } from '@reactvision/react-viro/dist/components/AR/ViroARPlane';
import { ViroAmbientLight } from '@reactvision/react-viro/dist/components/ViroAmbientLight';
import { ViroDirectionalLight } from '@reactvision/react-viro/dist/components/ViroDirectionalLight';
import { ViroBox } from '@reactvision/react-viro/dist/components/ViroBox';
import { ViroNode } from '@reactvision/react-viro/dist/components/ViroNode';
import { ViroText } from '@reactvision/react-viro/dist/components/ViroText';
import { Viro3DObject } from '@reactvision/react-viro/dist/components/Viro3DObject';
import { ViroMaterials } from '@reactvision/react-viro/dist/components/Material/ViroMaterials';
import { ViroTelemetry } from '@reactvision/react-viro/dist/components/Utilities/ViroUsagePing';
import glueUrl from '@reactvision/viro-web-renderer/wasm/viro-web.js?url';
import wasmUrl from '@reactvision/viro-web-renderer/wasm/viro-web.wasm?url';
import dataUrl from '@reactvision/viro-web-renderer/wasm/viro-web.data?url';

// no usage ping to ReactVision: this page runs on a LAN address, which the library does not exempt
ViroTelemetry.setEnabled(false);
// the tracker (tinyvio, a classic script and its WASM) is copied to public/tinyvio by `npm run tinyvio`
(globalThis as { VIRO_SLAM_ASSET_BASE?: string }).VIRO_SLAM_ASSET_BASE = `${import.meta.env.BASE_URL}tinyvio/`;

const webRendererOptions = {
  importGlue: () => import(/* @vite-ignore */ glueUrl),
  locateFile: (p: string) => (p.endsWith('.wasm') ? wasmUrl : p.endsWith('.data') ? dataUrl : p),
};

ViroMaterials.createMaterials({
  plant: { diffuseColor: '#2563eb', lightingModel: 'Blinn' },
});

type Shared = { scale: number; onDesk: boolean; setOnDesk(on: boolean): void; onTracking(s: number): void };

// a little street around the plant, so it reads as a building in a town on the desk: Kenney's City Kit and Car Kit
// (CC0, public/context/README.md). One road tile is 10 cm here; the models are 1 unit per tile, cars 1.8 m per unit.
const MODEL = (f: string) => ({ uri: `${import.meta.env.BASE_URL}context/${f}.glb` });
const TILE = 0.1;
const STREET: [file: string, x: number, z: number, rotY: number, s: number][] = [
  // road-straight runs along its own X axis: the streets north and south of the plant need no turn
  ['roads-road-straight', 0, -TILE, 0, TILE], ['roads-road-straight', 0, TILE, 0, TILE],
  ['roads-road-straight', -TILE, 0, 90, TILE], ['roads-road-straight', TILE, 0, 90, TILE],
  ['roads-road-crossroad', -TILE, -TILE, 0, TILE], ['roads-road-crossroad', TILE, -TILE, 0, TILE],
  ['roads-road-crossroad', -TILE, TILE, 0, TILE], ['roads-road-crossroad', TILE, TILE, 0, TILE],
  ['commercial-building-a', -0.04, -0.2, 0, 0.08], ['commercial-building-g', 0.06, -0.2, 0, 0.08],
  ['commercial-building-skyscraper-a', 0.2, -0.04, -90, 0.08],
  ['suburban-tree-large', -0.2, 0.05, 0, 0.08], ['suburban-tree-large', 0.05, 0.2, 0, 0.08],
  ['car-kit-taxi', -0.03, TILE + 0.022, 90, 0.018], ['car-kit-van', TILE - 0.022, 0.04, 0, 0.018],
];

function Street() {
  return (
    <>
      {STREET.map(([f, x, z, r, s], i) => (
        <Viro3DObject key={i} source={MODEL(f)} type="GLB" position={[x, 0, z]} rotation={[0, r, 0]} scale={[s, s, s]} />
      ))}
    </>
  );
}

// the plant: a 10 cm box standing on its origin, with its name above, in its street
function Plant({ scale }: { scale: number }) {
  return (
    <ViroNode scale={[scale, scale, scale]}>
      <ViroBox position={[0, 0.05, 0]} scale={[0.1, 0.1, 0.1]} materials={['plant']} />
      <ViroText text="Plant" position={[0, 0.14, 0]} scale={[0.1, 0.1, 0.1]} style={{ fontSize: 20, color: '#ffffff' }} />
      <Street />
    </ViroNode>
  );
}

function DeskScene(props: Shared) {
  return (
    <ViroARScene onTrackingUpdated={(s: number) => props.onTracking(s)}>
      <ViroAmbientLight color="#ffffff" intensity={400} />
      <ViroDirectionalLight color="#ffffff" intensity={1000} direction={[0, -1, -0.6]} />
      {/* until a surface is found: fixed in the world, 60 cm ahead of where AR started and a little below */}
      {!props.onDesk && <ViroNode position={[0, -0.25, -0.6]}><Plant scale={props.scale} /></ViroNode>}
      {/* the first horizontal surface of 10 cm or more: the plant stands on it (hidden while none is bound) */}
      <ViroARPlane
        minWidth={0.1}
        minHeight={0.1}
        alignment="Horizontal"
        onAnchorFound={() => props.setOnDesk(true)}
        onAnchorRemoved={() => props.setOnDesk(false)}
      >
        <Plant scale={props.scale} />
      </ViroARPlane>
    </ViroARScene>
  );
}

const TRACKING = ['', 'no tracking', 'tracking limited', 'tracking'];

function App() {
  const [scale, setScale] = useState(1);
  const [onDesk, setOnDesk] = useState(false);
  const [tracking, setTracking] = useState(0);
  const pinch = useRef<{ d: number; s: number } | null>(null);

  // two fingers: scale the plant (0.2× to 10×)
  const spread = (e: React.TouchEvent) => {
    if (e.touches.length !== 2) return null;
    const [a, b] = [e.touches[0], e.touches[1]];
    return Math.hypot(a.clientX - b.clientX, a.clientY - b.clientY);
  };

  return (
    <div
      style={{ position: 'fixed', inset: 0 }}
      onTouchStart={e => { const d = spread(e); if (d) pinch.current = { d, s: scale }; }}
      onTouchMove={e => {
        const d = spread(e);
        if (d && pinch.current) setScale(Math.min(10, Math.max(0.2, pinch.current.s * d / pinch.current.d)));
      }}
      onTouchEnd={e => { if (e.touches.length < 2) pinch.current = null; }}
    >
      <ViroARSceneNavigator
        initialScene={{ scene: DeskScene }}
        viroAppProps={{ scale, onDesk, setOnDesk, onTracking: setTracking }}
        arOptions={{ detectPlanes: true }}
        webRendererOptions={webRendererOptions}
        startLabel="Put the plant on a desk: AR needs your camera and motion sensors."
      />
      {tracking >= 2 && (
        <div id="hint">{`${TRACKING[tracking] ?? ''} · ${onDesk ? 'on the surface' :
          'move the phone slowly over the desk to find it'} · pinch to scale (${scale.toFixed(1)}×)`}</div>
      )}
    </div>
  );
}

createRoot(document.getElementById('root')!).render(<StrictMode><App /></StrictMode>);
