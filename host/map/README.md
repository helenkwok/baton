# Gateway map

A web map of the QNX building gateway: the plant with the live value of every gateway point, and the
Tokyo Cap-and-Trade tenants on Project PLATEAU buildings (where per-tenant metering pays off), over
Overture Maps buildings in 3D.

- MapLibre GL JS 5.24 with two plugins from [opengeos](https://github.com/opengeos) (MIT):
  [maplibre-gl-layer-control](https://github.com/opengeos/maplibre-gl-layer-control) (layer list, opacity)
  and [maplibre-gl-overture-maps](https://github.com/opengeos/maplibre-gl-overture-maps) (Overture themes,
  feature inspection).
- Basemap: [OpenFreeMap](https://openfreemap.org) (OpenStreetMap data, no key).
- Buildings: Overture Maps `buildings` theme, release `2026-10-21.0`, from the official PMTiles distribution.
- Live values: Bento's GeoJSON endpoint (`host/bento`, port 8094), read every 5 s. `/geojson/plant` is the
  site from the point file with the latest state of every point, as the gateway publishes it over MQTT.

## Satellite imagery

Seven raster layers from public agencies, off at start and switched on in the layer list
(`src/imagery.ts`). All load without a key or account; none needs a logo. The terrain tiles are made
by `make_hillshade.sh` (GDAL 3.10.3 container) from JAXA's Cloud-Optimized GeoTIFFs of the JAXA Earth
API; the AW3D30 DSM is a surface model, so buildings and trees are part of it.

| Layer | Source | Resolution, dates | Licence |
| --- | --- | --- | --- |
| Satellite today | NASA GIBS, VIIRS (NOAA-21) true colour | ~375 m, yesterday (UTC) or `?date=YYYY-MM-DD` | NASA data: open (CC0); GIBS acknowledged |
| Satellite 30 m, Adelaide / Tokyo | NASA GIBS, Harmonized Landsat Sentinel-2 (HLS S30) | 30 m, clear days 27 and 28 Oct 2026 | NASA (CC0); contains modified Copernicus Sentinel data |
| Satellite world | NASA GIBS, Blue Marble Next Generation | ~500 m, mosaic | NASA (CC0) |
| Terrain (Adelaide, Tokyo) | JAXA, ALOS World 3D 30 m (AW3D30) v4.1 DSM, as hillshade | 25 m tiles, zoom 9 to 13, in `public/tiles/` | JAXA [Terms of Use of Research Data](https://earth.jaxa.jp/en/data/policy/): use, modify and distribute with credit; "Credit: AW3D30 v4.1 (JAXA)" |
| Satellite cloud-free 2025 (Australia) | Geoscience Australia, DEA GeoMAD (Landsat 8/9) | 30 m, yearly | CC BY 4.0, © Commonwealth of Australia (Geoscience Australia) |
| Satellite mosaic (Japan) | GSI Japan tiles, Landsat-8 mosaic | 30 m | Public Data License 1.0, 出典：国土地理院 |

Checked and left out: Copernicus Data Space and JAXA Himawari (account needed), JAXA Earth API (science
grids, no true-colour tiles), EOX Sentinel-2 cloudless (non-commercial licence for 2018 and later; the
CC BY terms for 2016 appear only in the service description), Himawari on GIBS (terms not confirmed).

## Run

```bash
cd host/map
npm ci
npm run build
npx vite preview --host 0.0.0.0 --port 8095     # or: npm run dev
```

Open `http://<host>:8095/`. The map reads `http://<same host>:8094` by default; other settings:

| URL | Data |
| --- | --- |
| `/?api=http://<bento-host>:8094` | live values from Bento on another host |
| `/?sample` | the recorded sample in `public/sample/`, no gateway needed |

When Bento cannot be reached the map falls back to the sample by itself and says so in the panel.

## Sample data

`public/sample/` holds a recording from 14 Nov 2026 made with `make_sample.py`
(`python3 make_sample.py http://<bento-host>:8094 public/sample`). The Tokyo copies leave out every
tenant that was matched to a building with the help of OpenStreetMap data (and the `osm_check` field), so
the repository holds only CC BY data: 495 tenants on 235 buildings.

## Credits

- Tokyo tenant ratings: Tokyo Metropolitan Government, Cap-and-Trade Program (CC BY 4.0)
- Buildings in Tokyo: Project PLATEAU, MLIT Japan; geocoding: GSI Japan address search
- Buildings elsewhere: Overture Maps Foundation (ODbL, includes OpenStreetMap)
- Basemap: OpenFreeMap, © OpenStreetMap contributors
