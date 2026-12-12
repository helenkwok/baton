#!/bin/sh
# Start the building gateway under its own SLM instance (runs as root; SLM then drops each
# component to the gateway user). Called once at boot, e.g. from the board's startup script;
# from an ssh session too (nohup keeps SLM running after logout).
# SPDX-License-Identifier: Apache-2.0
GW=/data/home/qnxuser/gw
[ -e /dev/slm-gw ] && exit 0            # already running
mkdir -p $GW/var && chown 1000:1000 $GW/var
# SLM's own messages (-Vv: starts, deaths, restarts; also in slog2) and whatever the components print go to
# var/slm-gw.log; the log of the previous start is kept as slm-gw.log.1.
# The components run as the gateway user, so give them its home, not root's: net-snmp (snmpcd) otherwise looks
# for $HOME/.snmp/mibs inside root's home, which the gateway user may not search (a security policy records that
# as the rarely needed ability iofunc/exec).
export HOME=/data/home/qnxuser
LOG=$GW/var/slm-gw.log
[ -f $LOG ] && mv -f $LOG $LOG.1
echo "start-gateway.sh: $(date -u +%Y-%m-%dT%H:%M:%SZ), uptime $(uptime 2>/dev/null)" >$LOG
nohup /proc/boot/slm -Vv -n /dev/slm-gw -R 10/min $GW/etc/slm-gateway.xml >>$LOG 2>&1 &
