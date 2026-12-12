#!/bin/sh
# Stop the board console login that holds /dev/ser1 (used here as the field Modbus RTU line).
# Runs as root from the gateway SLM instance; exits 0 if the console is already stopped.
/proc/boot/slmctl -n /dev/slm-init "stop console" >/dev/null 2>&1
exit 0
