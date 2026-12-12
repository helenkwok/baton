#!/bin/sh
# Create the oBIX accounts of obixd with random passwords, on the gateway itself, so the passwords never leave it
# except where you copy them (e.g. into an oBIX client). Existing passwords are kept; obixd reads the accounts
# when it starts, so restart it afterwards (slmctl -n /dev/slm-gw "restart obix-server").
#   gateway/obix-users.sh [operator ...]        accounts that may read and write (at obixd's write priority)
#   gateway/obix-users.sh -r [viewer ...]       read-only accounts
#   gateway/obix-users.sh -d <user>             remove an account
# Every request to obixd needs a login; the passwords travel only inside TLS.
# SPDX-License-Identifier: Apache-2.0
set -eu
GW=/data/home/qnxuser/gw
SECRET=$GW/etc/secret
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
case "${1:-}" in
-d)
    rm -f "$SECRET/obix-rw-${2:?user}.pw" "$SECRET/obix-ro-$2.pw"
    echo "removed oBIX account $2"
    exit 0 ;;
-r)
    shift
    KIND=ro
    USERS=${*:-viewer} ;;
*)
    KIND=rw
    USERS=${*:-operator} ;;
esac
for u in $USERS; do
    case $u in *[!a-z0-9_-]*|'') echo "bad user name: $u (lower-case letters, digits, - and _)" >&2; exit 2 ;; esac
    other=rw
    [ "$KIND" = rw ] && other=ro
    if [ -e "$SECRET/obix-$other-$u.pw" ]; then
        echo "$u already exists as a $other account; remove it first (-d $u)" >&2
        exit 2
    fi
    [ -s "$SECRET/obix-$KIND-$u.pw" ] || od -An -N18 -tx1 /dev/urandom | tr -d ' \n' > "$SECRET/obix-$KIND-$u.pw"
    chmod 600 "$SECRET/obix-$KIND-$u.pw"
done
echo "oBIX accounts ($KIND): $USERS (passwords in $SECRET/obix-$KIND-<user>.pw)"
