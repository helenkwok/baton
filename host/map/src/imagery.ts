/** Satellite imagery from public agencies, loaded as raster tiles with no key (all off at start).
 *
 *  NASA GIBS: NASA mission data are open (CC0); GIBS asks to be acknowledged. Its URLs are {z}/{y}/{x},
 *  and each layer's maxzoom must match its tile grid (GoogleMapsCompatible_LevelN), or tiles above it fail.
 *  Geoscience Australia (DEA) and GSI Japan: national earth-observation and mapping agencies, CC BY 4.0
 *  and the Japanese Public Data License 1.0 respectively.
 */
import type { Map, RasterSourceSpecification } from 'maplibre-gl';

const GIBS = 'https://gibs.earthdata.nasa.gov/wmts/epsg3857/best';
const GIBS_CREDIT = 'Imagery: NASA Global Imagery Browse Services (GIBS), ESDIS';

/** Yesterday in UTC: the newest day that every VIIRS satellite has (override with ?date=YYYY-MM-DD). */
function yesterday(): string {
  const p = new URLSearchParams(location.search).get('date');
  if (p && /^\d{4}-\d{2}-\d{2}$/.test(p)) return p;
  return new Date(Date.now() - 86400000).toISOString().slice(0, 10);
}

const AUSTRALIA: [number, number, number, number] = [112, -44, 154, -10];
const ADELAIDE: [number, number, number, number] = [137.5, -35.8, 139.6, -33.9];
const JAPAN: [number, number, number, number] = [122, 20, 154, 46];
const TOKYO: [number, number, number, number] = [138.9, 35.1, 140.6, 36.3];

interface Imagery { id: string; name: string; source: RasterSourceSpecification }

export const IMAGERY: Imagery[] = [
  {
    id: 'img-viirs-daily',
    name: 'Satellite today: NASA VIIRS (NOAA-21) true colour, daily',
    source: {
      type: 'raster', tileSize: 256, maxzoom: 9,
      tiles: [`${GIBS}/VIIRS_NOAA21_CorrectedReflectance_TrueColor/default/${yesterday()}/GoogleMapsCompatible_Level9/{z}/{y}/{x}.jpg`],
      attribution: `${GIBS_CREDIT}; VIIRS (NOAA-21), ${yesterday()}`,
    },
  },
  {
    id: 'img-hls-adelaide',
    name: 'Satellite 30 m: NASA HLS Sentinel-2, Adelaide 27 Oct 2026',
    source: {
      type: 'raster', tileSize: 256, maxzoom: 12, bounds: ADELAIDE,
      tiles: [`${GIBS}/HLS_S30_Nadir_BRDF_Adjusted_Reflectance/default/2026-10-27/GoogleMapsCompatible_Level12/{z}/{y}/{x}.png`],
      attribution: `${GIBS_CREDIT}; Harmonized Landsat Sentinel-2 (HLS), contains modified Copernicus Sentinel data 2026`,
    },
  },
  {
    id: 'img-hls-tokyo',
    name: 'Satellite 30 m: NASA HLS Sentinel-2, Tokyo 28 Oct 2026',
    source: {
      type: 'raster', tileSize: 256, maxzoom: 12, bounds: TOKYO,
      tiles: [`${GIBS}/HLS_S30_Nadir_BRDF_Adjusted_Reflectance/default/2026-10-28/GoogleMapsCompatible_Level12/{z}/{y}/{x}.png`],
      attribution: `${GIBS_CREDIT}; Harmonized Landsat Sentinel-2 (HLS), contains modified Copernicus Sentinel data 2026`,
    },
  },
  {
    id: 'img-dea-geomad',
    name: 'Satellite cloud-free 2025: Digital Earth Australia (Landsat), Australia',
    source: {
      type: 'raster', tileSize: 256, minzoom: 7, maxzoom: 14, bounds: AUSTRALIA,
      tiles: ['https://ows.dea.ga.gov.au/wmts?service=WMTS&request=GetTile&version=1.0.0&layer=ga_ls8cls9c_gm_cyear_3' +
        '&style=simple_rgb&format=image/png&tilematrixset=WholeWorld_WebMercator&tilematrix={z}&tilerow={y}&tilecol={x}&time=2025-01-01'],
      attribution: '© Commonwealth of Australia (Geoscience Australia), DEA GeoMAD Landsat 2025 (CC BY 4.0)',
    },
  },
  {
    id: 'img-gsi-landsat',
    name: 'Satellite mosaic: GSI Japan Landsat-8, Japan',
    source: {
      type: 'raster', tileSize: 256, minzoom: 2, maxzoom: 13, bounds: JAPAN,
      tiles: ['https://cyberjapandata.gsi.go.jp/xyz/lndst/{z}/{x}/{y}.png'],
      attribution: '出典：国土地理院 (GSI Japan tiles); Landsat 8 (GSI, TSIC, GEO Grid/AIST; courtesy of the U.S. Geological Survey)',
    },
  },
  {
    id: 'img-aw3d30-hillshade',
    name: 'Terrain: JAXA AW3D30 hillshade, Adelaide and Tokyo',
    source: {
      // made by make_hillshade.sh from JAXA's AW3D30 v4.1 DSM and kept in this repository
      type: 'raster', tileSize: 256, minzoom: 9, maxzoom: 13,
      tiles: [new URL(`${import.meta.env.BASE_URL}tiles/aw3d30-hillshade/{z}/{x}/{y}.png`, location.href).href
        .replace('%7Bz%7D', '{z}').replace('%7Bx%7D', '{x}').replace('%7By%7D', '{y}')],
      attribution: 'Credit: AW3D30 v4.1 (JAXA), hillshade derived from the ALOS World 3D 30 m DSM',
    },
  },
  {
    id: 'img-blue-marble',
    name: 'Satellite world: NASA Blue Marble',
    source: {
      type: 'raster', tileSize: 256, maxzoom: 8,
      tiles: [`${GIBS}/BlueMarble_NextGeneration/default/GoogleMapsCompatible_Level8/{z}/{y}/{x}.jpeg`],
      attribution: `${GIBS_CREDIT}; Blue Marble Next Generation`,
    },
  },
];

/** Adds every imagery layer, hidden, below `beforeId`; returns layer id -> display name. */
export function addImagery(map: Map, beforeId: string): Record<string, string> {
  const names: Record<string, string> = {};
  for (const im of IMAGERY) {
    map.addSource(im.id, im.source);
    const paint = im.id.includes('hillshade') ? { 'raster-opacity': 0.55 } : {};
    map.addLayer({ id: im.id, type: 'raster', source: im.id, layout: { visibility: 'none' }, paint }, beforeId);
    names[im.id] = im.name;
  }
  return names;
}
