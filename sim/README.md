# Field-device simulator

Runs the demo plant's field devices on a Linux board (tested on a Raspberry Pi 3B, Raspberry Pi OS, Python 3.13), with
a simple physical model so values change and commands have effects:

| Device | Protocol | Model |
| --- | --- | --- |
| AHU-1 (device 1001) | BACnet/IP, UDP 47808 | supply/return air temperature, PI-controlled cooling valve, supply fan with 3 s start delay, commandable setpoint (priority array) |
| pump-1 (unit 1) | Modbus RTU on the UART | variable-speed drive: run command, speed command, 5 Hz/s ramp, power and current from the pump affinity laws |
| flow-meter-1 (unit 2) | Modbus RTU, same line | flow, totalised volume, discharge pressure |
| main-meter (unit 1) | Modbus TCP, port 1502 | base load + pump + fan + chiller, energy, voltage |
| chiller-1 (unit 2) | Modbus TCP, port 1502 | air-cooled chiller serving AHU-1's coil: runs while the AHU fan runs; leaving and entering water temperature from the coil's chilled water (7 °C supply); power = coil load / COP 3 + 0.8 kW fans |
| tank-1 (LoRa node 1) | raw LoRa, iFrogLab LoRa USB dongle (`--lora`) | 500 m³ storage tank filled by the pump, town demand over the "day"; water temperature; node battery. Sends every 30 s, frames signed with the gateway's key (`--lora-key-file`) |
| chw-meter-1 (M-Bus address 1) | M-Bus slave behind a simulated level converter, TCP 10001 (`sim/mbusslave.py`; `--mbus-port`, `--no-mbus`) | chilled-water energy meter on AHU-1's coil: 7 °C supply, flow and temperature rise follow the cooling valve while the fan runs; energy (kWh), volume (l), power (W), flow (l/h), supply and return temperature (0.1 °C) as EN 13757-3 records |
| office-1 (KNX, 1.1.10) | KNXnet/IP routing, multicast 224.0.23.12 UDP 3671 (`sim/knxsim.py`, xknx 4.1.1; `--knx-ip <board-ip>`) | plant-room office: light actuator (switch 2/1/0, status 2/1/1), blind actuator moving 10 %/s (2/2/0, 2/2/1, DPT 5.001), room temperature sensor every 60 s or on 0.2 K change (2/3/1, DPT 9.001), presence detector (2/4/1, DPT 1.018); status addresses answer reads |
| hp-1 (unit 3) | Modbus TCP, port 1502 | 40 kW air-to-water heat pump on the heating hot-water loop: performance from a real unit's data book (Mitsubishi Electric CAHV-Z450YA-HPB, R290) as EnergyPlus `HeatPump:AirToWater` multi-speed curves fitted by `sim/fit_awhp.py`; inverter part load, cycling with minimum run and off times, frost and defrost, envelope, trips and lockout, 800 l buffer (`sim/heatpump.py`; `--hp-model table` runs the earlier illustrative map) |
| hw-pump-1 (unit 4) | Modbus TCP, port 1502 | the heat pump's constant-speed hot-water pump: run command, status, fault and a flow switch that closes 3 s after it starts; starts on, so a gateway without the pump sequence still heats; the heat pump trips on its own flow switch (alarm 31) after 10 s running without flow |
| ups-1 | SNMPv3 agent (pysnmp), UDP 1161 (`--snmp-key-file`) | 1000 VA UPS of the controls cabinet with the UPS-MIB (RFC 1628): ~37 % load, 28 min on battery from full, 4 h recharge. Mains fails on a schedule (`--ups-outage-every 1800 --ups-outage-for 180`): on battery, input 0 V, alarms, battery low once the run time falls below `upsConfigLowBattTime` (writable, 1 to 60 min). User `gateway`, HMAC-SHA-256 and AES-128 with the passphrases from the gateway's key file |

Registers and BACnet objects come from the point file (`points/demo-plant.csml.json`), through `tools/pointgen`.

```sh
python3 -m venv .venv && .venv/bin/pip install -r sim/requirements.txt
# the last two lines are optional: the radio node, the UPS and the KNX devices
.venv/bin/python sim/fieldsim.py --points points/demo-plant.csml.json --serial /dev/ttyAMA0 --bacnet-address <board-ip>/24 \
    --lora /dev/ttyACM0 --lora-key-file lora-1.key \
    --snmp-key-file ups-1-snmp.key --ups-outage-every 1800 --ups-outage-for 180 --knx-ip <board-ip>
```

The user needs to be in the `dialout` group for the UART and the LoRa dongle; the LoRa key and the SNMP passphrases are
made on the gateway (`gateway/lora-key.sh`, `gateway/snmp-key.sh`, which show how to copy them without displaying them);
ports 1502 and 1161 avoid needing root for Modbus TCP and SNMP. The UPS keeps a fixed SNMP engine id, so the gateway's
session stays valid when the simulator restarts.
pymodbus 3.16 prints deprecation warnings for its datastore classes (removed in pymodbus 4); the version is pinned.

Checked from QNX 8.0 on the Raspberry Pi 4 (2026-11-07): bacnet-stack `bacrp` reads all six AHU-1 objects, `bacwp`
writes the setpoint at priority 8 and the model follows it; Modbus TCP floats read back correctly.
