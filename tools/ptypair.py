#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Virtual null-modem: two ptys whose masters are relayed to each other.
# Slaves are linked at /tmp/ttyV0 and /tmp/ttyV1. Runs until killed.
import os, select, tty
m0, s0 = os.openpty(); m1, s1 = os.openpty()
for s in (s0, s1):
    tty.setraw(s)
for link, s in (("/tmp/ttyV0", s0), ("/tmp/ttyV1", s1)):
    try: os.unlink(link)
    except FileNotFoundError: pass
    os.symlink(os.ttyname(s), link)
print("ready", os.ttyname(s0), os.ttyname(s1), flush=True)
peer = {m0: m1, m1: m0}
while True:
    r, _, _ = select.select([m0, m1], [], [])
    for m in r:
        try: data = os.read(m, 4096)
        except OSError: continue
        if data: os.write(peer[m], data)
