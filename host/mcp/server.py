"""MCP server for the QNX building gateway: the gateway's ten read-only tools, plus "ask".

Every tool is answered on the gateway by askd (gateway/askd.c), over its read-only TCP port, which accepts
only this host's address. Nothing here computes or writes a value: the server passes the call on and returns
askd's JSON (answer text, and every point used with its value, quality, time and building-model element).

Settings (environment):
  ASKD_HOST, ASKD_PORT       askd on the gateway (no default host; port 8097)
  MCP_PORT                   this server's port (8096); the MCP endpoint is /mcp
  MCP_ALLOWED_HOSTS          Host headers to accept, comma-separated (e.g. "192.0.2.20:8096,box:8096")
  CATALOG                    tool catalogue (tools/router/catalog.json)

SPDX-License-Identifier: Apache-2.0
"""
import json
import os
import socket
from typing import Annotated

from mcp.server.mcpserver import MCPServer
from mcp.server.transport_security import TransportSecuritySettings
from pydantic import Field

ASKD = (os.environ['ASKD_HOST'], int(os.environ.get('ASKD_PORT', '8097')))
CATALOG = json.load(open(os.environ.get('CATALOG', 'catalog.json'), encoding='utf-8'))

mcp = MCPServer(
    'qnx-building-gateway',
    instructions='Live, read-only data from a QNX 8.0 building gateway (pump station, air-handling unit, meters, '
                 'UPS, LoRa tank, KNX office, weather, air quality and the South Australian electricity market). '
                 'Each answer names the gateway points it used; quote them. Point paths look like pump-1/speed.')


def askd(request: str) -> dict:
    """One request to askd; its JSON reply."""
    with socket.create_connection(ASKD, timeout=10) as s:
        s.sendall(request.replace('\n', ' ').encode('utf-8') + b'\n')
        data = b''
        while chunk := s.recv(65536):
            data += chunk
    if not data:
        raise RuntimeError('askd closed the connection without an answer (is this host allowed?)')
    reply = json.loads(data)
    if 'error' in reply:
        raise RuntimeError(f"askd: {reply['error']}")
    return reply


def register(tool: dict) -> None:
    name, params = tool['name'], tool.get('parameters', {})
    deco = mcp.tool(name=name, description=tool['description'])
    if not params:
        def fn() -> dict:
            return askd(f'call {name}')
    elif 'point' in params:
        def fn(point: Annotated[str, Field(description=params['point'])]) -> dict:
            return askd(f'call {name} {point}')
    elif 'equipment' in params:
        def fn(equipment: Annotated[str, Field(description=params['equipment'])]) -> dict:
            return askd(f'call {name} {equipment}')
    elif 'target' in params:
        def fn(target: Annotated[str, Field(description=params['target'])] = '') -> dict:
            return askd(f'call {name} {target}')
    else:
        raise SystemExit(f'{name}: unknown parameters {sorted(params)}')
    fn.__name__ = name
    deco(fn)


for t in CATALOG:
    register(t)


@mcp.tool(name='ask', description='Ask the gateway a question in plain English. A small model on the gateway '
                                  'picks the tool (it chose right for 44 of 60 test questions), so prefer the '
                                  'specific tools when one clearly fits; the reply names the tool used and the '
                                  'runner-up.')
def ask(question: Annotated[str, Field(description="the operator's question")]) -> dict:
    return askd(f'ask {question}')


if __name__ == '__main__':
    hosts = [h for h in os.environ.get('MCP_ALLOWED_HOSTS', '').split(',') if h]
    mcp.run('streamable-http', host='0.0.0.0', port=int(os.environ.get('MCP_PORT', '8096')),
            transport_security=TransportSecuritySettings(enable_dns_rebinding_protection=True,
                                                         allowed_hosts=hosts + ['localhost:*', '127.0.0.1:*'],
                                                         allowed_origins=[]))
