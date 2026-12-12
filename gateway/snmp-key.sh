#!/bin/sh
# Make the SNMPv3 passphrases of an SNMP connection (gateway/snmpcd), on the gateway itself; an existing file is
# kept. Line 1 is the authentication passphrase, line 2 the privacy passphrase (32 random characters each). The
# agent's user needs the same two: on a UPS or PDU card, type them into its SNMPv3 user page; for the field
# simulator, copy the file from a machine that can reach both, without showing it, e.g.
#   ssh <gateway> cat /data/home/qnxuser/gw/etc/secret/ups-1-snmp.key | ssh <sim> 'umask 077 && cat > ups-1-snmp.key'
# For an SNMPv2c connection, put the community alone on line 1 instead (and prefer SNMPv3 where the card has it).
#   gateway/snmp-key.sh [connection, default ups-1-snmp]
# SPDX-License-Identifier: Apache-2.0
set -eu
SECRET=/data/home/qnxuser/gw/etc/secret
KEY=$SECRET/${1:-ups-1-snmp}.key
umask 077
mkdir -p "$SECRET"
chmod 700 "$SECRET"
pass() { od -An -N24 -tx1 /dev/urandom | tr -d ' \n' | cut -c1-32; }
[ -s "$KEY" ] || { pass; pass; } > "$KEY"
chmod 600 "$KEY"
echo "passphrases in $KEY ($(wc -l < "$KEY") lines)"
