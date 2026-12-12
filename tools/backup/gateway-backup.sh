#!/usr/bin/env bash
# File backup of the QNX gateway (Raspberry Pi 4) over ssh, secrets left out, newest $KEEP kept.
#
# What it saves: the gateway (binaries, configs, command state, OPC UA/oBIX certificates and trust lists), askd, usdd,
# the security policy, the network script, /data/var/etc, /system/etc (incl. the boot hook startup/full_startup.sh)
# and the boot partition (IFS images, config.txt), plus qnxuser's authorized_keys so ssh works after a restore.
# What it leaves out, by design: password and key files (gw/etc/secret, private keys of oBIX and OPC UA, ssh host
# keys, /system/etc/shadow, the VNC password, the Wi-Fi settings). A restore makes new ones with the gateway's own
# scripts (gateway/*-key.sh, *-users.sh). The QNX OS itself is not saved: restore onto a fresh QNX image.
# The archive is listed after writing; if anything secret-looking is in it, the archive is deleted and it fails.
#
# usage: gateway-backup.sh [dest-dir]        (Git Bash on Windows; ssh host alias "qnx" in ~/.ssh/config)
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

DEST=${1:-//192.168.1.23/temp-storage/liu-pc/keep/qnx-hackathon/gateway-backups}
KEEP=${KEEP:-14}
SSH=${SSH:-/c/Windows/System32/OpenSSH/ssh.exe}
HOST=${HOST:-qnx}

INCLUDE=(
  data/home/qnxuser/gw data/home/qnxuser/lib data/home/qnxuser/.ssh/authorized_keys
  data/askd data/usdd data/secpol data/netcfg data/var/etc
  system/etc boot
)
EXCLUDE=(
  data/home/qnxuser/gw/etc/secret data/home/qnxuser/gw/etc/obix/key.pem
  data/home/qnxuser/gw/etc/opcua/own/private data/home/qnxuser/gw/var/slm-gw.log.1
  data/var/etc/settings/wpa_supplicant.conf
  'system/etc/*shadow*' 'system/etc/ssh/ssh_host_*_key' system/etc/passwd.vncserv system/etc/ssl/private
  'boot/wpa_supplicant.conf*' 'boot/._*' boot/.Spotlight-V100 boot/.fseventsd 'boot/System Volume Information'
)
# anything matching this in the archive listing means a secret got in
SECRET_RE='(^|/)(secret/|[^/]*shadow[^/]*$|passwd\.vncserv$|wpa_supplicant[^/]*$|ssh_host_[a-z0-9]+_key$|private/.|key\.(pem|der)$|[^/]*\.pw$|[^/]*\.key$|mosquitto\.passwd$)'

stamp=$(date +%Y-%m-%d_%H%M)
out="$DEST/gw-$stamp.tar.gz"
mkdir -p "$DEST"
log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$DEST/backup.log"; }

ex=""
for e in "${EXCLUDE[@]}"; do ex+=" --exclude='$e'"; done
log "start $out"
# tar on the Pi (GNU tar 1.35) as root, from /, so every member is relative; files that vanish while it runs
# (logs rotating) are not an error
"$SSH" -o BatchMode=yes -o ConnectTimeout=15 "$HOST" \
  "cd / && sudo -n tar -czf - --warning=no-file-changed --ignore-failed-read $ex ${INCLUDE[*]}" > "$out.part" || {
  rc=$?; [ $rc -eq 1 ] || { log "FAILED: ssh/tar exit $rc"; rm -f "$out.part"; exit 1; }
}
list=$(tar -tzf "$out.part") || { log "FAILED: archive unreadable"; rm -f "$out.part"; exit 1; }
if leak=$(printf '%s\n' "$list" | grep -E "$SECRET_RE"); then
  log "FAILED: secret-looking files in the archive, deleted: $(printf '%s' "$leak" | tr '\n' ' ')"
  rm -f "$out.part"
  exit 1
fi
for must in data/home/qnxuser/gw/etc/points.conf data/home/qnxuser/gw/var/commands.state \
            system/etc/startup/full_startup.sh data/secpol/gateway-policy.bin boot/config.txt; do
  grep -qx -- "$must" <<< "$list" || {           # (not a pipe: with pipefail, grep -q closing it early fails)
    printf '%s\n' "$list" > "$out.failed.list"         # names only, to see what went wrong
    log "FAILED: $must missing ($(printf '%s\n' "$list" | wc -l) entries, listing in $(basename "$out").failed.list)"
    rm -f "$out.part"; exit 1; }
done
mv "$out.part" "$out"
printf '%s\n' "$list" > "${out%.tar.gz}.list"
( cd "$DEST" && sha256sum "$(basename "$out")" > "$(basename "${out%.tar.gz}").sha256" )
log "DONE $(basename "$out"): $(printf '%s\n' "$list" | wc -l) entries, $(du -h "$out" | cut -f1)"

# keep the newest $KEEP
mapfile -t old < <(ls -1 "$DEST"/gw-*.tar.gz 2>/dev/null | sort | head -n -"$KEEP")
for f in "${old[@]}"; do
  b=${f%.tar.gz}
  rm -f "$f" "$b.list" "$b.sha256"
  log "removed old $(basename "$f")"
done
