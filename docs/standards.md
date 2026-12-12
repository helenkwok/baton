# Standards used

This page says which standards the design follows and where. The standards themselves are not reproduced here;
section references point to the published documents.

| Standard | Used for | Where in this project |
| --- | --- | --- |
| ISO 16484-5:2026 (BACnet, same as ANSI/ASHRAE 135-2024) | Gateway rules (Annex H.2), abstract data model and JSON point format (Annexes Y and Z), device profiles B-GW and GW-EO-B (Annex L) | point file, generator, BACnet gateway server |
| ISO 16484-3 / ISO 16484-4 | Point naming and building-automation function lists | point names, generated function list |
| ISO 16484-2 | Hardware and clock requirements for building-automation stations | clock source (NTP), restart behaviour |
| ISO/IEC 30173 | Digital-twin terms | glossary below |
| ISO/IEC 30186 | Digital-twin maturity, assessed per aspect | self-assessment (planned) |
| ISO/IEC 27001 Annex A, ISO 19650-5 | Security controls, mapped to QNX features (security policy, resource-manager permissions, restart, audit log) | control mapping (planned) |
| ISO 19650-3 | Information flow during operation | data-flow description (planned) |
| IFC 4.3, IDS 1.0 (buildingSMART) | Point semantics on building elements; machine-checkable model requirements | IFC model and IDS file generated from the point file ([bim.md](bim.md)) |
| OPC 30030 (OPC UA for BACnet) | OPC UA information model for the gateway points; write priority as Annex B.5 suggests (configurable, default 8) | OPC UA server (`uagwd`) |
| OASIS oBIX 1.1 (CS01, 2015), oBIX REST binding 1.0 | Points, watches and batch over HTTP with XML; contracts from the CS01 standard library and schema (namespace `http://docs.oasis-open.org/obix/ns/201506`) | oBIX server (`obix/`, `obixd`) |
| SNMPv3 (IETF STD 62: RFC 3411 to 3418), USM with AES (RFC 3826) and HMAC-SHA-2 (RFC 7860); UPS-MIB (RFC 1628) | Reading and writing network cards of UPSs and PDUs, authenticated and encrypted | SNMP client (`snmpcd`), UPS points in the point file |
| EN 13757-2 and EN 13757-3 (M-Bus link and application layer) | Reading meters: REQ_UD2 / RSP_UD, variable data structure, data records with DIF/VIF | M-Bus master (`mbusd`), simulated meter |
| KNX Standard (ISO/IEC 14543-3): KNXnet/IP routing (03.08.05), cEMI (03.06.03), datapoint types (03.07.02) | Reading and commanding KNX devices through group addresses | KNX client (`knxcd`), simulated office devices |
| IEC 62443 | Industrial control system security: referenced for context, not assessed | |

## What we do not claim

- No BACnet Testing Laboratories (BTL) listing or conformance certification. "B-GW" names the profile we follow.
- No overall digital-twin maturity level; ISO/IEC 30186 is applied per aspect only.
- No ISO/IEC 27001 or IEC 62443 certification; the control mapping shows how QNX features support the controls.
- Simulated field devices in the demo (a second Raspberry Pi running open-source BACnet and Modbus devices over real
  wires), not a live building.

## Glossary

To be filled in from ISO/IEC 30173 terms as the twin parts land.
