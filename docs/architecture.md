# Architecture

One QNX 8.0 gateway that reads building and infrastructure field devices, serves every point as a QNX resource
manager, and republishes the same points to building-automation, IoT, analytics and digital-twin platforms.

```
 Field devices                      QNX 8.0 (Raspberry Pi 4)                          Host side (no porting needed)
 BACnet/IP controller  ----\    southbound clients, one process each      MQTT broker -> Home Assistant (MQTT discovery)
 Modbus RTU (UART)     -----+-> (own priority) --message passing-->           -> OpenRemote (MQTT agent)
 Modbus TCP            ----+      /dev/bms resource manager                    -> Bento pipelines -> history, GeoJSON, twin
 Open-Meteo (HTTPS)    ----+                                                -> Apache StreamPipes (OPC UA)
 LoRa node (raw radio) ----+  (USB dongle on devc-serusb)
 LoRaWAN sensor -> The Things Stack (MQTT over TLS) ----+
 UPS network card (SNMPv3, UPS-MIB) --------------------+
 M-Bus meter (level converter, TCP) --------------------+
 KNX devices (KNXnet/IP routing, multicast) ------------/
 AEMO, air quality (MQTT, fed by Bento on the host) -> mqttd -> /dev/bms
 (BACnet MS/TP: planned)         northbound: MQTT, BACnet gateway (B-GW),   -> map view, IFC/IFCX + IDS, OpenUSD scene
                                 Modbus TCP server, OPC UA (open62541),
                                 oBIX 1.1 (HTTPS)
                                 SLM restart, slog2 audit, security policy
```

## Single source of truth: the point file

Every point is defined once, in a JSON point-definition file following the abstract data model and JSON format of
ISO 16484-5 (BACnet) Annexes Y and Z. Protocol-specific details live in `$extensions` with reversed-DNS prefixes:
Modbus register, BACnet object, MQTT topic, IFC/IFCX element, USD prim.

A generator turns the point file into:
- resource-manager paths (`/dev/bms/<equipment>/<point>`);
- MQTT topics and Home Assistant discovery messages;
- BACnet object names and the gateway's object list;
- OPC UA nodes (OPC 30030 "OPC UA for BACnet" model);
- a list of building-automation functions per point.

## Why QNX

- **Resource managers:** each point is a path; `cat` reads it, a write goes through the same priority and override
  rules as BACnet. Permissions are per path.
- **Priority follows the client:** one `bmsd` thread owns all point data and answers every message, so the point
  data needs no locks. QNX message passing runs that thread at the priority of the client it is serving: seen at 30
  while serving the RTU client (30f), and at 15 when idle after the servers' polls. The SLM priority (20r) applies
  only while it starts. If a higher-priority client sends while `bmsd` is still serving a lower one, the QNX 8.0
  kernel raises the busy `bmsd` thread too ("server boost"), so the rest of the lower request runs at the higher
  priority. `bmsd`'s channel comes from a plain `dispatch_create()`, without the flag that turns priority
  inheritance off. So a high-priority client is not left waiting behind the rest of a low-priority client's request
  while other threads keep the CPUs busy.
- **No disk waits in the message loop:** a second `bmsd` thread, at priority 10, writes the command state file, so
  the thread that answers clients never waits for the SD card. Before, `bmsd` saved the file with `fsync()` inside
  each write, and every client waited for the card. The price: a command accepted just before `bmsd` dies or the
  power fails can be lost.
- **Message passing:** protocol clients and the resource manager are separate processes; a fault in one client does
  not take down the others.
- **Restart on fault:** SLM (System Launch and Monitor) restarts any gateway process that dies, and commands
  survive a `bmsd` restart. When `bmsd` dies, SLM
  restarts the processes that depend on it as well, so none is left holding a connection to the old one.
- **Bounded waits:** a process that sends to `bmsd` can set a kernel timeout on the message (`TimerTimeout`), so a
  `bmsd` that stops answering delays the caller by a known amount instead of blocking it. `bacgwd` uses this to
  answer BACnet clients in time (below).
- **Real time:** `ctrld` runs the pump flow loop (PI, every second) at priority 35, above the RTU client, with a
  high-resolution timer, so its cycle is not rounded to the 1 ms clock tick. It is a client of `/dev/bms` like
  any protocol client: it reads the flow and commands the drive's speed at priority 16 through `bmsd`, so the same
  priority, range and audit rules apply, and an operator command at any higher priority overrides it. While
  overridden, it keeps its own priority-16 slot at the winning value, so when the override is released the drive
  does not fall back to an old loop output. `SIGUSR1` dumps the last hour of cycles to a CSV file.
- **Security policy:** each process gets only the abilities and paths it needs.

## The flow loop, measured

![flow-loop-1 step response](img/flow-loop-1-steps.png)

`ctrld` on the Pi, from its own trace (`SIGUSR1`). It takes over from an operator's 80 % at priority 10, follows
setpoint steps to 150, 200 and 120 m³/h, and gives way to an operator's 60 % at priority 8 for 30 s. When that
command is released, the drive starts from the operator's value, not from an old loop output. Flow is the field
simulator's pump model (300 m³/h at 100 %, 10 %/s ramp, 0.5 % noise), read over Modbus RTU once a second.

## LoRa radio

`lorad` takes readings from a remote battery node (the demo's storage tank) over raw LoRa, point to point, with two
iFrogLab LoRa USB dongles: one on the gateway (QNX's USB serial driver `devc-serusb`, which the gateway's SLM runs as
root, as a driver; the only other root component is `free-ser1.sh`, which stops the board console once), one on the
field simulator. 920.0 MHz, 125 kHz, SF9, 2 dBm: inside Australia's 915–928 MHz
band and off the LoRaWAN AU915 sub-band 2 uplink channels. Not LoRaWAN: the dongles carry at most 16 bytes per frame.

- **Frame:** version, node id, the node's UTC time in seconds, three 16-bit readings and the first 4 bytes of an
  HMAC-SHA256 over the rest, with a key shared by node and gateway (`gateway/lora-key.sh` makes it on the gateway).
- **Checks:** a frame with a wrong tag (forged or damaged), an older time than the node's last frame (replayed), or a
  time more than 5 minutes old is dropped and logged to slog2. After a `lorad` restart, `bmsd` still refuses a value
  older than the one it has. The readings carry the node's time, and go stale after three missed sends (90 s).
- **Limits:** a 4-byte tag stops casual spoofing, not an attacker who can send many frames; the readings are not
  encrypted. The node and the gateway need their clocks set (NTP).
- **The dongle, as measured:** the frequency is set in 10 kHz steps (915 MHz reads back as 91500), not in the
  61.035 Hz register steps its data sheet describes. A receive reply is the last frame plus two bytes (probably the
  signal strength; the data sheet does not say), and repeats until a new frame arrives.

## LoRaWAN through The Things Stack

`ttsd` takes LoRaWAN sensors (the demo's basement leak sensor: leak, temperature, battery) from a network server,
The Things Stack (The Things Network community edition, `au1` cluster). The radio side, join and decryption stay with
the network server; the gateway makes one outgoing connection, MQTT over TLS on port 8883, and subscribes to each
device's uplink topic. Nothing listens for it on the gateway.

- **Credentials:** an API key that can only read the application's traffic, in `etc/secret/tts-1.key` (mode 600,
  checked at start), never on the command line.
- **TLS:** the server certificate and host name are checked against the system CA store; nothing older than TLS 1.2.
- **Values:** the decoded payload (the application's payload formatter) gives the fields; each reading carries the
  network server's receive time, so `bmsd` refuses one that is older than the value it has. A device's readings go
  stale after three missed sends (3 h for the leak sensor, which reports hourly).
- **Simulated uplinks:** uplinks sent from the console are accepted and logged as simulated. The demo uses them,
  because receiving real sensors needs a LoRaWAN gateway (eight or more channels) in range; the iFrogLab dongles
  are single-channel and cannot be one.
- **Connection:** reconnects with back-off (2 s to 2 min); while disconnected, the points go stale rather than
  showing a fault, since the sensors themselves may be fine.

## SNMP (UPS, PDU and other network cards)

`snmpcd` polls one SNMP agent per connection with net-snmp 5.9.5.2, ported to QNX 8.0 (`ports/net-snmp`). The demo
reads the controls cabinet's UPS through the standard UPS-MIB (RFC 1628), which most UPS network cards offer.

- **Points by numeric OID:** each point names one object instance (`1.3.6.1.2.1.33.1.2.4.0`), so the gateway needs
  no MIB files and no MIB parser. A Boolean point is true when the INTEGER is one of its `true-values` (on battery:
  `upsOutputSource` = battery(5); battery low: `upsBatteryStatus` = batteryLow(3) or batteryDepleted(4)).
- **Polling:** the due points of a cycle go out in one GET (at most 24 per request); each point keeps its own
  interval. A missing object (noSuchObject, noSuchInstance) marks only that point as a communication failure.
- **Writes:** a writable point is written with SET (INTEGER) when its priority-array result changes, like the
  Modbus and BACnet clients; a refused SET (notWritable, wrongValue) is logged once and not retried until the command
  changes. The demo writes `upsConfigLowBattTime`, the run time below which the UPS reports battery low.
- **Security:** SNMPv3 with authentication and encryption (USM: HMAC-SHA-256, -384, -512 or SHA-1; AES-128). The two
  passphrases are in `etc/secret/<connection>.key` (mode 600, checked at start), turned into keys once and wiped
  from memory. SNMPv2c is accepted for older cards (`version=2c`, community in the key file) with a warning, since
  the community travels in clear text.
- **Restarts:** opening a session probes the agent's engine id; after three unanswered requests the session is
  opened again, so an agent that restarted with a new engine id is picked up, and commands are sent again. An agent
  that restarts between two polls is caught by the read-back: a commanded object that reads another value than the
  one written is set again (a refused SET is not retried).
- **Not yet:** traps (an outage is seen at the next poll, within 5 s here); `snmptrapd` is built and could feed them.

The field simulator plays the UPS with an independent SNMP implementation (pysnmp 7.1.32): mains fails on a schedule,
the battery discharges with the load and recharges afterwards.

## M-Bus meters

`mbusd` is the master of one M-Bus line (EN 13757-2 link layer, EN 13757-3 application layer) with libmbus 0.10.4,
ported to QNX 8.0 (`ports/libmbus`). The line is reached through a level converter, over TCP (`host=`, `port=`) or a
serial port (`device=`, `baud=`, 2400 by default). The demo reads the chilled-water energy meter on AHU-1's coil.

- **One request per meter:** each meter (primary address 1..250) gets one REQ_UD2 per cycle, at the shortest interval
  of its points; the RSP_UD answer carries all its data records, and each point takes one by its position.
- **Units:** libmbus normalises the records (energy in Wh, volume in m³, power in W, flow in m³/h, temperatures in
  °C); a point's scale turns them into the point's units (kWh, kW).
- **Faults:** a meter that does not answer, or answers with a frame that cannot be decoded, marks its points as a
  communication failure; over TCP the connection to the converter is opened again.
- **Read-only:** meters take no commands here.

The field simulator answers as the meter behind a converter (its own EN 13757 code, not libmbus), so the gateway is
tested against an independent implementation; libmbus's `mbus-tcp-request-data` decodes the same answer.

## KNX through KNXnet/IP routing

`knxcd` talks to KNX the way KNX IP devices and KNX IP routers do: it joins the routing multicast group
(224.0.23.12, UDP 3671) on one interface and sends and receives cEMI L_Data frames in ROUTING_INDICATION messages,
with its own individual address (1.1.250 in the demo). It is our own code (Apache-2.0); the maintained KNX stacks we
found are GPL C++ (knxd) or written in Python, Java or Go.

- **Status and switching addresses:** as in a KNX installation, a point reads its value from a status group address
  (the actuator's "status object", or a sensor's output) and a writable point sends commands to a separate switching
  group address. Values arrive as spontaneous GroupValueWrites or as answers to the GroupValueRead the gateway sends
  at start and at each poll interval (every 10 s until a point's first value arrives).
- **Datapoint types:** 1 (Boolean), 5 (5.001 as percent, others 0..255), 7, 8, 9 (2-byte float), 12, 13 and 14
  (IEEE float). A telegram whose length does not fit the point's type is logged and ignored.
- **Commands:** a GroupValueWrite when the point's priority-array result changes. KNX has no priority array and no
  relinquish, and a wall switch may change an actuator at any time, so the gateway does not re-send a command when
  the status differs; the point shows what the actuator reports.
- **Flow control:** at most 50 telegrams per second from the gateway, as KNXnet/IP routing expects.
- **Security:** KNXnet/IP routing has no authentication or encryption, like BACnet/IP. The KNX IP network belongs on
  its own VLAN; KNX IP Secure is not implemented yet.

## BACnet gateway profile

B-GW and GW-EO-B (plus DM-DCC-B) at Protocol_Revision 28, following the gateway rules in ISO 16484-5 Annex H.2:

- **Write cache (H.2.1.1):** a WriteProperty is answered once `bmsd` has accepted it, before the field device has it.
- **Object type choice (H.2.1.2):** inputs for measured values, commandable values for writable points.
- **Priority array (H.2.1.3):** all 16 entries, shared with MQTT, Modbus and operator writes through `bmsd`.
- **Reply time (H.2.1.4):** if `bmsd` does not accept a write within half the device's APDU timeout (1.5 s by
  default), the client gets an Abort with reason application-exceeded-reply-time instead of waiting for its own
  timeout. A write `bmsd` had already received may still be applied after the Abort.
- **Offline devices (H.2.3.2):** Reliability shows communication-failure, and reads are still answered with the last
  value. The same happens while `bmsd` itself does not answer.
- **Commands held at the field device:** the BACnet client writes a command once (the write cache), then reads back
  its own Priority_Array slot every 10 s. If the slot is empty or holds another value, because the device restarted
  between two polls or someone relinquished it there, the command is written again. A device that stops answering
  gets all commands again when it is back.
- **Structured View (H.2.3.1):** one Structured View object per equipment (`ahu-1`, `pump-1`, ...) listing its
  points, all under one Structured View for the site.

## OPC UA server

`uagwd` serves the same points in the OPC UA for BACnet model (OPC 30030): one object per point, with the BACnet
server's object identifiers, under one Structured View per equipment.

- **Reading:** anyone, over any endpoint, including SecurityPolicy None.
- **Writing:** only a user who logged in with name and password over a SignAndEncrypt channel. A login over a
  Sign-only or unencrypted channel stays read-only. The password token is encrypted even on a None endpoint.
- **Client certificates:** an encrypted connection needs a trusted client certificate (`etc/opcua/trusted/certs`).
  A refused one is saved in `etc/opcua/rejected/certs` for an administrator to review. The server makes its own
  self-signed certificate on the Pi at first start, and the private key stays there.
- **Write priority:** a write to Present_Value commands at priority 8 by default (configurable with `-w`).
  ISO 16484-5 leaves most priorities to the site; OPC 30030 Annex B.5 suggests a configurable priority for OPC UA
  writes with 8, Manual Operator, as default, and the KBOB and AMEV BACnet guidelines also put an operator's
  command from a workstation at 8. A write to one Priority_Array element commands at that element's priority, and
  an element with no value relinquishes it; priority 6 is refused. OPC UA does not allow an empty value for a Float
  or Boolean variable, so Present_Value itself cannot relinquish. Sources: [references.md](references.md).
- **Same rules as every other protocol:** each write goes to `/dev/bms` as `<value>@<priority>`, so `bmsd`'s range,
  permission and priority rules decide, and `bmsd` logs it. `uagwd` logs which OPC UA user logged in and wrote what.

## oBIX server

`obixd` serves the same points over oBIX 1.1 (OASIS, REST with XML), for supervisors and tools of the Niagara era
and those built around them. The protocol is a separate C library, `obix/`, with no QNX calls: it parses each
HTTP request and answers it, and reads and writes points through callbacks, so it is tested on any Linux host
(`make -C obix test`) and can be reused elsewhere. `obixd` adds TLS (OpenSSL 3 from the SDP), the connections and
`/dev/bms`. Details of what it serves and how: [obix/README.md](../obix/README.md).

- **Login for everything:** HTTP Basic inside TLS 1.2 or 1.3; accounts are made on the gateway
  (`gateway/obix-users.sh`), read-only or writer. A wrong login is answered after 1 s and the connection closed.
  At most 16 connections at once (more are closed at once), each dropped after 10 s without data and given 30 s
  to send a request; so 16 idle connections from one host can hold others off for up to 10 s.
- **Writes:** PUT, `writePoint`, or Niagara's `set` and `auto`, at priority 10 (the level of the MQTT commands), so
  an operator at 8 still wins. Each goes to `/dev/bms` as `<value>@10`, so `bmsd` decides, and `obixd` logs the
  user. The point shows the whole priority array (`in1`..`in16`). Priority 10 is one slot shared with MQTT and Home
  Assistant: an oBIX write replaces their command there, and `auto` (or a null value) releases it. VOLTTRON's
  `revert_point` writes the old value back instead of releasing the slot.
- **Status:** stale or no communication: `down`; out of range or invalid: `fault`; a command at priority 1 to 8 in
  effect: `overridden`.
- **Watches:** polled by the client, with a lease (default 60 s, at most 1 h), owned by the user who made them.
- **Certificate:** self-signed on first start, for the host name and the gateway's IPv4 addresses. Clients that
  check certificates need it in their trust store; the Java toolkit and VOLTTRON were tested that way.
- **Tested clients:** the oBIX Java Toolkit, `@risebt/obix-js`, PyPI `oBIX` and VOLTTRON 9.3.0's oBIX driver, which
  read the points, wrote the fan command at priority 10 under the operator's 8, and (VOLTTRON) published scheduled
  scrapes on its message bus.

## Host-side pipelines (Bento and QuestDB)

`host/bento` runs on the host with Docker Compose: Bento 1.22.0 in streams mode and QuestDB 10.1.0.

- **History:** `streams/history.yaml` subscribes to `bms/#` as the MQTT user `bento`, which may only read. It writes
  every point state to the QuestDB table `bms_state` (`schema.sql`): value, quality, command value and priority,
  time-stamped by the gateway. A state that is published again unchanged keeps its time stamp, so the table's
  deduplication keeps one row for it.
- **Map:** `streams/map.yaml` serves GeoJSON on port 8094. `/geojson/plant` is the site at the position from the site
  file (`location`; `pointgen` writes it with the point list to `map-points.json`). It carries the latest state of
  every point, read from QuestDB as a read-only user. Two static layers sit beside it: Tokyo Cap-and-Trade tenants
  matched to PLATEAU buildings, prepared offline. They are not in this repository.
- **Access:** QuestDB's web console and REST API need a login, and so does its Postgres port. Passwords are random,
  made on the host by `setup.sh`. The MQTT passwords of `bento` (read `bms/#` only) and `feeds` (write `ext/#`
  only) are made on the gateway and copied to the host by the operator. The GeoJSON endpoint is read-only (GET).
- **Outside feeds as points:** a point with protocol `mqtt` is fed from outside on `ext/<site>/<equipment>/<point>`.
  The host's `feeds` container publishes AEMO's SA1 price and demand (`streams/feed-aemo.yaml`, from the DispatchIS
  reports every 5 minutes) and Open-Meteo air quality (`streams/feed-air-quality.yaml`, hourly) there, retained, as
  `{"value":..,"time":"<UTC>"}`. `mqttd` subscribes and hands each value to `bmsd` with that time
  (`DCMD_BMS_UPDATE_AT`), so the point carries when the value was measured, not when it arrived, and goes stale 3
  intervals after that. `bmsd` ignores a value older than the one it has or equal to it (a retained message
  replayed after a reconnect) and refuses one more than 2 minutes in the future. Once in `/dev/bms`, the points are
  served like any other: MQTT, BACnet, Modbus TCP, OPC UA, history and map. The AEMO time is the start of the
  dispatch interval: the report appears about 5 minutes before the interval's end time it carries.
- **Twin:** `streams/twin.yaml`, in its own container `twin`, serves the building model on port 8093 with the latest
  state of every point from QuestDB: the IFC 4.3 model with a state property set per point, and an IFCX layer that
  adds the state to each point node. `pointgen` writes both as templates; Bento only fills in the values
  ([bim.md](bim.md#live-state-twin-updater)). The OpenUSD stage is kept live on the gateway by `usdd`.

Status of each part: [roadmap.md](roadmap.md).
