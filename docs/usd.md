# The plant as an OpenUSD stage

The gateway keeps the plant as a live [OpenUSD](https://openusd.org) stage, on QNX: geometry and point
metadata from the point file, values from `/dev/bms`.

```
points/demo-plant.csml.json --pointgen (usdgen.py)--> models/demo-plant.usda      the plant layer (static)
                                                            |
/dev/bms --read-only--> usdd (QNX, OpenUSD core) --session layer: values, quality, status colours
                            |
                            +--HTTP :8098 (allow list)--> host/twin (three.js) on the host
```

## The plant layer

`tools/pointgen/usdgen.py` writes `models/demo-plant.usda` (Z up, metres) from the same element plan as the
IFC 4.3 model ([bim.md](bim.md)):

- `/Plant/plant_room`, `/Plant/office_1` and the other office zones, `/Plant/basement`, `/Plant/site`: a floor slab each, and except the site,
  `walls` (an `Xform` per wall with a `Mesh` that has the holes for its doors and windows, 40 % opaque), `fixtures`
  (doors, windows with 35 % opaque glass, air terminals, boards, valves, desks, fence, trees: an `Xform` with a `body`
  of meshes, like the equipment, without points) and the roofs (`roof_*` meshes).
- `/Plant/plant_room/chilled_water`, `water_supply`, `supply_air`, `return_air`: the runs from the point file
  (`tools/pointgen/geometry.py`): pipes as a `Cylinder` per straight leg (`axis` X, Y or Z) and a `Sphere` at each
  bend, ducts as a scaled `Cube` per part, with the IFC GlobalIds of the segments and fittings. Walls, fixtures and
  runs have no points, so `usdd` leaves them as they are.
- Each piece of equipment is an `Xform` with a `body`: its low-poly model (`tools/pointgen/models.py`), a `Mesh` per
  material (flat, `subdivisionScheme = "none"`, `displayColor`), the same triangles as the IFC 4.3 and IFCX bodies,
  and a small `status` lamp mesh. It sits where the point file puts it:
  `$extensions.io.github.helenkwok.place` gives each element its position (the centre of its base, in its room),
  size and shape, and the document gives the rooms (origin, size), the gateway and the site's data mast
  (`tools/pointgen/layout.py`). Sensors and actuators that serve a piece of equipment in the same room are its
  children. The demo layout follows the DOE Small Office prototype (five zones, 27.69 x 18.46 m) with a 10 x 7 m
  plant room and the chiller, tank and water main outside ([bim.md](bim.md)); schematic, not a survey; anything the
  point file leaves out is laid out in rows. The IFC 4.3 and IFCX models use the same
  positions ([bim.md](bim.md)).
- Each prim carries the IFC `GlobalId` of its element (`customData.ifcGlobalId`), so the USD prim, the IFC 4.3
  element and the IFCX node of one thing share an identity.
- Each point is an attribute `qnxgw:<point>` (`double` or `bool`) with no value, and `customData` with its
  `/dev/bms` path, name, units and alarm rule, plus `qnxgw:<point>:quality` and `:time`.

Checked with OpenUSD's `usdchecker` (on QNX): "Success!". `tools/pointgen/test_usdgen.py` checks the text.

## usdd

`gateway/usdd.cpp`, C++17 with OpenUSD core for QNX ([ports/openusd](../ports/openusd/README.md)):

- Opens the plant layer and finds every point attribute (by its `customData.path`).
- Every 2 s reads those points from `/dev/bms` (opened read-only) and writes value, quality and time, and for
  each part its status (`ok`, `stale`, `fault`, `alarm`, `no-data`) and colour (`primvars:displayColor` of its
  body), into the stage's session layer. The plant layer on disk is never changed.
- Serves, on the read-only HTTP port of connection `usd` (only the addresses in its allow list; others are
  disconnected unanswered; `GET` only):

| Path | Content |
| --- | --- |
| `/plant.usda` | the composed stage, flattened: geometry, point metadata and the latest values |
| `/live.usda` | the session layer alone: what usdd authored |
| `/view.usda` | the flattened stage without the point attributes, for viewers |
| `/values.json` | the values read back from the stage, by prim path |

- Runs under SLM as uid 1001 (outside bmsd's writers group, like `askd`) from `/data/usdd`, which holds the
  USD libraries, their `plugInfo.json` files and `libtbb` (not `libtbbmalloc`, see the port's README).

Build: OpenUSD with `RPATH=/data/usdd/lib ports/openusd/build.sh ...` (QNX's loader finds a library's
dependencies only through that library's own rpath, and SLM starts usdd as another user, where `$ORIGIN` does not
count), then `make -C gateway usdd USD_ROOT=<that install>`, or `USD_ROOT=... scripts/build-gateway.sh ...`, which
packs `usdd/`.

## Viewer

`host/twin` ([README](../host/twin/README.md)): a three.js page on the host that loads `/view.usda` and
`/values.json` through its own proxy, colours each part by its status, and shows a part's points on hover.
Two limits of three.js 0.187's USD reader shaped this: it cannot read a namespaced attribute whose metadata
block spans lines (hence `/view.usda`), and it applies `displayColor` only to `Mesh` prims, not to `Cube` or
`Cylinder` (so the page colours parts from `values.json`, which usdd reads back from the same stage).

## Next

- `usdd` colours `body` only when it is a single shape, so with the models the stage's status colour is not written
  (the twin takes the status from `values.json`); colouring `body/status` instead needs a small `usdd` change.
- Omniverse: for the video only (NVIDIA's terms); the stage is plain USD.
