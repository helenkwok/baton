#!/bin/sh
# Build uagwd (OPC UA server for /dev/bms points) against an open62541 1.5.10 tree with the QNX patch
# (patches/open62541) and a build of it configured with the OPC UA for BACnet model compiled in:
#   cmake <open62541> -DCMAKE_TOOLCHAIN_FILE=<qnx toolchain> -DCMAKE_SYSTEM_PROCESSOR=aarch64le \
#     -DCMAKE_AR=$QNX_HOST/usr/bin/ntoaarch64-ar -DCMAKE_RANLIB=$QNX_HOST/usr/bin/ntoaarch64-ranlib \
#     -DCMAKE_BUILD_TYPE=Release -DUA_ARCHITECTURE=posix -DUA_NAMESPACE_ZERO=FULL \
#     -DUA_INFORMATION_MODEL_AUTOLOAD=BACnet -DUA_ENABLE_ENCRYPTION=OPENSSL \
#     -DOPENSSL_INCLUDE_DIR=$QNX_TARGET/usr/include \
#     -DOPENSSL_CRYPTO_LIBRARY=$QNX_TARGET/aarch64le/usr/lib/libcrypto.so \
#     -DOPENSSL_SSL_LIBRARY=$QNX_TARGET/aarch64le/usr/lib/libssl.so && make
#
#   source ~/qnx800/qnxsdp-env.sh
#   gateway/build-uagwd.sh <open62541 source dir> <open62541 build dir> [aarch64le|x86_64]
# SPDX-License-Identifier: Apache-2.0
set -eu
SRC=$(cd "$1" && pwd)
BLD=$(cd "$2" && pwd)
ARCH=${3:-aarch64le}
HERE=$(cd "$(dirname "$0")" && pwd)
# an open62541 build with UA_ENABLE_ENCRYPTION=OPENSSL (needed for uagwd writes) links the SDK's OpenSSL 3
SSL=
grep -q "^#define UA_ENABLE_ENCRYPTION_OPENSSL" "$BLD/src_generated/open62541/config.h" && SSL="-lssl -lcrypto"
mkdir -p "$HERE/build/$ARCH"
qcc -Vgcc_nto"$ARCH" -std=gnu11 -O2 -Wall -Wextra -D_QNX_SOURCE \
    -I"$HERE" -isystem "$SRC/include" -isystem "$SRC/plugins/include" -isystem "$BLD/src_generated" \
    "$HERE/uagwd.c" "$BLD/bin/libopen62541.a" $SSL -lslog2 -lsocket -lm \
    -o "$HERE/build/$ARCH/uagwd"
echo "built $HERE/build/$ARCH/uagwd"
