#!/usr/bin/env python3
"""A UDP proxy between PX4 SITL and fpl that loses chosen MAVLink packets: PX4 itself stays as it is.

PX4 SITL sends its GCS link to UDP 14550 of the host; the proxy takes that port and talks to fpl on
another one, so fpl connects with udp:14650:

    lossy_proxy.py                       everything goes through
    lossy_proxy.py --noecho              PARAM_SET goes through, every PARAM_VALUE that is not an
                                         answer to PARAM_REQUEST_READ of that parameter is dropped
                                         (all the echoes are lost; reading back works)
    lossy_proxy.py --outage-after K --outage S
                                         the K-th PARAM_SET reaches PX4, then nothing passes either
                                         way for S seconds (its echo is lost too)

What it does goes to stderr. Standard library only; run by tools/px4-sitl/run.sh.
"""
import argparse
import select
import signal
import socket
import struct
import sys
import time

PARAM_REQUEST_READ, PARAM_VALUE, PARAM_SET = 20, 22, 23

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--noecho", action="store_true", help="drop the echoes of PARAM_SET")
ap.add_argument("--outage-after", type=int, default=0, metavar="K", help="link down after the K-th PARAM_SET")
ap.add_argument("--outage", type=float, default=6, metavar="S", help="for S seconds (default 6)")
ap.add_argument("--px4-port", type=int, default=14550, help="where PX4 sends (default 14550)")
ap.add_argument("--fpl-port", type=int, default=14650, help="where fpl listens (default 14650)")
a = ap.parse_args()
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

T0 = time.time()


def log(*x):
    print(f"{time.time() - T0:7.2f}", *x, file=sys.stderr, flush=True)


def frames(d):
    """(msgid, payload) of each MAVLink 1/2 frame in a datagram"""
    i = 0
    while i < len(d):
        if d[i] == 0xFD and i + 10 <= len(d):
            n, incompat = d[i + 1], d[i + 2]
            yield d[i + 7] | d[i + 8] << 8 | d[i + 9] << 16, d[i + 10:i + 10 + n]
            i += 12 + n + (13 if incompat & 1 else 0)  # + checksum, + signature
        elif d[i] == 0xFE and i + 6 <= len(d):
            n = d[i + 1]
            yield d[i + 5], d[i + 6:i + 6 + n]
            i += 8 + n
        else:
            i += 1


def field(p, off, size=16):
    return (p + bytes(64))[off:off + size]  # MAVLink 2 trims the zeros at the end of a payload


def name(p, off):
    return field(p, off).split(b"\0")[0].decode(errors="replace")


px4 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
px4.bind(("0.0.0.0", a.px4_port))
fpl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
fpl.bind(("127.0.0.1", 0))
px4_addr = None
fpl_addr = ("127.0.0.1", a.fpl_port)
sets = 0
down_until = 0.0
written = set()  # parameters PARAM_SET was sent for
reads = {}  # parameter -> PARAM_REQUEST_READs not answered yet
log(f"proxy: PX4 -> :{a.px4_port}, fpl udp:{a.fpl_port}")

while True:
    ready, _, _ = select.select([px4, fpl], [], [], 0.2)
    now = time.time()
    if down_until and now >= down_until:
        down_until = 0
        log("--- link up ---")
    for s in ready:
        d, addr = s.recvfrom(65536)
        if s is px4:
            px4_addr = addr
            if down_until:
                continue
            keep = True
            for msgid, p in frames(d):
                if msgid != PARAM_VALUE:
                    continue
                n = name(p, 8)
                value = struct.unpack("<f", field(p, 0, 4))[0]
                if reads.get(n):
                    reads[n] -= 1
                    log(f"PX4 -> PARAM_VALUE {n} {value:g}: the answer to a read, passed")
                elif n in written:
                    keep = not a.noecho
                    log(f"PX4 -> PARAM_VALUE {n} {value:g}: echo, {'passed' if keep else 'DROPPED'}")
            if keep:
                fpl.sendto(d, fpl_addr)
        else:
            if down_until or not px4_addr:
                continue
            outage = False
            for msgid, p in frames(d):
                if msgid == PARAM_SET:
                    n = name(p, 6)
                    sets += 1
                    written.add(n)
                    log(f"fpl -> PARAM_SET #{sets} {n}")
                    outage |= sets == a.outage_after
                elif msgid == PARAM_REQUEST_READ:
                    n = name(p, 4)
                    reads[n] = reads.get(n, 0) + 1
                    log(f"fpl -> PARAM_REQUEST_READ {n}")
            px4.sendto(d, px4_addr)
            if outage:
                down_until = now + a.outage
                log(f"--- link down for {a.outage:g} s ---")
