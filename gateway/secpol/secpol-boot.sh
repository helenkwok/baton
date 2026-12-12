#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Load the gateway's security policy at boot, called from full_startup.sh just before the gateway starts.
# Off switch: an empty file named secpol-off on the SD card's boot partition (/boot here, FAT: J: on a PC).
# SLM reads type names only from /proc/boot/secpol.bin, so the policy is linked there before it is pushed.
D=/data/secpol
P=$D/gateway-policy.bin
exec >>$D/boot.log 2>&1
echo "== $(date -u +%Y-%m-%dT%H:%M:%SZ) secpol-boot"
if [ -e /boot/secpol-off ]; then echo "/boot/secpol-off present: not loading"; exit 0; fi
if [ -e /proc/boot/secpol.bin ]; then echo "a policy is already linked: not loading"; exit 0; fi
if [ ! -r $P ]; then echo "$P missing: not loading"; exit 0; fi
ln -sPf $P /proc/boot/secpol.bin
echo "ln rc=$?"
$D/secpolpush
rc=$?; echo "secpolpush rc=$rc"
if [ $rc -ne 0 ]; then rm -f /proc/boot/secpol.bin; echo "push failed: link removed, gateway starts without a policy"; fi
exit 0
