# MCP server for the gateway

An [MCP](https://modelcontextprotocol.io) server (Python, official SDK `mcp` 2.3.0, Streamable HTTP) that
offers the gateway's ten read-only tools from `tools/router/catalog.json`, plus `ask` (a plain-English
question routed on the gateway). It holds no data and computes nothing: every call goes to `askd` on the
QNX gateway, which answers from `/dev/bms` and names each point it used, with value, quality, time and the
point's element in the building model.

```
MCP client (e.g. Pi)  --HTTP-->  host/mcp (box, :8096/mcp)  --TCP, one line-->  askd (QNX, :8097)  -->  /dev/bms
```

## The gateway side: askd

`gateway/askd.c` with `askcore.c` (tools, name matching) and `router.c` (the question router):

- **`/dev/ask`**: open read-write, write a request, read the JSON reply, e.g.
  `exec 3<>/dev/ask; printf '%s\n' "is anything wrong" >&3; cat <&3`.
- **TCP**: connection `ask` in the site file, `{ "port": 8097, "allow": "<this host's address>" }`. Any
  other address is disconnected unanswered. One request per connection, 1 KiB at most, 5 s timeout.
- **Requests**: `ask <question>`, `call <tool> [<point, equipment or target>]`, `tools`.
- **Read-only**: askd opens points read-only and uses only the read and priority-array calls. It also runs
  as uid/gid 1001, outside bmsd's writers group, so bmsd refuses a write whatever askd sends. That is why it
  has its own root-owned directory `/data/askd` (the gateway user's home is closed to other users).
- **Who writes at each priority** (for `command_source`): each writer names itself to bmsd with its write
  (`80@8#bacnet 192.168.1.20:47809`; bacgwd gives the BACnet client's address, mbgwd the Modbus TCP client's,
  uagwd and obixd the user, mqttd and ctrld their name), and bmsd keeps that origin, the writer's process id and
  the time per priority slot (`DCMD_BMS_PA_ORIGIN`, the state file and the slog2 audit). The name is what the
  writer says; the process id in bmsd's log is the record to trust. Where a writer gave no name, the label
  comes from `connections.conf`: the MQTT and
  Modbus TCP `command-priority`, each control loop's `priority`, plus priority 8 for plain text writes and
  OPC UA (`uagwd -w 8`) and 10 for oBIX (`obixd -w 10`), as `slm-gateway.xml` starts them. A control loop's
  priority names the loop only on its own command point. BACnet clients choose their own priority, and so can a
  plain text write (`value@priority`).
- **Tests on the build host**: `make -C gateway test` (router parity with `route.py` on 310 questions; the
  ten tools on a recorded `/dev/bms` snapshot, `gateway/testdata/bms-snapshot.txt`).

## Run

```sh
docker build -f host/mcp/Dockerfile -t qnxhack-mcp:1 .          # from the repository root
docker run -d --name qnxhack-mcp -m 256m --cpus 1 --restart unless-stopped -p 8096:8096 \
  -e ASKD_HOST=<gateway address> -e MCP_ALLOWED_HOSTS=<this host>:8096 qnxhack-mcp:1
```

`MCP_ALLOWED_HOSTS` is the SDK's DNS-rebinding protection: requests whose `Host` header is not listed (or
localhost) get HTTP 421. The server has no login. Run it only on a trusted network; it can read, never
write.

## Tested with Pi (14 Nov 2026)

Pi 1.5.2's built-in MCP client (`pi mcp add qnx-gateway --url http://<box>:8096/mcp --exposure direct`)
lists all 11 tools as `mcp__qnx_gateway__*`. With only those tools enabled
(`--tools 'mcp__qnx_gateway__*'`) and model `opencode-go/claude-haiku-5-5`, three operator questions were
answered from gateway data:

| Question | Tools Pi called |
| --- | --- |
| Why is the AHU-1 supply air warmer than its setpoint, and who is holding the supply fan off? | `equipment_status(ahu-1)`, `setpoint_tracking(ahu-1)`, `command_source(ahu-1/supply-fan-command)` |
| Is anything wrong on site right now? | `active_alarms` |
| What will South Australian demand do over the next few hours, and how good is that forecast? | `grid_conditions`, `forecast(grid/sa1-demand)` |

Pi found that the fan command is held off at priority 8, left it alone and said where to find the writer
(bmsd's log), and pointed out that the basement leak sensor has never reported. (During this test, askd
named priority 8 only as a manual operator's plain text write. It now also names OPC UA, which writes at
8 too, so it can't tell those two apart.)
Run `pi -p` with stdin closed (`</dev/null`); otherwise it waits for input.
