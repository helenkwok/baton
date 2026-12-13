# Baton

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)
[![Project page](https://img.shields.io/badge/Project_page-for_judges-1d2329.svg)](https://helenkwok.github.io/baton/)
[![Live demo](https://img.shields.io/badge/Live_demo-operator_screen,_no_install-2e7d32.svg)](https://helenkwok.github.io/baton/demo/operator.html?sample#hhw)
[![QNX 8.0](https://img.shields.io/badge/QNX-8.0_on_Raspberry_Pi_4-555.svg)](#evidence-of-qnx-use)
[![Codelab](https://img.shields.io/badge/Codelab-qnx%2Fcodelabs_%23107-f59e0b.svg)](https://github.com/qnx/codelabs/pull/107)

A building gateway on QNX 8.0 that shows who holds every command, and hands it back.

![The operator screen for the heating hot water: an operator holds the supply setpoint at priority 8, the control loop on QNX waits at priority 16, with the override's reason, review time and energy cost](docs/img/operator-hot-water.png)

*The ISA-101 operator screen with sample data: an operator's BACnet write holds the heat pump's supply setpoint at
priority 8 while the gateway's own reset loop waits at 16. The panel shows who wrote it, why, when it is due for review
and what it costs, and hands it back.*

## The problem: overrides nobody hands back

Building operators override equipment to fix a problem quickly, and the override stays. In a study of 259 commercial
buildings' automation data, pump speeds were "typically either constant continuously … or show multiple manual
overrides to different constant values that persists for months or years at a time", and only 48 of 195 heating
systems followed their automatic supply-temperature reset ([Raftery et al., Energy and Buildings, 2024](https://doi.org/10.1016/j.enbuild.2024.114543)).
Researchers at Lawrence Berkeley National Laboratory list the operator who "neglects to release what was intended to be
a short-term override" as a fault in its own right, describe the fix as moving a BACnet command from priority 8
(manual operator) back to 16, and note that fixing it automatically needs control variables "not commonly exposed by
the BAS"; the same paper puts the energy wasted by controls problems at 5 to 30 percent of a commercial building's use
([Lin et al., ACEEE Summer Study, 2020](https://doi.org/10.20357/B74C7N)). It gets harder when several systems command
the same equipment over different protocols: Modbus and MQTT have no command priority and no way to release a command.

## What this does

Baton is a building-automation gateway on **QNX 8.0**, running on a Raspberry Pi 4. It brings a plant room's field devices
(Modbus RTU and TCP, BACnet/IP, M-Bus, KNX/IP, SNMP, LoRa and LoRaWAN) into one QNX resource manager, `/dev/bms`,
where every point has a 16-level command priority array, as in BACnet. Every northbound interface (BACnet/IP server,
Modbus TCP server, OPC UA, oBIX, MQTT with Home Assistant discovery) reads and commands the same points through it.
So an operator can see which command is driving a pump and at what priority, override it from any of those protocols,
and hand it back to the control loop running on QNX. Every protocol can see who holds a point and release its own
command: BACnet through the priority array and a NULL write, Modbus TCP through a priority register per point and a
NaN write, MQTT with `null`, oBIX with `auto`; and the gateway's read-only question service answers "who is
commanding pump-1?" from the live priority array.

Entry in the QNX Global Hackathon, category **Open-Source Contribution & Ports**. The open-source libraries it needs
were ported to QNX 8.0 here and contributed upstream; the gateway is what they make possible together.

## Screens

These screens run in the browser with recorded sample data, with nothing to install:
[operator screen](https://helenkwok.github.io/baton/demo/operator.html?sample#hhw),
[plant twin](https://helenkwok.github.io/baton/demo/?sample),
[habitat concept](https://helenkwok.github.io/baton/demo/habitat.html). To run them locally, see
[offline previews](#host-tests-and-offline-browser-previews-no-hardware-required).

![The override register: two operator overrides with who set them, why, and their review times; one is OVERDUE](docs/img/operator-overrides.png)

*The override register: every manual command, its reason and who set it. An override not renewed by its review time is
marked OVERDUE and raises an alarm; it is never dropped on its own.*

![The plant twin: a 3D plant room drawn from the gateway's OpenUSD stage, with live cards for the pump, chiller, water supply, tank and building power](docs/img/twin.png)

*The plant twin: the plant room as the gateway's live OpenUSD stage (`usdd` on QNX), in three.js, each part coloured by
the status of its points.*

## For judges

This runs on a physical Raspberry Pi 4 with QNX 8.0, wired to field devices over a serial line, Ethernet and a LoRa
radio link, not only in an emulator.

| Criterion | What to look at |
| --- | --- |
| Technological implementation | A QNX resource manager, [`/dev/bms`](gateway/bmsd.c#L871), holds 105 points on 20 pieces of equipment, each with a 16-level command priority array. Every protocol runs as its own process and reaches `/dev/bms` by QNX message passing: field protocols Modbus RTU and TCP, BACnet/IP, KNX/IP, SNMPv3, LoRa, LoRaWAN (uplinks simulated in The Things Stack) and M-Bus (over TCP to a simulated level converter), and northbound BACnet/IP, Modbus TCP, OPC UA, oBIX and MQTT. 24 components run under SLM, each as an unprivileged user with its own security-policy type, enforced from boot. 8 changes merged upstream so these libraries build on QNX 8.0 |
| Design | One question an operator can always answer: who is commanding this, and how do I hand it back? The [operator screen](host/twin/operator.html) (ISA-101) shows the winning command, its priority, who wrote it, since when, when it is due for review and what it costs, and releases it. The [twin](host/twin/) draws the plant live from the gateway's OpenUSD stage. Both run offline with sample data: [no-hardware preview](#host-tests-and-offline-browser-previews-no-hardware-required) |
| Potential impact | Controls problems in commercial buildings are common and costly: on any given day 40 % of air-handling units had a fault (Crowe et al., 3,660 AHUs); re-tuning operations alone saved a median 12 % of energy in 151 buildings (PNNL); controls problems waste 5–30 % of a building's energy (Lin et al., LBNL 2020). Overrides are part of it: in 259 buildings, manual overrides were common and often held for months or years (Raftery et al. 2024). Plant rooms mix protocols, and Modbus and MQTT cannot release a command, so nobody sees what is held. Why QNX: a building gateway is not hard real-time, but it is safety-relevant and long-lived. A crashed protocol process cannot take down the others (separate address spaces, message passing), SLM restarts it, the security policy confines it, and the control loops share the box at fixed priorities without being starved by the protocol work. Habitats are buildings too: the Moon Base habitation module (NASA and the Italian Space Agency, agreement of 8 Dec 2026, https://www.nasa.gov/moonbase/) will house environmental control and life support for stays of up to 30 days, where knowing who holds each command, reviewing overrides and isolating a failed protocol matter more, with no technician next door |
| Innovation & AI creativity | The BACnet priority array made a QNX service for every protocol: Modbus and MQTT clients can see who holds a point and release their own command (through a priority register and a NaN write, or an MQTT `null`; these release conventions are the gateway's own, as those protocols have none). The resource manager records who wrote every command, and an override gets a review time and is escalated, not silently dropped. The AI part is read-only by design: a small router on QNX picks one of ten question tools over the live points, so a wrong pick gives a wrong answer, never a write to the plant |
| Best use of QNX-specific technologies | Resource managers, native message passing, SLM, a security policy enforced from boot, high-resolution timers at fixed priorities, slog2: [Evidence of QNX use](#evidence-of-qnx-use) |
| Open-source contributions | 8 changes merged upstream for QNX 8.0: bacnet-stack [#1606](https://github.com/bacnet-stack/bacnet-stack/pull/1606); open62541 [#8702](https://github.com/open62541/open62541/pull/8702), [#8718](https://github.com/open62541/open62541/pull/8718), [#8719](https://github.com/open62541/open62541/pull/8719); Apache StreamPipes [#5248](https://github.com/apache/streampipes/pull/5248); three.js [#35534](https://github.com/mrdoob/three.js/pull/35534); libmbus [#247](https://github.com/rscada/libmbus/pull/247); net-snmp [#1176](https://github.com/net-snmp/net-snmp/pull/1176), applied to master by the maintainer as commits [f8dea0ab9e](https://github.com/net-snmp/net-snmp/commit/f8dea0ab9e), [e3b6c5f033](https://github.com/net-snmp/net-snmp/commit/e3b6c5f033), [ee23c7d6b3](https://github.com/net-snmp/net-snmp/commit/ee23c7d6b3). Five ports offered to qnx-ports/build-files (open) |
| Security | Every link's cryptography, with what was tested and what was read: [docs/crypto-inventory.md](docs/crypto-inventory.md). The QNX Pi image pinned SSH to classical key exchange; the gateway now negotiates hybrid post-quantum key exchange (ML-KEM-768 + X25519) on SSH and on MQTT over TLS, tested, and each algorithm is changed by configuration. Signatures are still classical until clients accept ML-DSA |
| Codelab | [Lock Down a Resource Manager with SLM and a Security Policy on QNX 8.0](https://github.com/qnx/codelabs/pull/107), open pull request to qnx/codelabs |

## Evidence of QNX use

| QNX mechanism | Where | What to check |
| --- | --- | --- |
| Resource manager (`resmgr_attach`, `iofunc`) | [`bmsd.c` attach](gateway/bmsd.c#L871), [devctl handler](gateway/bmsd.c#L596), [`DCMD_BMS_*`](gateway/bms.h#L114) | Each point is a path under `/dev/bms`; its priority array and writer are read with `devctl` |
| Native message passing between processes | Every client opens `/dev/bms/<point>`, e.g. [ctrld](gateway/ctrld.c#L114) | Kill one protocol process; the others keep running |
| Writer attribution in the resource manager | [`DCMD_BMS_PA_ORIGIN`](gateway/bmsd.c#L678), read by [askd](gateway/askd.c#L103) | "Priority 8 holds 60 °C and wins, written by a BACnet client" |
| System Launch and Monitor (SLM) | [slm-gateway.xml](gateway/slm-gateway.xml) | `slay -s KILL obixd`: SLM logs the death and restarts that component only |
| Security policy (secpol) | [gateway-policy.txt](gateway/secpol/gateway-policy.txt), [boot loader](gateway/secpol/secpol-boot.sh), [docs/secpol.md](docs/secpol.md) | Each component has its own type; a login shell gets "Operation not permitted" reading `/dev/bms` |
| Real-time control | [ctrld: SCHED_FIFO](gateway/ctrld.c#L401), [timer](gateway/ctrld.c#L410) | The flow loop and the hot-water plant write at command priority 16 and give way to any operator |
| A second resource manager | [`/dev/ask`](gateway/askd.c#L437) | The question service answers on `/dev/ask` and on TCP |
| System logging (slog2) | [bmsd](gateway/bmsd.c#L844), [obixd](gateway/obixd.c#L120) | Every command write is in the gateway's slog2 buffer |
| Toolchain and ports | [scripts/build-gateway.sh](scripts/build-gateway.sh), [ports/](ports/) | `qcc` for aarch64le with SDP 8.0; libmodbus, bacnet-stack, net-snmp, libmbus, OpenUSD in the qnx-ports layout |

## Results (observed on the Pi)

| Check | Result |
| --- | --- |
| BACnet override at priority 8, then release (NULL) | `/dev/bms` switches to priority 8 and back to 16; the flow loop resumes from the operator's value |
| A Modbus TCP client reads the winning priority | Register 2009 reads 8 during the override, 16 after |
| "Who is commanding pump-1?" | The question service names the BACnet client at priority 8 and the flow loop waiting at 16 |
| `slay -s KILL obixd` | SLM logs the death and restarts oBIX only; the pump command is unaffected |
| A login shell reads `/dev/bms/pump-1/speed` | "Operation not permitted" (security policy) |
| SSH and MQTT over TLS from an OpenSSL 3.5 / OpenSSH 10 client | `mlkem768x25519-sha256` and `X25519MLKEM768` negotiated |
| Host tests | All pass (run 12 Dec on commit 710cd83, Linux containers): `make -C gateway test` 105 checks (question service 31, forecast bookkeeping 29, trim and respond 12, plant enable and proof of flow 33) plus the router's 310-question parity check; oBIX 700,158 checks including 300,000 fuzzed requests; pointgen 48 tests; field simulator 31 tests; alarm engine 9 tests |

## What is real, what is simulated, and limits

| Real | Simulated |
| --- | --- |
| QNX 8.0 on a Raspberry Pi 4 and every gateway process in this repository | The plant: pumps, AHU, chiller, tank, meters, heat pump and UPS are models on a Raspberry Pi 3B ([sim/](sim/README.md)); the heat pump's performance comes from a real unit's data book |
| The links: Modbus RTU over the Pi's serial line, Modbus TCP, BACnet/IP, KNX/IP and SNMPv3 over Ethernet, LoRa over two USB radio dongles | M-Bus runs over TCP to a simulated level converter, not a physical M-Bus line |
| LoRaWAN through The Things Stack; weather and air quality (Open-Meteo) and electricity price and demand (AEMO), live | LoRaWAN uplinks are simulated in The Things Stack and flagged as such |
| Home Assistant, OpenRemote and the Bento/QuestDB pipelines as real clients | No real building yet |

Limits: the Pi 4 image has no secure boot and the boot image is not signed; MQTT port 1883 is still plain on the
LAN until the clients move to TLS; BACnet MS/TP and SNMP traps are not done; the question router can pick the wrong
tool.

## Next 90 days

- **30 days:** move the MQTT clients to TLS on port 8883 and close port 1883 to the network; land the open qnx-ports
  pull requests (#335, #336, #338, #339, #340) and libmodbus #892/#894; SNMP traps.
- **60 days:** post-quantum (ML-DSA) SSH keys once the image's OpenSSH has the final algorithm (10.6); salted, slow
  password hashes in oBIX; log the negotiated TLS group; BACnet MS/TP over RS-485.
- **90 days:** a signed boot image on hardware with secure boot; an OPC UA post-quantum policy once a stable profile
  exists; a trial on a real plant room.

**Further out (a direction; a view-only concept page exists):** [`host/twin/habitat.html`](host/twin/habitat.html) shows a low-poly, habitat-style module (our own design, sample values, not connected) with the same cards as the plant twin. Next: the same gateway in front of a habitat-style plant (closed-loop air and
water), as a step towards the habitats NASA's Moon Base plans. The Raspberry Pi is not space hardware: no
radiation tolerance, no fault-tolerant hardware, no space qualification.

![Concept: a low-poly habitat-style module with cards for cabin air, CO2 removal held by a crew override at priority 8, oxygen supply at priority 16, water recovery and power](docs/img/habitat-concept.png)

*Concept only: our own design, sample values, not connected to the gateway.*

## Open-source contributions

Merged upstream:

| Upstream | Change | What it enables here |
| --- | --- | --- |
| bacnet-stack | [#1606](https://github.com/bacnet-stack/bacnet-stack/pull/1606), merged 9 Nov 2026: `ports/bsd` builds for QNX 8.0 (BACnet/IP) | The gateway's BACnet client (`bacnetd`) and BACnet server (`bacgwd`) build on upstream code, with no patches |
| open62541 | [#8702](https://github.com/open62541/open62541/pull/8702), merged 10 Nov 2026: the POSIX architecture builds on QNX 8.0 | The OPC UA server `uagwd` |
| open62541 | [#8718](https://github.com/open62541/open62541/pull/8718), merged 13 Nov 2026: `IP_MULTICAST_IF` set with an `in_addr` on non-Linux POSIX systems such as QNX | OPC UA PubSub over IPv4 multicast on QNX |
| open62541 | [#8719](https://github.com/open62541/open62541/pull/8719), merged 14 Nov 2026: unit tests that failed on QNX 8.0 fixed | open62541's own test suite passes on QNX |
| Apache StreamPipes | [#5248](https://github.com/apache/streampipes/pull/5248), merged 14 Nov 2026: the OPC UA sink writes the value only | StreamPipes can write to open62541 1.5 servers such as `uagwd` |
| net-snmp | [#1176](https://github.com/net-snmp/net-snmp/pull/1176), applied to master by the maintainer on 15 Nov 2026 as [f8dea0ab9e](https://github.com/net-snmp/net-snmp/commit/f8dea0ab9e), [e3b6c5f033](https://github.com/net-snmp/net-snmp/commit/e3b6c5f033), [ee23c7d6b3](https://github.com/net-snmp/net-snmp/commit/ee23c7d6b3): build fixes for QNX 8.0 | The SNMPv3 client `snmpcd` and `ports/net-snmp`, with no source patches |
| three.js | [#35534](https://github.com/mrdoob/three.js/pull/35534), merged 15 Nov 2026: USDComposer applies `displayColor` and `displayOpacity` to geometric primitives | The twin shows the gateway's OpenUSD stage in its own colours |
| libmbus | [#247](https://github.com/rscada/libmbus/pull/247), merged 21 Nov 2026: `configure` finds the socket functions in `libsocket` | The M-Bus client `mbusd` and `ports/libmbus`, with no source patches |

Ports in this repository, in the [qnx-ports/build-files](https://github.com/qnx-ports/build-files) layout:

| Port | Upstream | Status |
| --- | --- | --- |
| `ports/libmodbus` | [libmodbus](https://github.com/stephane/libmodbus) 3.2.0 | Offered to qnx-ports ([#335](https://github.com/qnx-ports/build-files/pull/335), open); two test fixes offered upstream ([#892](https://github.com/stephane/libmodbus/pull/892), [#894](https://github.com/stephane/libmodbus/pull/894), open) |
| `ports/bacnet-stack` | [bacnet-stack](https://github.com/bacnet-stack/bacnet-stack) master | Offered to qnx-ports ([#336](https://github.com/qnx-ports/build-files/pull/336), open) |
| `ports/libmbus` | [libmbus](https://github.com/rscada/libmbus) 0.10.4 | M-Bus master library and tools, no source patches; offered to qnx-ports ([#339](https://github.com/qnx-ports/build-files/pull/339), open) |
| `ports/net-snmp` | [net-snmp](https://github.com/net-snmp/net-snmp) 5.9.5.2 | Library, tools and `snmptrapd`, SNMPv3 with the SDP's OpenSSL; no source patches; offered to qnx-ports ([#338](https://github.com/qnx-ports/build-files/pull/338), open) |
| `ports/openusd` | [OpenUSD](https://github.com/PixarAnimationStudios/OpenUSD) 26.11.1 | Core libraries: a source patch, CMake toolchain, build script and a test runner for the target |
| `patches/open62541` | [open62541](https://github.com/open62541/open62541) 1.5.10 | The #8702 change on the 1.5.10 release; an open62541 port offered to qnx-ports ([#340](https://github.com/qnx-ports/build-files/pull/340), open) |

## What runs on QNX

- **`/dev/bms`, a resource manager** (`gateway/bmsd.c`): points as paths, a 16-level priority array per command,
  writer-origin attribution (`DCMD_BMS_PA_ORIGIN`), override review (`-L`: an operator override not renewed by its review time is marked OVERDUE and escalated, not dropped; only points marked safe to hand back are released, `-A`), permissions, quality and an slog2 audit of every write. Protocol clients are separate processes that reach
  it by message passing, so a fault in one does not take down the others.
- **Supervision:** QNX's System Launch and Monitor (SLM, `gateway/slm-gateway.xml`) starts every component as an
  unprivileged user and restarts any that dies.
- **Security policy** (`gateway/secpol/`, [docs/secpol.md](docs/secpol.md)): every component under its own type,
  with only the abilities and paths it needs.
- **Real-time control** (`gateway/ctrld.c`): high-resolution timer loops at fixed priorities command actuators through
  the same priority array—a PI flow loop (`flow-loop-1`), an ASHRAE Guideline 36 hot-water plant enable (`hw-plant-1`,
  `plantenable.h`, which starts the heat pump's pump first and enables the heat pump only once its status and a flow
  switch prove flow) and trim-and-respond supply reset (`hw-reset-1`, `trimrespond.h`)—so any operator command overrides
  them and releasing it hands control back without a bump.
- **A read-only question service** (`gateway/askd.c`, behind an MCP server in `host/mcp`): answers questions such as
  who is commanding a point and when its review is due, from the live points; it runs outside `bmsd`'s writers group, so
  it cannot command.
- **The plant as a live OpenUSD stage** (`gateway/usdd.cpp` on the OpenUSD port), shown in the browser by `host/twin`
  alongside an ANSI/ISA-101 operator workstation (`host/twin/operator.html` + `host/ops/server.mjs`).

Design: [docs/architecture.md](docs/architecture.md). Status of every protocol and part: [docs/roadmap.md](docs/roadmap.md).

## Target, toolchain, versions

- **QNX:** QNX SDP 8.0 (QNX Everywhere, non-commercial)
- **Target:** Raspberry Pi 4 Model B, QNX 8.0 Quick Start Target Image (aarch64le)
- **Toolchain:** `qcc` from SDP 8.0 (gcc 12.2.0), Linux host (Ubuntu 22.04 container)
- **Upstream:** [libmodbus](https://github.com/stephane/libmodbus) v3.2.0, [bacnet-stack](https://github.com/bacnet-stack/bacnet-stack) master from `dab1ea2f2` (the first commit with QNX 8.0 support; no release has it yet)

## Repository layout

| Path | What |
| --- | --- |
| `ports/libmodbus/` | QNX build files in the [qnx-ports/build-files](https://github.com/qnx-ports/build-files) layout, test runner `qnxtests.sh`, `probe/modbus-serial-probe.c` |
| `ports/libmodbus/ci/` | GitHub Actions workflow used in the qnx-ports PR |
| `ports/bacnet-stack/` | bacnet-stack build files in the qnx-ports layout (BACnet/IP, upstream bacnet-stack with no patches), CI workflow in `ci/` |
| `ports/libmbus/` | libmbus 0.10.4 build files in the qnx-ports layout (M-Bus master library and tools, upstream's frame tests in `qnxtests.sh`; no source patches) |
| `ports/openusd/` | OpenUSD 26.11.1 core for QNX 8.0: the source patch, CMake toolchain, build script and the test runner for the target (270 of 275 tests pass on the Pi) |
| `ports/net-snmp/` | net-snmp 5.9.5.2 build files in the qnx-ports layout (library, tools, `snmptrapd`; SNMPv3 with the SDP's OpenSSL; no source patches) |
| `patches/libmodbus/` | Upstream test fixes found while testing on QNX |
| `patches/open62541/` | open62541 1.5.10 builds for QNX 8.0 (OPC UA) |
| `host/bento/` | Host-side pipelines (Docker Compose): Bento to a QuestDB history store, a GeoJSON endpoint for maps and the twin updater (the building model with live point states) |
| `host/map/` | Web map (MapLibre, opengeos plugins): live plant points, Tokyo Cap-and-Trade tenants on PLATEAU buildings, Overture buildings |
| `host/twin/` | The plant as the gateway's live OpenUSD stage in the browser (`index.html`, three.js: parts coloured by status, 24 h replay) and the ISA-101 operator workstation (`operator.html`: alarms, priority array, override energy cost, override register: reason, who set it, review and OVERDUE, keep with a justification or release) |
| `host/ops/` | Node 22 operator workstation backend (`server.mjs`): polls `usdd`/`askd`, sends priority-8 BACnet writes, keeps the override register (reason, who set it, justifications) in a file, raises an alarm for each overdue override, evaluates ISA-18.2 alarms (`alarms.mjs`: states, analog limits, proof of run, loss of communication; acknowledgement and shelving) and integrates override kWh/$ impact |
| `host/mcp/` | MCP server (Streamable HTTP) with the gateway's ten read-only tools and `ask`; every call is answered on the gateway by `askd` |
| `host/ollama/` | Local language model (Ollama, `qwen3.5:9b`, Apache-2.0) on the host's GPU for Home Assistant's assistant, whose only tools are the read-only MCP tools above |
| `obix/` | A portable oBIX 1.1 server library in C (Apache-2.0, host tests under AddressSanitizer); the gateway's `obixd` is built on it |
| `tools/ptypair.py` | Virtual null-modem (pty pair) for running RTU tests without hardware |
| `tools/backup/` | Non-secret SSH backup script for the QNX target (`gateway-backup.sh`) |
| `docs/codelab/qnx8-resmgr-slm-secpol/` | QNX 8.0 codelab (QNX codelabs format): a resource manager locked down with SLM and a recorded security policy, tested on a clean QEMU target |
| `docs/hardware.md` | Bench setup, QNX serial-port findings, wiring |
| `docs/architecture.md` | Gateway design: point file, resource managers, protocols, why QNX |
| `docs/roadmap.md` | Status of every protocol, platform and upstream contribution |
| `docs/standards.md` | Standards followed, and what we do not claim |
| `docs/references.md` | Published sources behind the design, cited by page |
| `docs/usd.md` | The plant as a live OpenUSD stage: the layer pointgen writes, `usdd` on QNX, the viewer |
| `docs/bim.md` | IFC 4.3 model and IDS file generated from the point file, and how they are checked |
| `docs/secpol.md` | The QNX security policy: a type per component, what it enforces, how it was made, its gaps |
| `models/` | The generated plant model: IFC 4.3 (`demo-plant.ifc`), its IDS file and IFC 5 alpha (`demo-plant.ifcx`), the OpenUSD layer (`demo-plant.usda`) and the templates of the live model for the twin updater (`demo-plant-state.*.in`) |
| `tools/ifccheck/` | Host tool that checks the model: schema, EXPRESS rules, IDS (IfcOpenShell, IfcTester) |
| `tools/router/` | The question router: tool catalogue, frozen test census, training data, `route.py`, the exported model `router-v1.qgr`, pre-registration and results |

## Build and run the gateway

QNX SDP 8.0 (QNX Everywhere) on a Linux host, `qcc` (gcc 12.2.0); target a Raspberry Pi 4 with the QNX 8.0 Quick
Start Target Image (aarch64le). The field devices can be simulated on a second board (a Raspberry Pi 3B in the demo,
[sim/README.md](sim/README.md)), wired as in [docs/hardware.md](docs/hardware.md); without them the gateway runs and
its points show no data yet.

1. Build the libraries into the SDP: libmodbus, mosquitto, net-snmp and libmbus from qnx-ports/build-files or the
   `ports/` here (sections below), and clone bacnet-stack master (`dab1ea2f2` or later).
2. Build the gateway and pack it, from this repository's root:

   ```sh
   source ~/qnx800/qnxsdp-env.sh
   scripts/build-gateway.sh ../bacnet-stack aarch64le points/site.example.json
   ```

   This runs the host tests, generates the point configuration from `points/demo-plant.csml.json` with
   `tools/pointgen`, builds every component and writes `build/gateway-aarch64le.tar`. Set `O6_SRC` and `O6_BUILD` to
   add the OPC UA server, `USD_ROOT` to add `usdd` (see the comments at the top of the script).
3. Unpack the tarball into `/data/home/qnxuser/gw` on the Pi and start the gateway as root:
   `/data/home/qnxuser/gw/bin/start-gateway.sh` (SLM then runs each component as the gateway user; its log is
   `gw/var/slm-gw.log`).
4. See who commands the pump on the Pi: `gw/bin/bmsctl command pump-1/speed-command` prints the winning value and
   its priority (16 while the control loop has it). From any BACnet/IP client on the network, write the pump's speed
   at priority 8 to override the loop, then write NULL (relinquish) at priority 8 to hand it back, for example with
   bacnet-stack's `bacwp`; `bmsctl command` shows each change.

### Host tests and offline browser previews (no hardware required)

- **Host unit tests:** `python3 -m unittest discover -s tools/pointgen`, `python3 -m unittest discover -s sim`, `make -C gateway test`, `node --test host/ops/test_alarms.mjs`, and `obix/test-in-docker.sh`.
- **Offline browser previews:** In `host/twin/`, run `npm ci && npm run build && npx vite preview --host 0.0.0.0 --port 8099`, then open `http://localhost:8099/?sample` for the 3D OpenUSD twin and `http://localhost:8099/operator.html?sample` for an interactive ISA-101 operator workstation demo with sample data. `http://localhost:8099/habitat.html` is a view-only habitat concept (our own design, sample values).

## Build (libmodbus)

On a Linux host with QNX SDP 8.0 installed:

```sh
mkdir -p ~/qnx_workspace && cd ~/qnx_workspace
git clone https://github.com/qnx-ports/build-files.git      # or copy ports/libmodbus into build-files/ports/
git clone https://github.com/stephane/libmodbus.git
cd libmodbus && git checkout v3.2.0 && cd ..
source ~/qnx800/qnxsdp-env.sh
BUILD_TESTING=ON QNX_PROJECT_ROOT="$(pwd)/libmodbus" JLEVEL=4 make -C build-files/ports/libmodbus install
```

To include the test fixes, clone this repository into the same workspace and apply the patches before building:

```sh
git clone https://github.com/helenkwok/baton.git
git -C libmodbus am "$PWD"/baton/patches/libmodbus/*.patch
```

Deploy and test on the target: see [ports/libmodbus/README.md](ports/libmodbus/README.md).

## Build (bacnet-stack, BACnet/IP)

```sh
git clone https://github.com/bacnet-stack/bacnet-stack.git     # master, dab1ea2f2 or later
source ~/qnx800/qnxsdp-env.sh
make -C bacnet-stack BACNET_PORT=qnx BACDL=bip CC="qcc -Vgcc_ntoaarch64le" AR=ntoaarch64-ar apps
```

The programs are in `bacnet-stack/bin`. Copy them to the target and set the interface, for example on a Raspberry Pi 4 on Ethernet:

```sh
export BACNET_IFACE=genet0
./bacwi --timeout 5000                                  # discover devices
./bacrp 1001 device 1001 object-name                    # read a property
./bacwp 1001 analog-value 1 present-value 8 -1 4 22.5   # write a value
./bacserv 2001 QNX-GW                                   # run a BACnet device on QNX
```

For x86_64 use `-Vgcc_ntox86_64` and `AR=ntox86_64-ar`. QNX uses bacnet-stack's `ports/bsd` (see `ports/bsd/readme.txt` there).

## Build (open62541, OPC UA)

```sh
git clone --branch v1.5.10 --recurse-submodules https://github.com/open62541/open62541.git
git -C open62541 am "$PWD"/baton/patches/open62541/*.patch
source ~/qnx800/qnxsdp-env.sh
mkdir build-o6 && cd build-o6
cmake ../open62541 -DCMAKE_TOOLCHAIN_FILE=<qnx-ports build-files>/ports/mosquitto/qnx.nto.toolchain.cmake \
  -DCMAKE_SYSTEM_PROCESSOR=aarch64le \
  -DCMAKE_AR=$QNX_HOST/usr/bin/ntoaarch64-ar -DCMAKE_RANLIB=$QNX_HOST/usr/bin/ntoaarch64-ranlib \
  -DCMAKE_BUILD_TYPE=Release -DUA_ARCHITECTURE=posix -DUA_BUILD_EXAMPLES=ON
make
```

`bin/libopen62541.a` and the programs in `bin/examples` run on the target; `tutorial_server_firststeps` listens on
port 4840. Set `CMAKE_AR` and `CMAKE_RANLIB` on the first `cmake` run: the toolchain file builds the tool names from
`CMAKE_SYSTEM_PROCESSOR` (`ntoaarch64le-ar`), which do not exist.

The gateway's OPC UA server `uagwd` needs a second build of open62541 with the OPC UA for BACnet model compiled in
and encryption from the SDP's OpenSSL 3 (examples not needed):

```sh
cmake ../open62541 <the options above, without -DUA_BUILD_EXAMPLES=ON> \
  -DUA_NAMESPACE_ZERO=FULL -DUA_INFORMATION_MODEL_AUTOLOAD=BACnet -DUA_ENABLE_ENCRYPTION=OPENSSL \
  -DOPENSSL_INCLUDE_DIR=$QNX_TARGET/usr/include \
  -DOPENSSL_CRYPTO_LIBRARY=$QNX_TARGET/aarch64le/usr/lib/libcrypto.so \
  -DOPENSSL_SSL_LIBRARY=$QNX_TARGET/aarch64le/usr/lib/libssl.so
```

Then `O6_SRC=<open62541> O6_BUILD=<that build> scripts/build-gateway.sh ...` packs `uagwd` and
`opcua-users.sh` with the rest of the gateway. On the Pi, `bin/opcua-users.sh operator` creates a user with a random
password in `etc/secret/opcua-operator.pw`; restart `opcua-server` afterwards. An OPC UA client that is to write
must log in as such a user over SignAndEncrypt, and its certificate must be trusted: after its first, refused
attempt, move its file from `etc/opcua/rejected/certs/` to `etc/opcua/trusted/certs/` and restart `opcua-server`.
The server's own certificate is `etc/opcua/own/certs/cert.der`.

## Host-side pipelines (Bento, QuestDB)

On the gateway, `bin/mqtt-users.sh` (no arguments) also creates the read-only MQTT user `bento`. On the host, put
`host/bento/` and `map-points.json` (from `pointgen`, with a `location` in the site file) in one folder. Put any
static GeoJSON layers in `layers/` there, and the models from `models/` (`demo-plant.ifc`, `.ifcx` and the two
`demo-plant-state.*.in` templates) in `twin/`. Then run `./setup.sh <gateway>`; it explains how to copy the `bento`
password from the gateway. GeoJSON is served at `http://<host>:8094/geojson/plant`, the building model with live point
states at `http://<host>:8093/twin/demo-plant-state.ifc` (and `.ifcx`, [docs/bim.md](docs/bim.md)), and the QuestDB
console at `http://<host>:9000`. Tests: `bento test streams/...` (with the variables of the pipelines set to any value,
`map-points.json` at `/config/map-points.json` and `TWIN_DIR=testdata/twin`).

Outside data comes in the other way: the container `feeds` fetches the AEMO SA1 electricity price and demand
(5-minute) and Open-Meteo air quality (hourly) and publishes them to `ext/<site>/<point>`, where the gateway's
`mqttd` turns them into the points `grid/*` and `air-quality/*` with the source's own time. It logs in as the
gateway user `feeds` (created by `bin/mqtt-users.sh`), which may only publish under `ext/`; `setup.sh` starts it once
that password is in `.env`.

## All upstream pull requests and issues

| Upstream | Pull request / issue | Status | What |
| --- | --- | --- | --- |
| bacnet-stack/bacnet-stack | [#1606](https://github.com/bacnet-stack/bacnet-stack/pull/1606) | Merged 2026-11-09 (`dab1ea2f2`) | QNX 8.0 builds `ports/bsd` for BACnet/IP; the gateway builds on it |
| open62541/open62541 | [#8702](https://github.com/open62541/open62541/pull/8702) | Merged 2026-11-10 | Build the POSIX architecture on QNX 8.0 (`sys/queue.h`, link `libsocket` instead of `pthread`/`rt`); `patches/open62541` is the same change on v1.5.10 |
| open62541/open62541 | [#8718](https://github.com/open62541/open62541/pull/8718) | Merged 2026-11-13 | PubSub IPv4 multicast on QNX: set `IP_MULTICAST_IF` with an `in_addr` on non-Linux POSIX systems |
| open62541/open62541 | [#8719](https://github.com/open62541/open62541/pull/8719) | Merged 2026-11-14 | Unit tests that failed on QNX 8.0 |
| net-snmp/net-snmp | [#1176](https://github.com/net-snmp/net-snmp/pull/1176) | Applied to master 2026-11-15 (`f8dea0ab9e`, `e3b6c5f033`, `ee23c7d6b3`); the pull request was closed | Build fixes for QNX 8.0: `libregex`, kvm functions in `libsocket`, link `libnetsnmptrapd` with `LIBS` |
| mrdoob/three.js | [#35534](https://github.com/mrdoob/three.js/pull/35534) | Merged 2026-11-15 | USDComposer: apply `displayColor` and `displayOpacity` to geometric primitives |
| rscada/libmbus | [#247](https://github.com/rscada/libmbus/pull/247) | Merged 2026-11-21 | `configure`: find the socket functions in `libsocket` (QNX) |
| apache/streampipes | [#5248](https://github.com/apache/streampipes/pull/5248) | Merged 2026-11-14 | OPC UA sink: write the value only, so servers that enforce TimestampWrite (open62541 1.5) accept its writes (issue [#5247](https://github.com/apache/streampipes/issues/5247), closed) |
| qnx-ports/build-files | [#335](https://github.com/qnx-ports/build-files/pull/335) | Open | New libmodbus port for QNX 8.0 |
| qnx-ports/build-files | [#336](https://github.com/qnx-ports/build-files/pull/336) | Open | New bacnet-stack port for QNX 8.0 (BACnet/IP) |
| qnx-ports/build-files | [#338](https://github.com/qnx-ports/build-files/pull/338) | Open | New net-snmp 5.9.5.2 port |
| qnx-ports/build-files | [#339](https://github.com/qnx-ports/build-files/pull/339) | Open | New libmbus 0.10.4 port |
| qnx-ports/build-files | [#340](https://github.com/qnx-ports/build-files/pull/340) | Open | New open62541 port |
| stephane/libmodbus | [#892](https://github.com/stephane/libmodbus/pull/892) | Open | Test server: set `TCP_NODELAY` (IPv4 unit test failed on QNX 8.0) |
| stephane/libmodbus | [#893](https://github.com/stephane/libmodbus/issues/893), [#894](https://github.com/stephane/libmodbus/pull/894) | Open | RTU unit test: crafted raw requests were not valid RTU frames |
| openremote/core | [#3552](https://github.com/openremote/core/issues/3552) | Open (issue) | Modbus agent: 32/64-bit writes truncated to one register when `registersAmount` is not set |

## QNX-specific findings

- QNX 8.0's IPv4 stack applies Nagle's algorithm to libmodbus's byte-by-byte test reply; the IPv6 path did not. Fixed in the test server (patch 0001).
- The Raspberry Pi 4 `/dev/ser1` is a mini UART without parity, and the QNX image runs an SLM-managed `login` on it. See [docs/hardware.md](docs/hardware.md).
- `modbus_rtu_set_rts()` reports success even when the driver ignores RTS; `modbus-serial-probe` drives the line and reads it back instead.
- bacnet-stack's `ports/bsd` targeted macOS/FreeBSD: it included Apple's libdispatch and the kernel header `net/if_var.h`, and relied on header order that QNX's `net/route.h` doesn't allow. On QNX the socket API, `getifaddrs` and `sysctl` are in `libsocket`. Fixed upstream in #1606.

## Data

Weather and air quality data by [Open-Meteo.com](https://open-meteo.com/), licensed [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). The free Open-Meteo API is for non-commercial use. The air quality values are modelled, not measured: Copernicus Atmosphere Monitoring Service (CAMS) global, about 45 km grid.

Electricity price and demand: Source: AEMO (Australian Energy Market Operator), [NEMWEB DispatchIS reports](https://nemweb.com.au/Reports/Current/DispatchIS_Reports/), used under AEMO's [copyright permissions](https://www.aemo.com.au/privacy-and-legal-notices/copyright-permissions).

## License

Apache License 2.0 (see [LICENSE](LICENSE)), except where a file says otherwise: `ports/libmodbus/probe/modbus-serial-probe.c` is BSD-3-Clause, and the files in `patches/` and `ports/openusd/openusd-26.11.1-qnx.patch` add to or modify upstream projects and are under those projects' licenses (OpenUSD: the Tomorrow Open Source Technology License 1.0).
