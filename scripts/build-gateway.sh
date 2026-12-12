#!/bin/sh
# Build the whole gateway for QNX 8.0 and pack an install tarball.
# Run on a Linux host with QNX SDP 8.0, from the repository root:
#   source ~/qnx800/qnxsdp-env.sh
#   scripts/build-gateway.sh <bacnet-stack master, dab1ea2f2 or later> [aarch64le|x86_64] [site.json]
# With O6_SRC and O6_BUILD set (open62541 source and a build of it with the BACnet model, see
# gateway/build-uagwd.sh), the OPC UA server uagwd is built and packed too. With USD_ROOT set (OpenUSD core for
# QNX, ports/openusd/build.sh), usdd is built and packed as usdd/ (bin/usdd, etc/demo-plant.usda and
# connections.conf, lib/ with the USD libraries, their plugInfo files and libtbb): unpack it into /data/usdd as
# root, like askd/.
# The oBIX library's host tests run first if a host compiler with libxml2 and OpenSSL headers is there
# (otherwise: obix/test-in-docker.sh).
# Output: build/gateway-<arch>.tar with bin/ (bmsd, bmsctl, bmslat, modbusd, bacnetd, bacgwd, mqttd, weatherd, forecastd, mbgwd, ctrld, lorad, ttsd,
# obixd, snmpcd, mbusd, knxcd, the SDP's USB serial driver devc-serusb, scripts), etc/ (points.conf,
# connections.conf, modbus-map.conf, slm-gateway.xml) and lib/ (libmodbus, libmosquitto, libnetsnmp, libmbus). Unpack it into
# /data/home/qnxuser/gw on the target. The question service is packed apart, as askd/ (bin/askd, etc/ask.conf,
# points.conf, connections.conf, router-v1.qgr): unpack it into /data/askd as root (root-owned, readable by all),
# because askd runs as a user outside bmsd's writers group (slm-gateway.xml). libmodbus, mosquitto, net-snmp and libmbus are the qnx-ports builds (build-files, or
# ports/ here), installed into $QNX_TARGET.
# SPDX-License-Identifier: Apache-2.0
set -eu
BACNET=${1:?usage: build-gateway.sh <bacnet-stack dir> [arch] [site.json]}
ARCH=${2:-aarch64le}
SITE=${3:-points/site.local.json}
[ -f "$SITE" ] || SITE=points/site.example.json
: "${QNX_TARGET:?source qnxsdp-env.sh first}"

python3 -m unittest discover -s tools/pointgen -q
if pkg-config --exists libxml-2.0 2>/dev/null && [ -f /usr/include/openssl/ssl.h ]; then
    env -u CC make -s -C obix test
else
    echo "obix host tests skipped (no libxml2/OpenSSL headers here; run obix/test-in-docker.sh)"
fi
if command -v gcc >/dev/null 2>&1; then
    env -u CC make -s -C gateway test          # question service: router parity, tools on a recorded snapshot
else
    echo "question service host tests skipped (no gcc here)"
fi
python3 tools/pointgen/pointgen.py points/demo-plant.csml.json --site "$SITE" --out build/points
make -C gateway ARCH="$ARCH"
sh gateway/build-bacnetd.sh "$BACNET" "$ARCH" >/dev/null
UAGWD=
if [ -n "${O6_SRC:-}" ] && [ -n "${O6_BUILD:-}" ]; then
    sh gateway/build-uagwd.sh "$O6_SRC" "$O6_BUILD" "$ARCH" >/dev/null
    UAGWD=gateway/build/"$ARCH"/uagwd
fi

STAGE=build/stage-$ARCH
rm -rf "$STAGE" && mkdir -p "$STAGE/bin" "$STAGE/etc" "$STAGE/lib" "$STAGE/var"
cp gateway/build/"$ARCH"/bmsd gateway/build/"$ARCH"/bmsctl gateway/build/"$ARCH"/bmslat gateway/build/"$ARCH"/modbusd \
   gateway/build/"$ARCH"/bacnetd gateway/build/"$ARCH"/bacgwd gateway/build/"$ARCH"/mqttd gateway/build/"$ARCH"/weatherd gateway/build/"$ARCH"/forecastd gateway/build/"$ARCH"/mbgwd gateway/build/"$ARCH"/ctrld \
   gateway/build/"$ARCH"/lorad gateway/build/"$ARCH"/ttsd gateway/build/"$ARCH"/obixd gateway/obix-users.sh \
   gateway/build/"$ARCH"/snmpcd gateway/snmp-key.sh gateway/build/"$ARCH"/mbusd gateway/build/"$ARCH"/knxcd \
   "$QNX_TARGET/$ARCH"/sbin/devc-serusb gateway/lora-key.sh \
   $UAGWD ${UAGWD:+gateway/opcua-users.sh} gateway/free-ser1.sh gateway/start-gateway.sh "$STAGE/bin/"
# mosquitto 2.0 from qnx-ports (build-files/ports/mosquitto): broker and command-line clients
cp "$QNX_TARGET/$ARCH"/usr/local/sbin/mosquitto "$QNX_TARGET/$ARCH"/usr/local/bin/mosquitto_sub \
   "$QNX_TARGET/$ARCH"/usr/local/bin/mosquitto_pub "$QNX_TARGET/$ARCH"/usr/local/bin/mosquitto_passwd \
   gateway/mqtt-users.sh "$STAGE/bin/"
cp build/points/points.conf build/points/override-release.conf build/points/connections.conf build/points/mqtt.conf build/points/ha-discovery.conf \
   build/points/bacnet-objects.conf build/points/modbus-map.conf gateway/slm-gateway.xml gateway/mosquitto.conf gateway/mosquitto.acl "$STAGE/etc/"
cp -P "$QNX_TARGET/$ARCH"/usr/local/lib/libmodbus.so* "$QNX_TARGET/$ARCH"/usr/local/lib/libmosquitto.so* \
   "$QNX_TARGET/$ARCH"/usr/local/lib/libnetsnmp.so "$QNX_TARGET/$ARCH"/usr/local/lib/libnetsnmp.so.45 \
   "$QNX_TARGET/$ARCH"/usr/local/lib/libmbus.so "$QNX_TARGET/$ARCH"/usr/local/lib/libmbus.so.0 "$STAGE/lib/"
mkdir -p "$STAGE/askd/bin" "$STAGE/askd/etc"
cp gateway/build/"$ARCH"/askd "$STAGE/askd/bin/"
cp build/points/ask.conf build/points/points.conf build/points/connections.conf tools/router/router-v1.qgr \
   "$STAGE/askd/etc/"
USDD=
if [ -n "${USD_ROOT:-}" ]; then
    make -C gateway ARCH="$ARCH" usdd USD_ROOT="$USD_ROOT"
    mkdir -p "$STAGE/usdd/bin" "$STAGE/usdd/etc" "$STAGE/usdd/lib"
    cp gateway/build/"$ARCH"/usdd "$STAGE/usdd/bin/"
    cp build/points/demo-plant.usda build/points/connections.conf "$STAGE/usdd/etc/"
    cp -RP "$USD_ROOT"/lib/. "$STAGE/usdd/lib/"
    cp -RP "$USD_ROOT"/plugin "$STAGE/usdd/"
    # libtbb only: with libtbbmalloc present every USD program hangs at load on QNX (qnx-ports/build-files#344)
    cp -P "$QNX_TARGET/$ARCH"/usr/local/lib/libtbb.so* "$STAGE/usdd/lib/"
    rm -f "$STAGE"/usdd/lib/libtbbmalloc*
    USDD=usdd
fi
tar cf build/gateway-"$ARCH".tar -C "$STAGE" bin etc lib var askd $USDD
echo "build/gateway-$ARCH.tar (site settings from $SITE)"
