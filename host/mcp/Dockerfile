# MCP server for the QNX building gateway (host/mcp/server.py). Build from the repository root:
#   docker build -f host/mcp/Dockerfile -t qnxhack-mcp:1 .
# SPDX-License-Identifier: Apache-2.0
FROM python:3.12-slim
RUN pip install --no-cache-dir mcp==2.3.0
WORKDIR /app
COPY tools/router/catalog.json host/mcp/server.py ./
USER 65534:65534
EXPOSE 8096
CMD ["python", "-I", "server.py"]
