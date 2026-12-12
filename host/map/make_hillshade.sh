#!/bin/sh
# Hillshade tiles for the map from JAXA's AW3D30 v4.1 global DSM (1 arcsecond, ~30 m), read straight
# from the JAXA Earth API Cloud-Optimized GeoTIFFs (no account). Run in a GDAL container, e.g.
#   docker run --rm -v "$PWD":/w -w /w ghcr.io/osgeo/gdal:ubuntu-small-3.10.3 sh make_hillshade.sh
# Writes public/tiles/aw3d30-hillshade/{z}/{x}/{y}.png (XYZ, EPSG:3857) for two small areas.
# Terms: https://earth.jaxa.jp/en/data/policy/ (use, modify and distribute with credit to JAXA).
set -e
COG=/vsicurl/https://s3.ap-northeast-1.wasabisys.com/je-pds/cog/v1/JAXA.EORC_ALOS.PRISM_AW3D30.v4.1_global/2024-04/3
OUT=public/tiles/aw3d30-hillshade
TMP=$(mktemp -d)
rm -rf "$OUT"
# name  lon_min lat_min lon_max lat_max  source tile
for area in "adelaide 138.40 -35.15 138.90 -34.75 E138.00-E139.00/E138.00-S35.00-E139.00-S34.00-DSM.tiff" \
            "tokyo    139.55  35.55 139.95  35.80 E139.00-E140.00/E139.00-N35.00-E140.00-N36.00-DSM.tiff"; do
  set -- $area
  gdalwarp -q -t_srs EPSG:3857 -te_srs EPSG:4326 -te "$2" "$3" "$4" "$5" -tr 25 25 -r bilinear \
    "$COG/$6" "$TMP/$1-dsm.tif"
  # multidirectional light; the DSM includes buildings and trees, so cities show as texture
  gdaldem hillshade -q -multidirectional -z 1.5 -compute_edges "$TMP/$1-dsm.tif" "$TMP/$1-hs.tif"
  gdal_translate -q -of VRT -a_nodata 0 "$TMP/$1-hs.tif" "$TMP/$1-hs.vrt"
  gdal2tiles.py -q --xyz -z 9-13 -w none -r average "$TMP/$1-hs.vrt" "$OUT"
done
rm -rf "$TMP"
find "$OUT" -name '*.png' | wc -l
