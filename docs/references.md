# References

Published sources behind the design, with the parts of this project each one supports. Standards are listed
separately in [standards.md](standards.md). Each entry is paraphrased and cited by chapter, section and page; the
sources themselves are not reproduced here.

## Sources

- **[ICT]** R. Zurawski (ed.), *Industrial Communication Technology Handbook*, 2nd ed. Boca Raton: CRC Press, 2015
  (Routledge ebook 2016). ISBN 978-1-4822-0732-3. Cited as [ICT p. chapter-page].
- **[OPC30030]** OPC Foundation, *OPC 30030: OPC UA for BACnet*, release 2.00.1, 2023-05-17.
  https://reference.opcfoundation.org/BACnet/v200/docs/
- **[KBOB]** KBOB (Swiss federal coordination conference for public building), *Using BACnet*, recommendation
  V2.0, July 2021.
  https://www.kbob.admin.ch/dam/it/sd-web/zc0b5LBSM5E2/20211130_KBOB-Empfehlung_BACnet_2021_V2.0_Publikation_EN.pdf
- **[AMEV]** AMEV, *BACtwin in öffentlichen Gebäuden (BACtwin 2026)*, recommendation no. 174, 22 March 2026.
  https://cci-dialog.de/wp-content/uploads/2026/05/BACtwin_2026-3.pdf
- **[CAHV]** Mitsubishi Electric, *Data book: CAHV-Z450YA-HPB (-BS) hot water heat pump*, MEES26K028, 2026; section 7-1
  "Correction by temperature", pp. 10-13. https://library.mitsubishielectric.co.uk/pdf/download_full/5694
  The simulated heat pump's performance (`sim/heatpump.py`) is fitted to these tables (`sim/fit_awhp.py`,
  `sim/data/cahv-z450ya-hpb.csv`); the unit is named only as the source of the data.
- **[EPLUS]** EnergyPlus 26.2.0 (30 Sep 2026), object `HeatPump:AirToWater`, `src/EnergyPlus/PlantLoopHeatPumpEIR.cc`.
  https://github.com/NatLabRockies/EnergyPlus. The form of the heat pump's curves (multi-speed biquadratic capacity
  and EIR of leaving water and outdoor air temperature, power interpolated between speeds).
- **[MBL]** Lawrence Berkeley National Laboratory, *Modelica Buildings Library* v14.0.0 (BSD 3-clause).
  https://github.com/lbl-srg/modelica-buildings. Its Guideline 36 blocks are the reference used where the guideline's
  text needs an implementation: `Controls.OBC.ASHRAE.G36.Generic.TrimAndRespond` (the response added to the trim,
  `trimrespond.h`) and `Templates.Plants.Controls.HeatPumps.Subsequences.EventSequencingSingle` (from Guideline
  36-2024, adapted there: the pump started first, the heat pump enabled once the pump is proven, the pump stopped 3 min
  after the heat pump; `plantenable.h`, with one pump, no standby and no isolation valves).
- **[ASIHP]** B. Shen, M. Adams, J. R. New, *EnergyPlus Air Source Integrated Heat Pump Model*, ORNL/TM-2016/141,
  Oak Ridge National Laboratory, 30 March 2016. https://info.ornl.gov/sites/publications/Files/Pub62144.pdf
  Background for modelling a variable-speed heat pump in EnergyPlus from capacity and EIR curves given at each speed
  level, with the compressor speed iterated to meet the load above a set minimum speed (sections 1.2–1.4, pp. 2–5).
- **[PRIARONE]** A. Priarone, F. Silenzi, M. Fossa, "Modelling heat pumps with variable EER and COP in EnergyPlus: a
  case study applied to ground source and heat recovery heat pump systems", *Energies* 13(4) (2020) 794.
  https://doi.org/10.3390/en13040794 (CC BY). A peer for fitting curves to a data book: the curve coefficients are not
  published by manufacturers and have to be found by minimising the error against the data book, after recasting the
  data to the model's reference conditions (sections 2 and 4.1). Their fits came within about 7 % of the data book at
  full load and 15 % at part load (section 4.1), the same order as my model's COP error (see Limits).
- **[ZHOU]** J. Zhou, W. Wu, L. Bellamy, D. Bishop, "Thermal energy storage-coupled heat pump systems: review of
  configurations and modelling approaches", *Renewable and Sustainable Energy Reviews* 226 (2026) 116226.
  https://doi.org/10.1016/j.rser.2025.116226 (CC BY 4.0). Background for minimum on and off times (short cycling,
  Table 2) and for curve-based (empirical) heat pump models in place of physics-based ones (sections 4.2.2, 4.3.1).

The handbook describes the field as it stood in 2013–2014. Wherever it is cited for something that has changed
since, the current standard or upstream release is cited as well.

## Design rationale

### Why a gateway with one point model

- The variety of field protocols is permanent: after 14 years of technical and political dispute, the attempt at a
  single international fieldbus was abandoned in favour of the multi-protocol standards IEC 61158 and IEC 61784-1
  [ICT 1.3.2, p. 1-9].
- A modern building is not built from one automation technology, so making different systems work together is the
  central integration problem [ICT 55.4, p. 55-12]. Open standards are what make multi-vendor systems possible and
  keep products available over a building's life [ICT 55.1, p. 55-1]. BACnet itself came out of the cost of
  integrating proprietary systems [ICT 57.2, p. 57-2].
- A separate protocol driver inside each management application leads to vendor lock-in; a single abstract model
  with mappings to each protocol avoids it [ICT 55.4, pp. 55-12–13]. This is the role of the point file and its
  generator: one Annex Z description of each point, from which the Modbus, BACnet, MQTT and OpenRemote
  configurations are produced.
- A gateway translates the meaning of data between protocols, at a real engineering cost; a tunnel only carries one
  protocol across another network unchanged [ICT 55.2.3, p. 55-3; 25.1, p. 25-2]. Serving every point over Modbus,
  BACnet and MQTT at once needs a gateway, so the project builds one. In the gateway design the access point is a
  full member of the field network and stands in for its devices, which need no IP connectivity of their own
  [ICT 22.2.2, p. 22-5].
- A gateway that polls the field network and serves cached values must time-stamp them [ICT 22.4.2, p. 22-12];
  `bmsd` adds a quality to each value as well (see below).
- Modbus registers carry no meaning of their own; how they are used is left to the application
  [ICT 10.2.6, p. 10-10]. The point file and its generated register map supply that meaning for the Modbus TCP
  server, and the same gap explains why clients must be told each value's register count.
- Giving every data item in a distributed system one hierarchical address, as the Interface File System does,
  makes real-time, configuration and diagnostic data reachable the same way [ICT 3.4.1, p. 3-5]. `/dev/bms` applies
  the same idea with QNX path names, one path per point.
- Commercial buildings account for about 23 % of world energy use, which drives the push for building automation
  [ICT 59.1, p. 59-1, citing a 2012 source].

### Command priority in the core

- BACnet resolves competing commands with a 16-level priority array on each commandable object
  [ICT 57.10.2, p. 57-8]. `bmsd` holds this array for every writable point, so BACnet, MQTT, Modbus and operator
  writes all go through the same arbitration.
- Priority 6 is reserved for minimum on and off times, which protect plant such as chillers from short cycling
  [ICT 57.10.4, p. 57-9]. `bmsd` keeps priority 6 free but does not yet enforce minimum times (see Limits).

### Which priority each interface writes at

- BACnet fixes the meaning of only a few priorities (1 and 2 life safety, 5 critical equipment control, 6 minimum
  on/off, 8 Manual Operator) and leaves the rest to each site, which must use one scheme throughout
  (ISO 16484-5:2026 clause 19.2, Table 19-1).
- OPC 30030 suggests that a BACnet-to-OPC UA mapper have a setting for the priority of writes made through OPC UA,
  with 8, Manual Operator, as the default [OPC30030 Annex B.5]. `uagwd` does this (`-w`, default 8).
- Public-building guidelines assign priorities by the role of the commanding source, not by protocol: an operator's
  command from a workstation or HMI is 8 [KBOB 6.3.2, Table 10, p. 32; AMEV 4.3, Table 24, p. 51]. Central
  automatic functions sit at 10 [AMEV] or 12 [KBOB], schedules at 12 [AMEV] or 14 [KBOB], and normal automatic
  operation at 15 or 16. The gateway's machine-to-machine feeds (MQTT and the Modbus TCP server) write at 10, and
  each interface's priority is configurable, so a site can apply its own scheme.

### Latency of small control messages

- Short, latency-sensitive control messages suffer when TCP holds them back [ICT 25.2, p. 25-3; 25.4.1, p. 25-6].
  The Modbus chapter recommends disabling the Nagle algorithm with `TCP_NODELAY` on both client and server
  connections [ICT 10.4.11.1.2, p. 10-25]. The project found the effect in libmodbus on QNX and fixed it that way (see
  [roadmap.md](roadmap.md), upstream contributions).

### Security relies on the platform, not the field protocol

- BACnet's own security services were rarely used in practice [ICT 57.16, p. 57-11]. Modbus has no security at the
  application layer [ICT 55.3.4, p. 55-8]. The gateway therefore enforces access itself: each process runs
  unprivileged with only the abilities it needs, `/dev/bms` has per-path permissions, and every write is logged with
  the writer's pid and uid. Current BACnet adds BACnet Secure Connect (BACnet/SC), which the handbook predates.
- The Modbus/TCP IP allow-list grants access without authenticating the client, so a faked source address defeats it
  [ICT 55.3.4, p. 55-8]. The Modbus TCP server's client allow-list is a filter, not authentication; protection comes
  from the network and from the priority level at which Modbus writes land.

- Classic fieldbus protection only guards against accidental misuse, and an intruder who reaches a building network
  can have almost unlimited access to it [ICT 29.3.1, pp. 29-5–6]. Building-automation security was long neglected
  on the assumption that these networks are isolated from public ones [ICT 61.13, p. 61-16].
- Fieldbus systems are traditionally unaware of security, so a gateway that connects them to IP networks has to
  provide access control itself [ICT 22.4.1, p. 22-11].
- The nodes between network zones have always been the natural place to enforce security; such an access point
  should control access per data object and grant rights by role [ICT 29.5.1, pp. 29-17–18]. The gateway is that
  node: per-point paths with their own permissions, separate MQTT users with their own topic rights, and writes
  from each protocol landing at its own priority.
- Protection should be layered, and most of the effort belongs to organisational measures rather than technology
  alone [ICT 29.2, p. 29-2; 29.5, p. 29-16]. This is why the QNX controls (least privilege, supervised restart,
  audit log) are mapped to ISO/IEC 27001 Annex A controls rather than presented as complete on their own.

### Value, quality and time stamp

- IEC 61850 data carry a value, a quality and the UTC time of the last change, and most telecontrol protocols such
  as IEC 60870-5 and DNP3 carry the same three attributes [ICT 62.3, p. 62-11]. Each `/dev/bms` point carries the
  same triple: value, quality (uninitialised, OK, stale, communication failure, out of range, invalid) and time
  stamp. The gateway's time stamp is taken when the gateway receives the value, not when it changed at the device (see
  Limits).
- A formal configuration description that tools read, instead of data typed into each device by hand, cuts
  configuration time and reduces human error [ICT 62.2, p. 62-6]. The point file plays that role here.
- Embedded gateways that map one data model onto several protocols at once are an established design
  [ICT 62.9, pp. 62-38–39].

### Clock synchronisation

- NTP's distributed, fault-tolerant design suits large networks and its accuracy is enough for typical IT uses;
  PTP is for automation networks that need tight synchronisation [ICT 21.5, p. 21-25]. Building-automation control
  cycles run from about 200 ms to a minute [ICT 61.13, p. 61-16], and IEC 61850 itself uses SNTP for supervisory
  traffic [ICT 62.6, p. 62-22], so the gateway uses NTP (ISO 16484-2 clock requirement, see
  [standards.md](standards.md)).

### Meter protocols on the roadmap

- M-Bus is close to indispensable for sub-metering [ICT 60.2.7, p. 60-11] but its classic security has no
  authentication [ICT 60.2.7, p. 60-12]; current EN 13757-7 adds authenticated modes. DLMS/COSEM is the leading
  standard for meter data exchange [ICT 60.4, p. 60-27].

### Why QNX, stated carefully

- Home and building automation is characterised by the lack of hard real-time constraints [ICT 58.5, p. 58-16].
  Building automation falls in the slowest timing class, with reaction times around 100 ms [ICT 1.6, p. 1-39].
  The case for QNX here rests on fault isolation between processes, supervised restart and predictable timing, not on
  hard real-time deadlines in the building protocols.

## Limits these sources point to

- **The heat pump is simulated**, from a real unit's published tables [CAHV] in the EnergyPlus curve form [EPLUS].
  The fit is exact at the rated point (A7/W45, 40 kW, COP 3.17); against the tables over -15..35 C outdoor and
  35..65 C water its COP error is rms 3 to 5 % for the upper three speeds and 8.5 % (worst 27 %) at the lowest, whose
  table is not smooth. The data book does not say whether its low-ambient figures include defrost; defrost is
  modelled on its own, so its losses may be partly counted twice. `fieldsim.py --hp-model table` runs the earlier
  illustrative map instead.
- **Minimum on and off times** are enforced for the hot-water heat pump by `hw-plant-1` (`plantenable.h`, 15 min default at priority 16); `bmsd` itself still keeps priority 6 reserved rather than enforcing a per-point hold across protocols.
- **BACnet across subnets:** neither a BBMD nor foreign-device registration is implemented, so BACnet/IP clients
  must be on the gateway's subnet.
- **Modbus TCP server:** the allow-list is not authentication (see above).
- **Time stamps** are taken by `bmsd` on receipt; no protocol client passes on a source time stamp from the device.
- **Clock state** is not marked: the gateway starts within seconds of boot, before the clock can be assumed
  synchronised, so the first values and audit entries can carry a wrong time with nothing to show it.
- **Quality** has no substituted, test or blocked states as in IEC 61850; a priority-array override changes the
  command, not the reported value.
