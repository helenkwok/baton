#!/bin/sh
# Create the OPC UA users of uagwd with random passwords, on the gateway itself, so the passwords never leave it
# except where you copy them (e.g. into an OPC UA client). Existing passwords are kept; uagwd reads the accounts
# when it starts, so restart it afterwards (slmctl ... "restart opcua-server" or let SLM restart it).
#   gateway/opcua-users.sh [operator ...]
#   gateway/opcua-users.sh -d <user>        remove a user
# A logged-in user may write only over a SignAndEncrypt connection; everyone else is read-only.
# SPDX-License-Identifier: Apache-2.0
set -eu
GW=/data/home/qnxuser/gw
SECRET=$GW/etc/secret
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
if [ "${1:-}" = -d ]; then
    rm -f "$SECRET/opcua-${2:?user}.pw"
    echo "removed OPC UA user $2"
    exit 0
fi
USERS=${*:-operator}
for u in $USERS; do
    case $u in *[!a-z0-9_-]*) echo "bad user name: $u" >&2; exit 2 ;; esac
    [ -s "$SECRET/opcua-$u.pw" ] || od -An -N18 -tx1 /dev/urandom | tr -d ' \n' > "$SECRET/opcua-$u.pw"
    chmod 600 "$SECRET/opcua-$u.pw"
done
echo "OPC UA users: $USERS (passwords in $SECRET/opcua-<user>.pw)"
