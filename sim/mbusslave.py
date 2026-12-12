"""M-Bus slave (EN 13757-2 link layer, EN 13757-3 application layer) over TCP for the field simulator.

Answers like a meter behind an M-Bus level converter with a TCP port: SND_NKE and SND_UD with a single character (E5),
REQ_UD2 with an RSP_UD long frame carrying the meter's data records (variable data structure, CI 0x72). Only primary
addressing; the records and their order come from the caller, so the point file decides what the gateway reads.

Frame formats (EN 13757-2):
  short frame  10 C A CS 16                       CS = (C + A) mod 256
  long frame   68 L L 68 C A CI data... CS 16     L = bytes from C to the end of data, CS = their sum mod 256
"""
import asyncio
import logging
import struct

log = logging.getLogger('fieldsim')

ACK = b'\xe5'
SND_NKE, REQ_UD2_A, REQ_UD2_B = 0x40, 0x5B, 0x7B
MEDIUM_COOLING_OUTLET = 0x0A        # cooling load meter, volume measured at the return (outlet)


def manufacturer(code):
    """Three letters -> the 2-byte manufacturer field (EN 13757-3: ((c1-64)*32 + (c2-64))*32 + (c3-64))."""
    a, b, c = (ord(x) - 64 for x in code.upper())
    return struct.pack('<H', (a * 32 + b) * 32 + c)


def bcd(n, digits=8):
    s = f'{n:0{digits}d}'[-digits:]
    return bytes(int(s[i - 2:i]) // 10 * 16 + int(s[i - 2:i]) % 10 for i in range(len(s), 0, -2))


def record(dif, vif, value):
    """One data record: DIF 0x02 = 16-bit integer, 0x04 = 32-bit integer (little-endian, signed)."""
    size = {0x02: 2, 0x04: 4}[dif]
    fmt = {2: '<h', 4: '<i'}[size]
    lo, hi = -(1 << (8 * size - 1)), (1 << (8 * size - 1)) - 1
    return bytes([dif, vif]) + struct.pack(fmt, max(lo, min(hi, int(round(value)))))


def long_frame(c, a, ci, data):
    body = bytes([c, a, ci]) + data
    return bytes([0x68, len(body), len(body), 0x68]) + body + bytes([sum(body) & 0xFF, 0x16])


class Meter:
    """A meter at a primary address; records() returns the (DIF, VIF, value) list in answer order."""

    def __init__(self, address, ident, records, man='ZZZ', version=1, medium=MEDIUM_COOLING_OUTLET):
        self.address, self.ident, self.records = address, ident, records
        self.man, self.version, self.medium = manufacturer(man), version, medium
        self.access = 0
        self.fcb = None

    def rsp_ud(self):
        self.access = (self.access + 1) & 0xFF
        header = bcd(self.ident) + self.man + bytes([self.version, self.medium, self.access, 0x00, 0x00, 0x00])
        data = b''.join(record(d, v, x) for d, v, x in self.records())
        return long_frame(0x08, self.address, 0x72, header + data)


class Bus:
    """TCP server; each connection is one master. Frames are read byte by byte, as a converter passes them."""

    def __init__(self, meters):
        self.meters = {m.address: m for m in meters}
        self.requests = 0

    async def handle(self, reader, writer):
        peer = writer.get_extra_info('peername')
        log.info('mbus: master %s connected', peer)
        try:
            while True:
                start = await reader.readexactly(1)
                if start == b'\x10':
                    c, a, cs, stop = await reader.readexactly(4)
                    if stop != 0x16 or cs != (c + a) & 0xFF:
                        continue                        # bad frame: a slave stays silent
                    m = self.meters.get(a)
                    if not m:
                        continue
                    if c == SND_NKE:
                        m.fcb = None
                        writer.write(ACK)
                    elif c in (REQ_UD2_A, REQ_UD2_B):
                        self.requests += 1
                        writer.write(m.rsp_ud())
                    await writer.drain()
                elif start == b'\x68':
                    l1, l2, s2 = await reader.readexactly(3)
                    if l1 != l2 or s2 != 0x68:
                        continue
                    body = await reader.readexactly(l1)
                    cs, stop = await reader.readexactly(2)
                    if stop != 0x16 or cs != sum(body) & 0xFF:
                        continue
                    if body[1] in self.meters:              # SND_UD (e.g. application reset): acknowledge
                        writer.write(ACK)
                        await writer.drain()
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            log.info('mbus: master %s gone', peer)
            writer.close()


async def serve(meters, host, port):
    bus = Bus(meters)
    server = await asyncio.start_server(bus.handle, host, port)
    log.info('mbus: %d meter(s) at address(es) %s on tcp %s:%d', len(meters), sorted(bus.meters), host, port)
    return server, bus
