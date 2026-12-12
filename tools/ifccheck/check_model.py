#!/usr/bin/env python3
"""Check the plant model that pointgen writes: IFC schema and rules, structure, and the IDS file.

usage: check_model.py MODEL.ifc MODEL.ids [--report PREFIX]

Needs IfcOpenShell and IfcTester (LGPL-3.0), installed on the host, not part of the gateway:
  pip install ifcopenshell ifctester pytest       # pytest: IfcOpenShell's EXPRESS rule checker uses it
Exit status 0 when the schema check finds nothing, every IDS specification passes and every point
link is unique; 1 otherwise. --report writes PREFIX.json and PREFIX.html (IfcTester's reports).
"""
import argparse
import json
import sys

import ifcopenshell
import ifcopenshell.util.element as element
import ifcopenshell.validate
from ifctester import ids, reporter

COUNTED = ('IfcSite', 'IfcBuilding', 'IfcBuildingStorey', 'IfcSpace', 'IfcSensor', 'IfcActuator', 'IfcController',
           'IfcPump', 'IfcUnitaryEquipment', 'IfcFlowMeter', 'IfcTank', 'IfcElectricFlowStorageDevice',
           'IfcLightFixture', 'IfcShadingDevice', 'IfcCommunicationsAppliance')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('ifc')
    ap.add_argument('ids')
    ap.add_argument('--report')
    a = ap.parse_args()
    ok = True
    model = ifcopenshell.open(a.ifc)
    print(f'{a.ifc}: {model.schema_identifier}, IfcOpenShell {ifcopenshell.version}')
    log = ifcopenshell.validate.json_logger()
    ifcopenshell.validate.validate(model, log, express_rules=True)
    print(f'schema and EXPRESS rules: {len(log.statements)} issues')
    for st in log.statements[:20]:
        print('  ', str(st)[:300])
    ok &= not log.statements
    for ent in COUNTED:
        print(f'  {ent}: {len(model.by_type(ent))}')
    paths = [props['Path'] for obj in model.by_type('IfcObject')
             for name, props in element.get_psets(obj).items() if name.startswith('QNXGW_Point_')]
    print(f'point links: {len(paths)}, unique: {len(set(paths))}')
    ok &= len(paths) == len(set(paths)) > 0
    # IDS 1.0 cannot express IfcRelFlowControlElements, so the control links are listed here
    for rel in model.by_type('IfcRelFlowControlElements'):
        print(f'  {rel.RelatingFlowElement.Name} <- {", ".join(e.Name for e in rel.RelatedControlElements)}')
    spec = ids.open(a.ids)
    spec.validate(model)
    rep = reporter.Json(spec)
    rep.report()
    result = json.loads(rep.to_string())
    passed = sum(1 for s in result['specifications'] if s['status'])
    print(f'IDS {a.ids}: {passed} of {len(result["specifications"])} specifications pass')
    for s in result['specifications']:
        if not s['status']:
            print('  FAIL', s['name'])
    ok &= passed == len(result['specifications'])
    if a.report:
        with open(a.report + '.json', 'w', encoding='utf-8') as f:
            f.write(rep.to_string())
        html = reporter.Html(spec)
        html.report()
        html.to_file(a.report + '.html')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
