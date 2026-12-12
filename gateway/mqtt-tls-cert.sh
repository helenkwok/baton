#!/bin/sh
# Make the MQTT broker's TLS certificate (port 8883) on the gateway itself; an existing one is kept.
# ECDSA P-256, self-signed: clients pin this certificate (copy the .pem, never the key). The key never leaves
# etc/secret. A post-quantum (ML-DSA) certificate can replace it once the MQTT clients accept one; the key
# exchange is already hybrid (X25519MLKEM768) with OpenSSL 3.5+ clients.
#   gateway/mqtt-tls-cert.sh <gateway address, e.g. 10.0.0.10>
# SPDX-License-Identifier: Apache-2.0
set -eu
ADDR=${1:?usage: mqtt-tls-cert.sh <gateway IP address>}
SECRET=/data/home/qnxuser/gw/etc/secret
KEY=$SECRET/mqtt-tls-key.pem
CERT=$SECRET/mqtt-tls-cert.pem
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
if [ ! -s "$KEY" ] || [ ! -s "$CERT" ]; then
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 825 \
        -subj "/CN=qnx-gateway-mqtt" -addext "subjectAltName=IP:$ADDR" \
        -keyout "$KEY" -out "$CERT" || true
    # the image's openssl command (3.0.20, running on the 3.6.3 library) can crash on exit after writing both
    # files, so check the result rather than the exit status
fi
[ "$(openssl x509 -in "$CERT" -noout -pubkey | openssl sha256)" = \
  "$(openssl pkey -in "$KEY" -pubout | openssl sha256)" ] || { echo "certificate and key do not match" >&2; exit 1; }
chmod 600 "$KEY"
chmod 644 "$CERT"
openssl x509 -in "$CERT" -noout -subject -enddate -fingerprint -sha256
