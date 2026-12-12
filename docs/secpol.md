# Security policy (QNX secpol)

The gateway runs under a QNX 8.0 security policy: each component has its own type with only the abilities it
uses, and may connect only to the resource managers it needs. `gateway/secpol/gateway-policy.txt` is the
policy, `gateway/secpol/secpol-boot.sh` loads it at boot.

## What the policy enforces

- **Types per component.** `slm-gateway.xml` starts every component under its own type (`<SLM:type>`), named after
  the component: `bmsd_t`, `modbus_tcp_t`, `opcua_server_t`, `askd_t` and so on (22 types; `hw-reset-1` and `hw-plant-1`
  share `flow_loop_1_t` so no policy change was needed when adding those `ctrld` instances).
- **Who may reach `/dev/bms`.** Only types with `channel_connect:bmsd_t` may open points. `askd`'s `/dev/ask` is
  reachable only from types that have `channel_connect:askd_t`. A weather client cannot reach `/dev/ask`, for example.
- **Which paths a server may register.** `bmsd_t` may attach any path under `/dev/bms` (`/dev/bms/...`), so a
  point added to the point file needs no policy change. No other type has an attach rule there. The USB serial driver
  may attach only `/dev/serusb1`.
- **Network.** Only the 16 types that talk to the network may create sockets. `bmsd`, the control loop, Modbus RTU,
  LoRa and the serial helpers get `EPERM` from `socket()`.
- **Abilities.** Every type gets only what the recording saw it use. For example, `flow_loop_1_t` gets
  `mem_lock` and `high_resolution_timer`, `modbus_server_t` gets `setuid:1000`/`setgid:1000` to drop to the
  gateway user, and `nonroot` lets the unprivileged components keep them.

Board services (drivers, `sshd`, the board's own SLM) stay at type `default`.

## How it was made

1. **Recording.** `secpolgenerate -u` recorded the running gateway for 3 hours: every type, ability and
   connection used, with nothing refused.
2. **Review**, with three changes from the recording:
   - **`snmpcd`.** It asked for `iofunc/exec` because it searched `$HOME/.snmp` inside root's home. Fixed at the
     cause instead: `start-gateway.sh` sets `HOME` to the gateway user's home.
   - **ssh shells (type `default`)** may connect to `bmsd_t` and `askd_t`, so operators can read points.
     See the gaps below.
   - **`bmsd`'s `allow_attach` rule.** The recording listed each point path, and `secpolgenerate` stops at 50
     paths per type while `bmsd` registers 65. The policy allows `/dev/bms/...` instead.
3. **Testing on the Pi.** These are the things the recording could not show:
   - **SLM and libsecpol read type names only from `/proc/boot/secpol.bin`.** A policy kept elsewhere must be
     linked there (`ln -sP`) before it is pushed. Once a policy is active, the link is refused.
   - **io-sock treats every typed process as jailed.** It refuses `socket()` with `EPERM` unless the type has
     io-sock's own ability `network/jailroot`, declared in the policy with `ability network/jailroot;`.
     QNX's default abilities do not help, nor do io-sock's other `network/*` abilities. The recording missed
     this because io-sock had loaded the real policy library at boot. The QNX documentation does not mention
     it. Despite its name, the ability does not give root: it lets the process use the board's network stack.

Checked with the policy loaded at boot:
- all 21 gateway processes run;
- 62 of 65 points are ok (the three LoRaWAN leak points wait for an uplink);
- MCP answers through `askd`, and `usdd` serves the stage;
- `on -T weather_t` is refused `/dev/ask` but reads `/dev/bms`;
- `on -T bmsd_t` is refused a socket;
- a test program run with `on -T bmsd_t` may register `/dev/bms/zz-test/probe`, a path not in the point file,
  but is refused `/dev/zz-probe`; with `on -T askd_t` it is refused `/dev/bms/zz-test/probe`;
- with the same policy loaded at runtime earlier, a 1-hour watch showed no restarts.

## Install

```sh
secpolcompile -m -o gateway-policy.bin gateway/secpol/gateway-policy.txt    # on the build host (QNX SDP 8.0)
# on the Pi, as root:
mkdir -p /data/secpol && cp gateway-policy.bin secpol-boot.sh secpolpush /data/secpol/
# secpolpush comes from the SDP: target/qnx/aarch64le/usr/bin/secpolpush
```

The board's `full_startup.sh` calls `/data/secpol/secpol-boot.sh` on the line before `start-gateway.sh`.
The board's SLM starts PAM and `sshd` only after `full_startup.sh` exits, so they start after the policy.

**Off switch.** An empty file `secpol-off` on the SD card's boot partition (FAT, so it can be created from any
PC, or `touch /boot/secpol-off` on the Pi) makes `secpol-boot.sh` skip the policy at the next boot. Tested
both ways. The policy lives in memory only, so a reboot without it removes it.

## Gaps

- **ssh shells cannot read `/dev/bms` or `/dev/ask`,** although the policy allows type `default` to connect.
  Root (`sudo`) and MCP still work. Probable cause, not confirmed: `default`-type processes keep the abilities
  they inherit from their parent (here the board's SLM, started before the policy), so the rule never reaches
  them. Candidates: a typed shell for operators, or the policy in the boot image.
- **The board's SLM cannot restart board services while the policy is loaded.** If `sshd` or io-sock dies, it
  stays down until a reboot. The gateway's own SLM restarts gateway components as before.
- **Mutable policy** (`secpolcompile -m`). Any root user can replace it without a reboot. Useful while it is
  being tuned; a fixed policy is the next step.
