#!/bin/sh
# Create the broker users with random passwords, on the gateway itself, so the passwords never leave it
# except where you copy them (e.g. into Home Assistant). Existing passwords are kept.
#   gateway/mqtt-users.sh [gateway homeassistant openremote bento feeds]
# The password file is rebuilt from the users named, so name every user (or none, for the default list).
# SPDX-License-Identifier: Apache-2.0
set -eu
GW=/data/home/qnxuser/gw
SECRET=$GW/etc/secret
USERS=${*:-gateway homeassistant openremote bento feeds}
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
for u in $USERS; do
    [ -s "$SECRET/$u.pw" ] || od -An -N18 -tx1 /dev/urandom | tr -d ' \n' > "$SECRET/$u.pw"
done
rm -f "$SECRET/mosquitto.passwd"
for u in $USERS; do
    LD_LIBRARY_PATH=$GW/lib "$GW/bin/mosquitto_passwd" -b $( [ -f "$SECRET/mosquitto.passwd" ] || echo -c ) \
        "$SECRET/mosquitto.passwd" "$u" "$(cat "$SECRET/$u.pw")"
done
chmod 600 "$SECRET"/*
echo "users: $USERS (passwords in $SECRET/<user>.pw)"
