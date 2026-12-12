#!/bin/sh
# Make the key a LoRa radio connection's frames are signed with (HMAC-SHA256), on the gateway itself; an existing
# key is kept. The node needs the same key: copy it from a machine that can reach both, without showing it, e.g.
#   ssh <gateway> cat /data/home/qnxuser/gw/etc/secret/lora-1.key | ssh <node> 'umask 077 && cat > lora-1.key'
#   gateway/lora-key.sh [connection, default lora-1]
# SPDX-License-Identifier: Apache-2.0
set -eu
SECRET=/data/home/qnxuser/gw/etc/secret
KEY=$SECRET/${1:-lora-1}.key
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
[ -s "$KEY" ] || od -An -N32 -tx1 /dev/urandom | tr -d ' \n' > "$KEY"
chmod 600 "$KEY"
echo "key in $KEY ($(wc -c < "$KEY") hex digits)"
