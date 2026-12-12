#!/bin/sh
# Set up and start the host-side pipelines (compose.yaml) in this folder.
#   ./setup.sh GATEWAY        GATEWAY = host name or address of the QNX gateway's MQTT broker
# Writes .env with random passwords on first run (mode 600; the passwords are never printed), starts QuestDB,
# creates the history table (schema.sql) and starts Bento once the MQTT password of the gateway user "bento" is in
# .env. That password stays on the gateway until you copy it, from a machine that can reach both, with:
#   ssh <gateway> cat /data/home/qnxuser/gw/etc/secret/bento.pw |
#     ssh <this host> 'cd <this folder> && umask 077 && printf "MQTT_PASSWORD=%s\n" "$(cat)" >> .env'
# The outside feeds (container feeds) start once FEEDS_MQTT_PASSWORD, from the gateway's feeds.pw, is there too:
#   ssh <gateway> cat /data/home/qnxuser/gw/etc/secret/feeds.pw |
#     ssh <this host> 'cd <this folder> && umask 077 && printf "FEEDS_MQTT_PASSWORD=%s\n" "$(cat)" >> .env'
# Needs map-points.json (pointgen) and layers/ next to this script; the twin updater needs the models from pointgen
# in twin/ (see the end of this script). Safe to run again.
# Bento reads map-points.json only when it starts: after a change to the point list, copy the new file over the old
# one (cp, not mv, so the container still sees it) and run: docker compose restart bento
# SPDX-License-Identifier: Apache-2.0
set -eu
[ $# -eq 1 ] || { echo "usage: $0 GATEWAY" >&2; exit 2; }
cd "$(dirname "$0")"
umask 077
for f in compose.yaml schema.sql streams/history.yaml streams/map.yaml streams/feed-aemo.yaml streams/feed-air-quality.yaml streams/twin.yaml map-points.json; do
    [ -s "$f" ] || { echo "missing $f" >&2; exit 1; }
done
mkdir -p layers twin
if [ ! -s .env ]; then
    {
        echo "QDB_HTTP_USER=admin"
        echo "QDB_HTTP_PASSWORD=$(openssl rand -hex 16)"
        echo "QDB_PG_USER=admin"
        echo "QDB_PG_PASSWORD=$(openssl rand -hex 16)"
        echo "QDB_RO_USER=reader"
        echo "QDB_RO_PASSWORD=$(openssl rand -hex 16)"
    } > .env
fi
chmod 600 .env
if grep -q '^MQTT_HOST=' .env; then
    sed -i "s|^MQTT_HOST=.*|MQTT_HOST=$1|" .env
else
    echo "MQTT_HOST=$1" >> .env
fi

docker compose up -d questdb
# basic-auth credentials go to curl on stdin, so they do not show in the process list
auth() { sed -n 's/^QDB_HTTP_USER=\(.*\)/user = "\1:/p; s/^QDB_HTTP_PASSWORD=\(.*\)/\1"/p' .env | tr -d '\n'; echo; }
i=0
until auth | curl -sf -K - -o /dev/null -G --data-urlencode 'query=SELECT 1' http://127.0.0.1:9000/exec; do
    i=$((i + 1))
    [ $i -lt 60 ] || { echo "QuestDB did not answer on port 9000" >&2; exit 1; }
    sleep 1
done
auth | curl -sf -K - -o /dev/null -G --data-urlencode "query=$(grep -v '^--' schema.sql)" http://127.0.0.1:9000/exec
echo "table bms_state ready"

if grep -q '^MQTT_PASSWORD=.' .env; then
    docker compose up -d bento
    echo "Bento started: GeoJSON on port 8094 (/geojson/plant), QuestDB console on port 9000 (user admin)"
else
    echo "Bento not started: copy the MQTT password of the gateway user bento into .env (see the top of $0), then run $0 again"
fi
if grep -q '^FEEDS_MQTT_PASSWORD=.' .env; then
    docker compose up -d feeds
    echo "Feeds started: AEMO SA1 price and demand, Open-Meteo air quality -> gateway"
else
    echo "Feeds not started: copy the MQTT password of the gateway user feeds into .env as FEEDS_MQTT_PASSWORD (as for bento), then run $0 again"
fi
if ls twin/*-state.ifc.in twin/*-state.ifcx.in >/dev/null 2>&1; then
    docker compose up -d twin
    echo "Twin updater started: the building model with live point states on port 8093 (/twin/<site>-state.ifc, .ifcx)"
else
    echo "Twin updater not started: copy pointgen's <site>.ifc, <site>.ifcx, <site>-state.ifc.in and <site>-state.ifcx.in into twin/, then run $0 again"
fi
