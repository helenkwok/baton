/** Settings, from the page URL where it makes sense:
 *  ?api=http://host:8094   Bento's GeoJSON endpoint (live gateway values)
 *  ?sample                 use the recorded sample in public/sample/ instead (no gateway needed)
 */
const params = new URLSearchParams(location.search);

export const API = params.get('api') ?? `${location.protocol}//${location.hostname}:8094`;
export const SAMPLE_ONLY = params.has('sample');
export const POLL_MS = 5000;

/** OpenFreeMap: OpenStreetMap vector tiles, no key, attribution text only. */
export const BASEMAP = 'https://tiles.openfreemap.org/styles/positron';

/** Overture Maps buildings (PMTiles from the official distribution), pinned release. */
export const OVERTURE_RELEASE = '2026-10-21.0';
export const OVERTURE_BUILDINGS =
  `pmtiles://https://overturemaps-extras-us-west-2.s3.us-west-2.amazonaws.com/tiles/${OVERTURE_RELEASE}/buildings.pmtiles`;

export const VIEWS = {
  plant: { zoom: 16.5, pitch: 55, bearing: -20 },
  tokyo: { center: [139.755, 35.68] as [number, number], zoom: 12.6, pitch: 50, bearing: 15 },
};

/** The basemap style brings its own OpenFreeMap / OpenStreetMap credit. */
export const ATTRIBUTION = [
  'Buildings: <a href="https://overturemaps.org">Overture Maps Foundation</a> (ODbL, includes OpenStreetMap)',
  'Tokyo: Tokyo Metropolitan Government Cap-and-Trade Program (CC BY 4.0), Project PLATEAU (MLIT Japan), GSI Japan',
].join(' | ');
