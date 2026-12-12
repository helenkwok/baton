#!/bin/sh
# Run the obix library's host tests in a throwaway Debian container (nothing is installed on the host):
#   obix/test-in-docker.sh            (from the repository root, on a machine with Docker)
# SPDX-License-Identifier: Apache-2.0
set -eu
cd "$(dirname "$0")"
docker run --rm -v "$PWD:/src:ro" debian:trixie-slim sh -c '
    apt-get -qq update >/dev/null && apt-get -qq install -y --no-install-recommends gcc make libc6-dev pkg-config \
        libxml2-dev libssl-dev libasan8 libubsan1 >/dev/null 2>&1 &&
    cp -r /src /tmp/obix && make -s -C /tmp/obix test'
