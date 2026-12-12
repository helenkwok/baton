#!/usr/bin/env python3
"""Create the gateway's points in OpenRemote (tested with 1.32.2 and 1.34.0): one MQTT agent for the gateway's broker,
a building asset for the site, one thing asset per device and one attribute per point, linked to the
gateway's MQTT topics. Writable points publish to the point's command topic.

Inputs are pointgen outputs (bacnet-objects.json for names, kinds, units and writability; mqtt-topics.json
for topics). Run it next to the OpenRemote manager:

  python3 or-setup.py --objects bacnet-objects.json --topics mqtt-topics.json --site demo-plant \
      --url https://192.0.2.20 --insecure --admin-env .env \
      --broker-host 192.0.2.10 --broker-user openremote < broker.pw

The admin password is read from OR_ADMIN_PASSWORD in --admin-env and the broker password from stdin; neither
is printed. While it runs, a temporary Keycloak service-account client (qnx-gateway-setup) holds the asset
roles; it is removed at the end, also on failure. Running it again updates the existing assets instead of
adding new ones. --check prints the agent status and point values; --check --write ahu-1/x=1 writes a
point. With --modbus-map modbus-map.conf --modbus-host 192.0.2.10, it also adds a Modbus TCP agent for the
gateway's own Modbus TCP server and a thing asset "modbus-tcp" under the site holding every point read (and,
for writable points, written) over Modbus TCP, alongside the MQTT ones. --dry-run prints the assets (with the broker password replaced) without contacting OpenRemote.
SPDX-License-Identifier: Apache-2.0
"""
import argparse
import json
import ssl
import sys
import urllib.parse
import urllib.request

# BACnet engineering units (as written by pointgen) to OpenRemote unit lists
UNITS = {
    "amperes": ["amp"],
    "cubic-meters": ["metre", "cubed"],
    "cubic-meters-per-hour": ["metre", "cubed", "per", "hour"],
    "degrees-celsius": ["celsius"],
    "hertz": ["hertz"],
    "kilopascals": ["kilo", "pascal"],
    "kilowatt-hours": ["kilo", "watt", "hour"],
    "kilowatts": ["kilo", "watt"],
    "megawatts": ["mega", "watt"],
    "micrograms-per-cubic-meter": ["micro", "gram", "per", "metre", "cubed"],
    "minutes": ["minute"],
    "percent": ["percentage"],
    "percent-relative-humidity": ["percentage"],
    "volts": ["volt"],
    "watts-per-square-meter": ["watt", "per", "metre", "squared"],
}
# points whose BACnet units are no-units but which carry a unit text in the point file
UNITS_TEXT = {"kWh/m³": ["kilo", "watt", "hour", "per", "metre", "cubed"]}

AGENT_NAME = "QNX gateway broker"
MODBUS_AGENT_NAME = "QNX gateway Modbus TCP"
MODBUS_ASSET_NAME = "modbus-tcp"


def load_points(objects_file, topics_file):
    objects = json.load(open(objects_file, encoding="utf-8"))["objects"]
    topics = json.load(open(topics_file, encoding="utf-8"))
    points = []
    for o in objects:
        name = o["object-name"]
        t = topics[name]
        units = UNITS.get(o.get("units") or "", None)
        if units is None and o.get("units-text"):
            units = UNITS_TEXT.get(o["units-text"])
        points.append({
            "path": name,
            "device": name.split("/", 1)[0],
            "attr": name.split("/", 1)[1].replace("-", "_"),
            "label": o.get("description") or name,
            "boolean": o["object"].startswith("binary"),
            "units": units,
            "state": t["state"],
            "command": t["command"],
        })
    return points


def attribute(name, vtype, value=None, meta=None):
    a = {"name": name, "type": vtype, "meta": meta or {}}
    if value is not None:
        a["value"] = value
    return a


def load_modbus_map(path):
    """pointgen's modbus-map.conf: path -> (kind, writable, value register, discrete input or None)."""
    rows = {}
    for line in open(path, encoding="utf-8"):
        if line.startswith("#") or not line.strip():
            continue
        _, name, kind, rw, ir, _, _, di = line.rstrip("\n").split("\t")
        rows[name] = (kind, rw == "rw", int(ir), None if di == "-" else int(di))
    return rows


def modbus_attribute(p, row, agent_id, interval):
    """One point read from the gateway's own Modbus TCP server (gateway/mbgwd.c). OpenRemote numbers
    registers from 1, so every address is the server's 0-based address plus one. A float write needs
    registersAmount 2: without it OpenRemote sends FC6 with the value truncated, which mbgwd refuses."""
    kind, writable, ir, di = row
    if kind == "bool":
        link = {"readMemoryArea": "DISCRETE", "readValueType": "BOOL", "readAddress": di + 1}
        if writable:
            link.update(writeMemoryArea="COIL", writeAddress=di + 1)
    else:
        link = {"readMemoryArea": "INPUT", "readValueType": "REAL", "readAddress": ir + 1, "registersAmount": 2}
        if writable:
            link.update(writeMemoryArea="HOLDING", writeAddress=ir + 1)
    link.update(id=agent_id, type="ModbusAgentLink", unitId=1, requestInterval=interval)
    meta = {"agentLink": link, "label": f"{p['label']} (Modbus TCP)", "storeDataPoints": True}
    if p["units"]:
        meta["units"] = p["units"]
    if not writable:
        meta["readOnly"] = True
    name = p["path"].replace("/", "__").replace("-", "_")
    return name, attribute(name, "boolean" if kind == "bool" else "number", meta=meta)


def point_attribute(p, agent_id):
    link = {"id": agent_id, "type": "MQTTAgentLink", "subscriptionTopic": p["state"],
            "valueFilters": [{"type": "jsonPath", "path": "$.value"}]}
    if p["command"]:
        link["publishTopic"] = p["command"]
        link["writeValue"] = "%VALUE%"
    meta = {"agentLink": link, "label": p["label"], "storeDataPoints": True}
    if p["units"]:
        meta["units"] = p["units"]
    if not p["command"]:
        meta["readOnly"] = True
    return attribute(p["attr"], "boolean" if p["boolean"] else "number", meta=meta)


SETUP_CLIENT = "qnx-gateway-setup"
SETUP_ROLES = ("read:assets", "write:assets", "write:attributes", "read:admin", "write:admin")


class Api:
    """The manager accepts tokens issued to its own 'openremote' client, which allows no password grant,
    or to a service account. So this logs in to Keycloak as admin, adds a short-lived service-account
    client with the asset roles (what OpenRemote's own service users are), and removes it in close()."""

    def __init__(self, url, realm, password, insecure=False):
        self.url = url.rstrip("/")
        self.realm = realm
        self.ctx = ssl.create_default_context()
        if insecure:
            # the proxy's default self-signed certificate (a manager on the local network)
            self.ctx.check_hostname = False
            self.ctx.verify_mode = ssl.CERT_NONE
        self.kc = f"{self.url}/auth/admin/realms/master"
        self.admin = self._token({"grant_type": "password", "client_id": "admin-cli",
                                  "username": "admin", "password": password})
        self.client_uuid = None
        self.required = {}
        try:
            secret = self._setup_client()
            self.token = self._token({"grant_type": "client_credentials", "client_id": SETUP_CLIENT,
                                      "client_secret": secret})
        except BaseException:
            self.close()
            raise

    def _request(self, method, url, body=None, token=None, form=None):
        headers = {"Accept": "application/json"}
        data = None
        if form is not None:
            data = urllib.parse.urlencode(form).encode()
        elif body is not None:
            data = json.dumps(body).encode()
            headers["Content-Type"] = "application/json"
        if token:
            headers["Authorization"] = f"Bearer {token}"
        try:
            r = urllib.request.urlopen(urllib.request.Request(url, data=data, method=method, headers=headers),
                                       context=self.ctx)
        except urllib.error.HTTPError as e:
            # error bodies from Keycloak and the manager carry no credentials
            sys.exit(f"{method} {url[len(self.url):]}: HTTP {e.code} {e.read().decode(errors='replace')[:500]}")
        raw = r.read()
        return json.loads(raw) if raw else None

    def _token(self, form):
        return self._request("POST", f"{self.url}/auth/realms/master/protocol/openid-connect/token",
                             form=form)["access_token"]

    def _setup_client(self):
        for c in self._request("GET", f"{self.kc}/clients?clientId={SETUP_CLIENT}", token=self.admin):
            self._request("DELETE", f"{self.kc}/clients/{c['id']}", token=self.admin)  # left by a failed run
        self._request("POST", f"{self.kc}/clients", token=self.admin, body={
            "clientId": SETUP_CLIENT, "enabled": True, "publicClient": False, "serviceAccountsEnabled": True,
            "standardFlowEnabled": False, "directAccessGrantsEnabled": False})
        self.client_uuid = self._request("GET", f"{self.kc}/clients?clientId={SETUP_CLIENT}",
                                         token=self.admin)[0]["id"]
        user = self._request("GET", f"{self.kc}/clients/{self.client_uuid}/service-account-user", token=self.admin)
        orc = self._request("GET", f"{self.kc}/clients?clientId=openremote", token=self.admin)[0]["id"]
        roles = [r for r in self._request("GET", f"{self.kc}/clients/{orc}/roles", token=self.admin)
                 if r["name"] in SETUP_ROLES]
        self._request("POST", f"{self.kc}/users/{user['id']}/role-mappings/clients/{orc}", token=self.admin,
                      body=roles)
        return self._request("GET", f"{self.kc}/clients/{self.client_uuid}/client-secret",
                             token=self.admin)["value"]

    def close(self):
        if self.client_uuid:
            self._request("DELETE", f"{self.kc}/clients/{self.client_uuid}", token=self.admin)
            self.client_uuid = None
            left = self._request("GET", f"{self.kc}/clients?clientId={SETUP_CLIENT}", token=self.admin)
            print(f"temporary client {SETUP_CLIENT}: {'STILL PRESENT' if left else 'removed'}", file=sys.stderr)

    def call(self, method, path, body=None):
        return self._request(method, f"{self.url}/api/{self.realm}{path}", body=body, token=self.token)

    def descriptor_type(self, asset_type, name):
        info = self.call("GET", f"/model/assetInfo/{asset_type}")
        return next(d["type"] for d in info.get("attributeDescriptors", []) if d["name"] == name)

    def upsert(self, existing, asset):
        """Create the asset, or update the one with the same name and parent."""
        # the asset model requires every non-optional attribute to be present, even without a value
        if asset["type"] not in self.required:
            info = self.call("GET", f"/model/assetInfo/{asset['type']}")
            self.required[asset["type"]] = [d for d in info.get("attributeDescriptors", []) if not d.get("optional")]
        for d in self.required[asset["type"]]:
            asset["attributes"].setdefault(d["name"], attribute(d["name"], d["type"]))
        key = (asset["name"], asset.get("parentId"))
        old = existing.get(key)
        if old:
            asset["id"], asset["version"] = old["id"], old["version"]
            self.call("PUT", f"/asset/{old['id']}", asset)
            print(f"updated {asset['type']} {asset['name']}")
            return old["id"]
        new = self.call("POST", "/asset", asset)
        print(f"created {asset['type']} {asset['name']}")
        return new["id"]


def check(api, a):
    found = api.call("POST", "/asset/query", {"realm": {"name": a.realm}})
    by_id = {x["id"]: x for x in found}
    if a.write:
        target, value = a.write.split("=", 1)
        dev, pt = target.split("/", 1)
        asset = next(x for x in found if x["name"] == dev and by_id.get(x.get("parentId"), {}).get("name") == a.site)
        api.call("PUT", f"/asset/{asset['id']}/attribute/{pt.replace('-', '_')}", json.loads(value))
        print(f"wrote {target} = {value}")
        return
    for x in sorted(found, key=lambda x: (x.get("parentId") or "", x["name"])):
        if x["type"].endswith("Agent"):
            print(f"{x['name']}: {x['attributes'].get('agentStatus', {}).get('value')}")
            continue
        for n, at in sorted(x["attributes"].items()):
            if "agentLink" in at.get("meta", {}):
                print(f"{x['name']}/{n} = {at.get('value')}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--objects", required=True)
    ap.add_argument("--topics", required=True)
    ap.add_argument("--site", required=True)
    ap.add_argument("--url", required=True, help="the manager's public URL (OR_HOSTNAME); tokens are tied to it")
    ap.add_argument("--realm", default="master")
    ap.add_argument("--admin-env", help="file with OR_ADMIN_PASSWORD=...")
    ap.add_argument("--broker-host")
    ap.add_argument("--broker-port", type=int, default=1883)
    ap.add_argument("--broker-user", default="openremote")
    ap.add_argument("--modbus-map", help="pointgen's modbus-map.conf; with --modbus-host, also read the points "
                                         "through the gateway's Modbus TCP server")
    ap.add_argument("--modbus-host")
    ap.add_argument("--modbus-port", type=int, default=1502)
    ap.add_argument("--modbus-interval", type=int, default=5000, help="Modbus poll interval in ms (min 1000)")
    ap.add_argument("--insecure", action="store_true", help="accept a self-signed manager certificate")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--check", action="store_true", help="print the agent status and point values; change nothing")
    ap.add_argument("--write", metavar="DEVICE/POINT=VALUE", help="with --check: write one point through OpenRemote")
    a = ap.parse_args()

    points = load_points(a.objects, a.topics)
    devices = sorted({p["device"] for p in points})

    agent = {"type": "MQTTAgent", "name": AGENT_NAME, "realm": a.realm, "attributes": {
        "host": attribute("host", "hostOrIPAddress", a.broker_host),
        "port": attribute("port", "TCP_IPPortNumber", a.broker_port),
        "clientId": attribute("clientId", "text", f"openremote-{a.site}"),
        "usernamePassword": attribute("usernamePassword", "usernameAndPassword",
                                      {"username": a.broker_user, "password": "<stdin>"}),
        # required by the 1.32 agent model even when unused (plain TCP, no client certificate)
        "certificateAlias": attribute("certificateAlias", "text"),
        "websocketPath": attribute("websocketPath", "text"),
    }}

    modbus = None
    if a.modbus_host:
        if not a.modbus_map:
            sys.exit("--modbus-host needs --modbus-map")
        mb_rows = load_modbus_map(a.modbus_map)
        missing = [p["path"] for p in points if p["path"] not in mb_rows]
        if missing:
            sys.exit(f"not in {a.modbus_map}: {', '.join(missing)}")
        modbus = {"type": "ModbusTcpAgent", "name": MODBUS_AGENT_NAME, "realm": a.realm, "attributes": {
            "host": attribute("host", "hostOrIPAddress", a.modbus_host),
            "port": attribute("port", "TCP_IPPortNumber", a.modbus_port),
            # mbgwd's values are float32 ABCD; up to 46 registers per request reads every value in one
            # request (OpenRemote's default is one register per request)
            "deviceConfig": attribute("deviceConfig", "<deviceConfig type>", {"default": {
                "endianFormat": "BIG_ENDIAN", "illegalRegisters": None, "maxRegisterLength": 46}}),
        }}

        def modbus_asset(agent_id, site_id):
            attrs = dict(modbus_attribute(p, mb_rows[p["path"]], agent_id, a.modbus_interval) for p in points)
            return {"type": "ThingAsset", "name": MODBUS_ASSET_NAME, "realm": a.realm, "parentId": site_id,
                    "attributes": attrs}

    if a.dry_run:
        print(json.dumps(agent, indent=1))
        for d in devices:
            attrs = {p["attr"]: point_attribute(p, "<agent>") for p in points if p["device"] == d}
            print(json.dumps({"type": "ThingAsset", "name": d, "attributes": attrs}, indent=1))
        if modbus:
            print(json.dumps(modbus, indent=1))
            print(json.dumps(modbus_asset("<modbus agent>", "<site>"), indent=1))
        return

    if not a.admin_env or not (a.broker_host or a.check):
        sys.exit("--admin-env and --broker-host are needed unless --dry-run")
    admin = None
    for line in open(a.admin_env, encoding="utf-8"):
        if line.startswith("OR_ADMIN_PASSWORD="):
            admin = line.split("=", 1)[1].strip().strip('"').strip("'")
    if not admin:
        sys.exit(f"no OR_ADMIN_PASSWORD in {a.admin_env}")
    broker_pw = "" if a.check else sys.stdin.readline().strip()
    if not broker_pw and not a.check:
        sys.exit("broker password expected on stdin")
    agent["attributes"]["usernamePassword"]["value"]["password"] = broker_pw

    api = Api(a.url, a.realm, admin, a.insecure)
    if a.check:
        try:
            check(api, a)
        finally:
            api.close()
        return
    try:
        found = api.call("POST", "/asset/query", {"realm": {"name": a.realm}, "select": {"attributes": []}})
        existing = {(x["name"], x.get("parentId")): x for x in found or []}

        agent_id = api.upsert(existing, agent)
        site_id = api.upsert(existing, {"type": "BuildingAsset", "name": a.site, "realm": a.realm, "attributes": {
            "gatewayStatus": attribute("gatewayStatus", "text", meta={
                "label": "Gateway status", "readOnly": True,
                "agentLink": {"id": agent_id, "type": "MQTTAgentLink",
                              "subscriptionTopic": f"bms/{a.site}/gateway/status"}}),
        }})
        for d in devices:
            attrs = {p["attr"]: point_attribute(p, agent_id) for p in points if p["device"] == d}
            api.upsert(existing, {"type": "ThingAsset", "name": d, "realm": a.realm, "parentId": site_id,
                                  "attributes": attrs})
        print(f"{len(points)} points on {len(devices)} devices under {a.site}")
        if modbus:
            dc = modbus["attributes"]["deviceConfig"]
            dc["type"] = api.descriptor_type("ModbusTcpAgent", "deviceConfig")
            mb_id = api.upsert(existing, modbus)
            api.upsert(existing, modbus_asset(mb_id, site_id))
            print(f"{len(points)} points through Modbus TCP {a.modbus_host}:{a.modbus_port} in {MODBUS_ASSET_NAME}")
    finally:
        api.close()


if __name__ == "__main__":
    main()
