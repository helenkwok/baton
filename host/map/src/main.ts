import maplibregl, { type GeoJSONSource, type Map } from 'maplibre-gl';
import 'maplibre-gl/dist/maplibre-gl.css';
import { Protocol } from 'pmtiles';
import { LayerControl } from 'maplibre-gl-layer-control';
import 'maplibre-gl-layer-control/style.css';
import { OvertureMapsControl } from 'maplibre-gl-overture-maps';
import 'maplibre-gl-overture-maps/style.css';
import './style.css';
import { API, ATTRIBUTION, BASEMAP, OVERTURE_BUILDINGS, OVERTURE_RELEASE, POLL_MS, SAMPLE_ONLY, VIEWS } from './config';
import { addImagery } from './imagery';
import { RATINGS, renderPlant, renderTokyo, renderTokyoIntro, type PlantFeature } from './panel';

const protocol = new Protocol();
maplibregl.addProtocol('pmtiles', protocol.tile);

let live = !SAMPLE_ONLY;
const url = (layer: string) => (live ? `${API}/geojson/${layer}` : `${import.meta.env.BASE_URL}sample/${layer}.geojson`);

async function load(layer: string): Promise<GeoJSON.FeatureCollection> {
  try {
    const r = await fetch(url(layer), { cache: 'no-store' });
    if (!r.ok) throw new Error(`${r.status}`);
    return await r.json();
  } catch (e) {
    if (!live) throw e;
    live = false;                                   // gateway stack not reachable: use the recorded sample
    return load(layer);
  }
}

const map: Map = new maplibregl.Map({
  container: 'map',
  style: BASEMAP,
  center: [138.6, -34.93],
  ...VIEWS.plant,
  attributionControl: { compact: false, customAttribution: ATTRIBUTION },
  hash: false,
});
map.addControl(new maplibregl.NavigationControl({ visualizePitch: true }), 'top-right');
map.addControl(new maplibregl.ScaleControl(), 'bottom-right');

function hideBasemapBuildings() {
  for (const l of map.getStyle().layers ?? []) {
    if (l.id.includes('building')) map.setLayoutProperty(l.id, 'visibility', 'none');
  }
}

function addOvertureBuildings() {
  map.addSource('bldg-overture', { type: 'vector', url: OVERTURE_BUILDINGS, attribution: '' });
  map.addLayer({
    id: 'bldg-overture-3d',
    type: 'fill-extrusion',
    source: 'bldg-overture',
    'source-layer': 'building',
    minzoom: 13,
    filter: ['!=', ['get', 'is_underground'], true],
    paint: {
      'fill-extrusion-color': '#c9cdd3',
      'fill-extrusion-height': ['coalesce', ['get', 'height'], ['*', ['coalesce', ['get', 'num_floors'], 2], 3.2], 6],
      'fill-extrusion-base': ['coalesce', ['get', 'min_height'], 0],
      'fill-extrusion-opacity': 0.85,
    },
  });
}

function addTokyo(buildings: GeoJSON.FeatureCollection, points: GeoJSON.FeatureCollection) {
  map.addSource('tokyo-buildings', { type: 'geojson', data: buildings });
  map.addSource('tokyo-points', { type: 'geojson', data: points });
  map.addLayer({
    id: 'tokyo-tenant-buildings',
    type: 'fill-extrusion',
    source: 'tokyo-buildings',
    paint: {
      // best tenant rating in the building (S, then AAA, AA, A); checked in that order on purpose,
      // because "AA評価" is also a substring of "AAA評価"
      'fill-extrusion-color': ['case', ...RATINGS.flatMap(([r, c]) => [['in', r, ['to-string', ['get', 'ratings']]], c]),
        '#b8b8b8'] as maplibregl.ExpressionSpecification,
      'fill-extrusion-height': ['coalesce', ['get', 'measured_height_m'], ['*', ['to-number', ['get', 'storeys'], 3], 3.5]],
      'fill-extrusion-opacity': 0.95,
    },
  });
  map.addLayer({
    id: 'tokyo-tenant-points',
    type: 'circle',
    source: 'tokyo-points',
    maxzoom: 14,
    paint: { 'circle-radius': 3.5, 'circle-color': '#e07b39', 'circle-stroke-color': '#fff', 'circle-stroke-width': 1 },
  });
  map.on('click', 'tokyo-tenant-buildings', (e) => {
    const f = e.features?.[0];
    if (f) renderTokyo(f.properties as Record<string, unknown>);
  });
}

function addPlant(plant: GeoJSON.FeatureCollection) {
  map.addSource('plant', { type: 'geojson', data: plant });
  map.addLayer({
    id: 'plant-site',
    type: 'circle',
    source: 'plant',
    paint: {
      'circle-radius': 11,
      'circle-color': '#d4402b',
      'circle-stroke-color': '#fff',
      'circle-stroke-width': 3,
    },
  });
  map.addLayer({
    id: 'plant-label',
    type: 'symbol',
    source: 'plant',
    layout: { 'text-field': ['get', 'name'], 'text-offset': [0, 1.6], 'text-size': 13, 'text-anchor': 'top' },
    paint: { 'text-halo-color': '#fff', 'text-halo-width': 1.5, 'text-color': '#222' },
  });
}

async function refreshPlant() {
  const plant = await load('plant');
  (map.getSource('plant') as GeoJSONSource | undefined)?.setData(plant);
  renderPlant(plant.features[0] as PlantFeature, live);
}

map.on('load', async () => {
  hideBasemapBuildings();
  // imagery above the basemap's areas and roads, below its labels
  const firstLabel = map.getStyle().layers?.find((l) => l.type === 'symbol')?.id;
  const imagery = firstLabel ? addImagery(map, firstLabel) : {};
  addOvertureBuildings();
  const plant = await load('plant');
  addPlant(plant);
  const center = (plant.features[0].geometry as GeoJSON.Point).coordinates as [number, number];
  map.jumpTo({ center });
  renderPlant(plant.features[0] as PlantFeature, live);
  try {
    addTokyo(await load('tokyo-tenant-buildings'), await load('tokyo-tenant-points'));
  } catch {
    /* Tokyo layers are optional */
  }
  map.addControl(new LayerControl({
    collapsed: true,
    layers: ['plant-site', 'bldg-overture-3d', 'tokyo-tenant-buildings', 'tokyo-tenant-points', ...Object.keys(imagery)],
    layerStates: {
      ...Object.fromEntries(Object.entries(imagery).map(([id, name]) => [id, { visible: false, opacity: 1, name }])),
      'plant-site': { visible: true, opacity: 1, name: 'Gateway plant (live)' },
      'bldg-overture-3d': { visible: true, opacity: 0.85, name: 'Buildings (Overture)' },
      'tokyo-tenant-buildings': { visible: true, opacity: 0.95, name: 'Tokyo tenant buildings (PLATEAU)' },
      'tokyo-tenant-points': { visible: true, opacity: 1, name: 'Tokyo rated tenants' },
    },
  }), 'top-left');
  map.addControl(new OvertureMapsControl({ collapsed: true, release: OVERTURE_RELEASE, visibleThemes: [] }), 'top-right');
  for (const b of document.querySelectorAll<HTMLButtonElement>('[data-fly]')) {
    b.addEventListener('click', () => {
      const which = b.dataset.fly as 'plant' | 'tokyo';
      document.getElementById('plant')!.hidden = which !== 'plant';
      document.getElementById('tokyo')!.hidden = which !== 'tokyo';
      if (which === 'tokyo') renderTokyoIntro();
      map.flyTo(which === 'plant' ? { center, ...VIEWS.plant } : VIEWS.tokyo);
    });
  }
  setInterval(() => void refreshPlant(), POLL_MS);
});
