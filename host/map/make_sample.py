#!/usr/bin/env python3
"""Record the map's sample data from Bento's GeoJSON endpoint (standard library only).

usage: make_sample.py http://<bento-host>:8094 OUT_DIR

Writes plant.geojson (the live plant as it is now), tokyo-tenant-buildings.geojson and
tokyo-tenant-points.geojson. The Tokyo copies leave out every match that used OpenStreetMap data
(methods containing "osm") and the osm_check field, so the repository copy holds only CC BY data
(Tokyo Cap-and-Trade, PLATEAU, GSI geocoding); OSM-derived data is ODbL.
"""
import json
import os
import sys
import urllib.request


def get(base, layer):
    with urllib.request.urlopen(f'{base}/geojson/{layer}', timeout=30) as r:
        return json.load(r)


def main(base, out):
    os.makedirs(out, exist_ok=True)
    plant = get(base, 'plant')
    points = get(base, 'tokyo-tenant-points')
    buildings = get(base, 'tokyo-tenant-buildings')
    kept, osm_ids = [], set()
    for f in points['features']:
        p = f['properties']
        if 'osm' in str(p.get('method', '')):
            osm_ids.add(p.get('plateau_building_id'))
            continue
        p.pop('osm_check', None)
        kept.append(f)
    clean_ids = {f['properties'].get('plateau_building_id') for f in kept}
    # a building stays if at least one tenant was matched to it without OSM data
    bkept = [f for f in buildings['features'] if f['properties'].get('plateau_building_id') in clean_ids]
    # tenants and ratings of each building again, from the kept matches only
    by_id = {}
    for f in kept:
        p = f['properties']
        by_id.setdefault(p.get('plateau_building_id'), []).append(p)
    for f in bkept:
        mine = by_id[f['properties']['plateau_building_id']]
        f['properties']['tenants'] = sorted({p.get('特定テナント等事業者名称（会社名）', '') for p in mine} - {''})
        f['properties']['ratings'] = sorted({p.get('総合評価', '') for p in mine} - {''})
    note = ' Matches that used OpenStreetMap data are left out of this copy.'
    points['features'], buildings['features'] = kept, bkept
    points['attribution'] = points.get('attribution', '') + note
    buildings['attribution'] = buildings.get('attribution', '') + note
    for name, obj in (('plant', plant), ('tokyo-tenant-points', points), ('tokyo-tenant-buildings', buildings)):
        with open(os.path.join(out, f'{name}.geojson'), 'w', encoding='utf-8', newline='\n') as f:
            json.dump(obj, f, ensure_ascii=False, separators=(',', ':'))
    print(f'plant: {len(plant["points"] if "points" in plant else plant["features"][0]["properties"]["points"])} points; '
          f'tokyo points {len(kept)} (left out {sum(1 for _ in osm_ids)} OSM-assisted buildings), buildings {len(bkept)}')


if __name__ == '__main__':
    main(sys.argv[1].rstrip('/'), sys.argv[2])
