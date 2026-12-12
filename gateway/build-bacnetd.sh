#!/bin/sh
# Build the gateway's BACnet programs against bacnet-stack master (dab1ea2f2 or later, which builds
# for QNX 8.0 since bacnet-stack/bacnet-stack#1606):
#   bacnetd  BACnet/IP client feeding /dev/bms
#   bacgwd   the gateway's own BACnet/IP device serving /dev/bms points
#   source ~/qnx800/qnxsdp-env.sh
#   gateway/build-bacnetd.sh <bacnet-stack dir> [aarch64le|x86_64]
# SPDX-License-Identifier: Apache-2.0
set -eu
BACNET=$(cd "$1" && pwd)
ARCH=${2:-aarch64le}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$HERE/build/$ARCH"
for app in bacnetd bacgwd; do
    mkdir -p "$BACNET/apps/$app"
    cp "$HERE/$app.c" "$BACNET/apps/$app/main.c"
    cp "$HERE/$app.app.mk" "$BACNET/apps/$app/Makefile"
    # apps/Makefile has no target for these; add one through an extra makefile instead of editing it
    printf '.PHONY: %s\n%s: $(BACNET_LIB_TARGET)\n\t$(MAKE) -B -C $@\n' "$app" "$app" > "$BACNET/apps/$app/extra.mk"
    make -C "$BACNET/apps" -f Makefile -f "$app/extra.mk" BACNET_PORT=qnx CC="qcc -Vgcc_nto$ARCH" \
        BMS_INCLUDE="$HERE" "$app"
    cp "$BACNET/apps/$app/$app" "$HERE/build/$ARCH/$app"
    echo "built $HERE/build/$ARCH/$app"
done
