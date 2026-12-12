# Building model: IFC 4.3 and IDS

The point file also describes the plant as a building model. `tools/pointgen/pointgen.py` writes an
IFC 4.3 model (schema `IFC4X3_ADD2`) and an IDS 1.0 file next to the gateway configuration, so a model
viewer or a digital twin finds every live value through the same names the gateway uses.

- `models/demo-plant.ifc`: the demo plant: spatial tree, data and schematic geometry (walls, equipment, pipes)
- `models/demo-plant.ids`: requirements that check the model against the point file
- `models/demo-plant.ifcx`: the same plant in IFC 5 alpha (IFCX) JSON
- `models/demo-plant-state.ifc.in`, `.ifcx.in`: templates of the live model for the twin updater (below)
- `models/demo-plant-alarms.json`: each point's alarm rule, for the twin's replay (served by the twin updater, below)
- `tools/ifccheck/check_model.py`: schema, EXPRESS rules, structure and IDS check (host tool)

The committed model takes its site position from `points/site.example.json`.

## How the point file maps to IFC

Each piece of equipment names its IFC class and predefined type in
`$extensions."io.github.helenkwok.ifc"`. Points that are separate devices name their own class there;
all other points are properties of their equipment.

| Equipment | IFC element | Points with their own element |
| --- | --- | --- |
| `ahu-1` | IfcUnitaryEquipment AIRHANDLER | supply and return air temperature: IfcSensor TEMPERATURESENSOR; cooling valve: IfcActuator ELECTRICACTUATOR |
| `pump-1` | IfcPump ENDSUCTION | none (drive values are properties of the pump) |
| `flow-meter-1` | IfcFlowMeter WATERMETER | discharge pressure: IfcSensor PRESSURESENSOR, serving `pump-1` |
| `main-meter`, `chw-meter-1` | IfcFlowMeter ENERGYMETER | none |
| `flow-loop-1` | IfcController PROPORTIONAL, serving `pump-1` | none |
| `tank-1` | IfcTank STORAGE, on the site | level: IfcSensor LEVELSENSOR (with the node's battery); water temperature: IfcSensor TEMPERATURESENSOR |
| `basement-leak-1` | IfcSensor MOISTURESENSOR, in the basement | none |
| `ups-1` | IfcElectricFlowStorageDevice UPS | none |
| `office-1` | IfcSpace | light: IfcLightFixture POINTSOURCE; blind: IfcShadingDevice JALOUSIE; temperature: IfcSensor TEMPERATURESENSOR; presence: IfcSensor MOVEMENTSENSOR |
| `weather`, `grid`, `air-quality` | properties of the IfcSite (outside data feeds, not devices) | none |
| (the gateway) | IfcCommunicationsAppliance GATEWAY | none |

- Spatial tree: site, building, ground floor with the plant room and the five office zones, basement.
- Building: the shell follows the US DOE / PNNL Small Office prototype (one floor, 511 m², 27.69 x 18.46 m, a core
  and four perimeter zones 5 m deep, window-to-wall ratio 0.2119, pitched roof;
  [energycodes.gov](https://www.energycodes.gov/prototype-building-models), dimensions only, nothing copied), with the
  zones drawn as rectangles, and a 10 x 7 m plant room added on the north side with the basement under it. The
  prototype cools with rooftop units; this plant keeps its central AHU and an air-cooled chiller.
- Placement: each element's `IfcLocalPlacement` puts it where `$extensions."io.github.helenkwok.place"` says
  (the centre of its base, metres, in its space); spaces and the basement storey are offset the same way
  (`tools/pointgen/layout.py`). The demo layout is illustrative, not a survey; the same positions drive the IFCX
  transforms and the OpenUSD layer ([usd.md](usd.md)).
- Geometry (`tools/pointgen/geometry.py`, the same shapes for IFC 4.3, IFCX and USD; schematic, drawn rather than
  surveyed):
  - every element has a `Body`: a low-poly model built by code from its IFC class and predefined type
    (`tools/pointgen/models.py`: the AHU with its base rails, sections, doors, fan and duct collars; the pump with its
    volute, motor and plinth; the tank with hoops, roof and ladder; meters, cabinets, sensors, the blind, the light),
    inside the size the point file gives it, with a nozzle and flange where a pipe run ends on it. Each material is
    one styled `IfcTriangulatedFaceSet` (closed shells, as the Reference View asks);
  - the building's walls (`IfcWall` SOLIDWALL in the storey; 3.05 m high, 0.3 m outside walls, a partition between
    the plant room and the offices, none between the open-plan zones), each with its doors and windows as
    `IfcOpeningElement`s (IfcRelVoidsElement) filled by an `IfcDoor` or `IfcWindow` (IfcRelFillsElement); the windows
    are spread evenly to the window-to-wall ratio; the wall bodies already have the holes;
  - roofs (`IfcRoof` GABLE_ROOF over the offices, FLAT_ROOF over the plant room);
  - things without points from the point file's `"fixtures"`: switchboard (`IfcElectricDistributionBoard`), controls
    panel (`IfcUnitaryControlElement`), valves, supply diffusers and a return grille (`IfcAirTerminal`), desks, the car
    park (`IfcSlab` PAVING), fence (`IfcRailing` FENCE) and trees (`IfcGeographicElement` VEGETATION), each in its
    space or on the site;
  - two water systems, each leg along one axis, as `IfcPipeSegment` RIGIDSEGMENT with an `IfcPipeFitting` BEND at each
    corner: chilled water (chiller-1 → AHU-1's coil → chiller-1, DN80, through the plant room's outside wall) and water
    supply (water main → isolating valve → pump-1 → flow-meter-1 → tank-1 on the site, DN100);
  - air ducts (`"ducts"`) as `IfcDuctSegment` / `IfcDuctFitting`: supply air from AHU-1 to a diffuser in each zone,
    return air from the core's grille; each part sits in the space (or on the site) it is in;
  - ports in flow order: each part and each end has `IfcDistributionPort`s (PIPE or DUCT; SOURCE, SINK; nested with
    IfcRelNests) joined by `IfcRelConnectsPorts`, so the model says what feeds what;
  - the parts and their ends are grouped in `IfcDistributionSystem`s (CHILLEDWATER, WATERSUPPLY, SUPPLYAIR,
    RETURNAIR) that serve the building;
  - surface styles: a colour per material, walls light and 60 % transparent, glass 65 % transparent, pipes blue.
- Sensors and actuators are linked to the equipment they serve with IfcRelFlowControlElements.
- Meters carry `Pset_FlowMeterTypeCommon.RemoteReading = TRUE`.
- GlobalIds are made from the names (UUID version 5), so they stay the same when the model is generated again.

## The point link

Every point is one property set named `QNXGW_Point_<equipment>/<point>` on its element:

| Property | Example (`pump-1/speed-command`) |
| --- | --- |
| Path | `/dev/bms/pump-1/speed-command` |
| Protocol | `modbus-rtu` |
| Locator | `hr:0` |
| DataType | `real` |
| Writable | `TRUE` |
| DisplayName | Speed command |
| MqttStateTopic, MqttCommandTopic | `bms/demo-plant/pump-1/speed-command`, `.../set` |
| Units, Minimum, Maximum | `percent`, limits from the point file |

`QNXGW_` is this project's prefix: names starting with `Pset_` are reserved for buildingSMART's own
property sets.

## The IDS file

One specification per element: its class, predefined type and name, its spatial container, and the
`Path`, `Protocol` and `Writable` of each of its points. Three more require a specific predefined type
on every sensor, actuator and controller, one checks the gateway element, and one that every pipe segment is part
of a distribution system (IfcRelAssignsToGroup). IDS 1.0 cannot test
IfcRelFlowControlElements, so `check_model.py` lists those links.

## Checking the model

```bash
pip install ifcopenshell ifctester pytest
python3 tools/ifccheck/check_model.py models/demo-plant.ifc models/demo-plant.ids --report ids-report
```

Result on 15 Nov 2026 (65 points, with placements) with IfcOpenShell 0.9.0.post1 and IfcTester 0.9.0 (Python 3.12):

- schema and EXPRESS rules: 0 issues
- 65 point links, all unique; the elements counted per class: 8 IfcSensor, 3 IfcFlowMeter, 2 IfcBuildingStorey, 2 IfcSpace, 1 each of the others
- IDS: 24 of 24 specifications pass

Result on 18 Nov 2026, with the geometry, same tools:

- schema and EXPRESS rules: 0 issues; 65 point links, all unique; IDS: 25 of 25 specifications pass
- IfcOpenShell's geometry engine builds all 43 bodies (20 elements, 12 walls, 7 pipe segments, 4 bends); the model
  spans 21.0 m x 7.3 m x 6.15 m (tank on the site to office wall, basement floor to wall tops)
- the pump has its two ports (SOURCE to the meter, SINK from the AHU); the system has 14 members and serves the building
- a copy without the system grouping fails the pipe specification, as it should
- A copy with one wrong path (`pump-1/power`) fails the `pump-1` specification, as it should.

Result on 19 Nov 2026, the DOE Small Office layout with the chiller (70 points), same tools:

- schema and EXPRESS rules: 0 issues; IDS: 27 of 27 specifications pass (new: chiller-1, ducts in a system); the
  live model from the twin updater the same
- IfcOpenShell builds all 191 bodies (17 walls with 31 openings, 4 doors, 27 windows, 2 roofs, 10 pipe segments,
  24 duct segments and their fittings, the equipment and fixtures); the model spans 52 m x 46 m (the site) and
  -3.0 m to 6.29 m (basement floor to the ridge)
- a copy without the system grouping fails both the pipe and the duct specification, as it should

Updated on 27 Nov 2026 with the air-to-water heat pump (`hp-1`), zone reheat (`reheat-1`), hot-water reset (`hw-reset-1`)
and plant enable (`hw-plant-1`), bringing the point file to 101 points and the IDS file to 31 specifications (31 of 31 pass).
Updated on 6 Dec 2026 with the heat pump's hot-water pump (`hw-pump-1`, an `IfcPump` of type CIRCULATOR with its
run command, status, flow switch and fault), bringing the point file to 105 points and the IDS file to 32
specifications: `tools/ifccheck/check_model.py` (IfcOpenShell 0.9.0.post1) finds 0 schema and rule issues, 105 unique
point links and 32 of 32 specifications passing.

## IFCX (IFC 5 alpha)

pointgen also writes `models/demo-plant.ifcx`, the same plant in IFC 5's JSON format (`ifcx_alpha`,
following buildingSMART's
[IFC5-development](https://github.com/buildingSMART/IFC5-development) main branch of 8 Sep 2026,
commit `1a63082`). IFC 5 is still alpha: the format and schemas may change.

- Node paths are the UUIDs that the IFC 4.3 GlobalIds encode, so one element has the same identity
  in both files.
- Classes use `bsi::ifc::class` (IFC 4.3 class URIs) and names `bsi::ifc::prop::Name`, from the
  imported buildingSMART core schemas.
- Each point is a child node of its element with a `qnxgw::point` attribute: the same `/dev/bms` path,
  protocol, locator, MQTT topics, units and limits as the IFC 4.3 property sets.
- What the alpha schemas have no place for yet is in our own namespace, with its schema in the file:
  `qnxgw::ifc4` (IFC 4.3 GlobalId and predefined type) and `qnxgw::controls` (the control links of
  IfcRelFlowControlElements).
- Where each node sits in its parent is a `usd::xformop` transform (the imported OpenUSD schema `usd@v1`, as
  in buildingSMART's own examples): storeys, spaces and elements, from the same positions as the USD layer and
  the IFC 4.3 `IfcLocalPlacement`s (`$extensions.io.github.helenkwok.place`, `tools/pointgen/layout.py`;
  an illustrative layout, not a survey).

Geometry is written as in buildingSMART's examples (`Domestic Hot Water`, `Hello Wall`): each element, wall and
pipe part has a child node `body` with a `usd::usdgeom::mesh` (points and triangle indices, the same mesh as the
IFC 4.3 body) and `bsi::ifc::presentation::diffuseColor` and `opacity`; ports are `IfcDistributionPort` child nodes
(`port_1`, ...) with `bsi::ifc::system::flowdirection` and `connectsto` (both ways); pipe parts and the end elements
carry `bsi::ifc::system::partofsystem` to the system node, a child of the building with `servicesfacility`.

Checked with buildingSMART's own command-line tool (`src/ifcx-cli`, `compose`, which fetches the
imported schemas and validates every attribute against its schema), built with esbuild in a Node 22
container: the file composes with no errors, 65 point nodes and 24 transforms (15 Nov 2026). As controls, the same
tool rejects a copy with one wrong value type ("Expected "yes" to be of type boolean") and one with a transform
that is not a matrix ("Expected "not a matrix" to be of type array"). With the geometry (18 Nov 2026): composes
with no errors, also with the live state layer (65 states); copies with a colour or mesh of the wrong type are
rejected ("Expected "blue" to be of type array"). With the DOE Small Office layout (19 Nov 2026): composes with no
errors. The IFCX model has no openings: the walls' meshes have the holes, and doors and windows are their own nodes.

## Live state (twin updater)

The committed models carry each point's link, not its value. The twin updater (`host/bento/streams/twin.yaml`, its
own container `twin`) serves them with the latest state of every point on port 8093, read on each request from the
history store, with the gateway's own time stamps:

| URL | What |
| --- | --- |
| `/twin/demo-plant.ifc`, `/twin/demo-plant.ifcx` | the models as committed |
| `/twin/demo-plant-state.ifc` | IFC 4.3: the model plus one property set `QNXGW_State_<equipment>/<point>` per point, on the same element as its `QNXGW_Point_` set |
| `/twin/demo-plant-state.ifcx` | IFC 5 alpha layer to compose over `demo-plant.ifcx`: a `qnxgw::state` attribute on each point node |
| `/twin/demo-plant-history.json?hours=N` | the last N hours (1 to 24) of every point, one sample a minute, for the twin's replay ([host/twin](../host/twin/README.md)) |
| `/twin/demo-plant-alarms.json` | each point's alarm rule, written by `pointgen` (the same rules usdd reads from the stage) |

- **IFC 4.3:** `PresentValue` (`IfcReal`, or `IfcBoolean` for on/off points), `Quality` (`IfcLabel`: `ok`, `stale`,
  `comm-failure`, ...) and `ValueTime` (`IfcDateTime`, UTC, when the gateway measured it). IFC 4.3 has no standard
  property for a live value, so these are the project's own, with the same `QNXGW_` prefix. The `QNXGW_Point_` sets
  do not change, so the IDS file applies to the live model as it is.
- **IFCX:** `qnxgw::state` has `quality`, `time`, `presentValue` (real points) or `presentState` (bool points) and
  `command` (the winning command and its priority), with its schema in the layer. A point with no value yet has no
  `presentValue`; one with no state in the history store has no attribute.
- **How:** `pointgen` writes the two templates (`models/demo-plant-state.ifc.in`, `.ifcx.in`): the IFC one is the
  model with the state sets added and a token where each value goes, the IFCX one lists the point nodes. Bento only
  fills in values, so the STEP entities, GlobalIds and IFCX node paths come from `pointgen` alone.
- **The values are the latest recorded in the history store.** A point with no value since the gateway started (a
  LoRaWAN leak sensor waiting for its next uplink, for example) shows quality `uninitialized` and no value: `mqttd`
  publishes that state with the time it first found the point so (17 Nov 2026), so the state from before the restart
  is no longer the latest.
- **History:** each point's state before the window, then the last state of each point in each minute (QuestDB
  `SAMPLE BY 1m`), with path and quality names listed once and used by index: about 0.6 MB for 12 hours of the
  70-point plant. The container's memory limit is 256 MB for this.
- **OpenUSD:** the third form of the twin, the USD stage, is kept live on the gateway itself (`usdd`, [usd.md](usd.md)).

Checked on 17 Nov 2026 against the running gateway:
- **IFC 4.3 live model:** schema and EXPRESS rules 0 issues, and IDS 24 of 24 (`check_model.py`; 25 of 25 with the
  geometry on 18 Nov). IfcOpenShell reads
  65 state sets, all with a value. Four sampled points agree with `/dev/bms`. The three LoRaWAN leak points then
  showed their state of 12 Nov (quality `ok`) although the gateway had them uninitialized since a restart, because
  `mqttd` did not yet publish uninitialized points. After a simulated uplink on 17 Nov (The Things Stack
  `ttn-lw-cli simulate application-uplink`, payload `00 08 FC 0E 10`: dry, 23 °C, 3.6 V) all three agree with
  `/dev/bms`, with the uplink's time.
- **IFCX layer:** buildingSMART's `ifcx-cli compose demo-plant.ifcx demo-plant-state.ifcx` composes with no errors,
  with `qnxgw::state` on all 65 point nodes. A copy with text where a number belongs is rejected ("Expected "warm"
  to be of type real").
- **Unit tests:** `host/bento/streams/twin_bento_test.yaml` checks the filling-in on a small model
  (`host/bento/testdata/twin`), and `tools/pointgen/test_ifcgen.py` checks the templates.

## Next

- The plant on the map (extruded room outlines or a glTF export).

buildingSMART's IFC and IDS standards are referenced, not copied: no schema or template files from
them are in this repository.
