#!/usr/bin/env python3
"""Relay between a client and a real SCU-LAN10 that logs every ctrl and CAT packet.

    capture_relay.py UNIT_IP [LOG] [--base 50000] [--listen 127.0.0.1]

Point the client (SCU-LAN10 Remote, POTACAT, testclient.py) at the listen address;
the relay forwards UDP 50000-50003 both ways and writes one line per packet:
time, direction, port, dev, mid, length, hex and the printable text. User and
password in the login are masked. Audio and scope packets are only counted (a
line every 5 s), except the first few of each. Stop with Ctrl+C.
"""
import argparse, os, select, socket, sys, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
from testclient import Framer  # noqa: E402

NAMES = ['ctrl', 'cat', 'audio', 'scope']


def show(b, limit):
    hx = b[:limit].hex(' ')
    txt = ''.join(chr(c) if 32 <= c < 127 else '.' for c in b[:limit])
    return f'{hx}{" …" if len(b) > limit else ""}  |{txt}|'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('unit')
    ap.add_argument('log', nargs='?', default='capture.log')
    ap.add_argument('--base', type=int, default=50000)
    ap.add_argument('--listen', default='127.0.0.1')
    a = ap.parse_args()
    log = open(a.log, 'a', buffering=1)
    t0 = time.time()
    down, up, client = [], [], [None] * 4
    for i in range(4):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind((a.listen, a.base + i)); down.append(s)
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.connect((a.unit, a.base + i)); up.append(u)
    counts, seen, last_count = {}, {}, time.time()

    def note(direction, port, pkt):
        nonlocal last_count
        t = time.time() - t0
        try:
            dev, mid, payload = Framer.unwrap(pkt)
        except ValueError as e:
            log.write(f'{t:9.3f} {direction} {NAMES[port]:5} undecodable {len(pkt)} B: {e}\n'); return
        if mid == 0x101 and len(payload) >= 68:                  # login: user and password masked
            payload = payload[:2] + b'U' * 33 + b'P' * 33 + payload[68:]
        key = (direction, port, mid)
        seen[key] = seen.get(key, 0) + 1
        if NAMES[port] in ('audio', 'scope') and seen[key] > 3:
            counts[key] = counts.get(key, 0) + 1
            if time.time() - last_count >= 5:
                log.write(f'{t:9.3f} counts ' + ', '.join(f'{d} {NAMES[p]} {m:#x}: {n}' for (d, p, m), n in sorted(counts.items())) + '\n')
                counts.clear(); last_count = time.time()
            return
        limit = 64 if len(payload) > 300 else 300
        log.write(f'{t:9.3f} {direction} {NAMES[port]:5} dev={dev} mid={mid:#06x} len={len(payload)} {show(payload, limit)}\n')
        if len(payload) > 300:                                   # long CAT data: the whole thing in hex
            log.write(f'          full: {payload.hex()}\n')

    print(f'relaying {a.listen}:{a.base}-{a.base + 3} <-> {a.unit}, log {a.log}; Ctrl+C to stop')
    try:
        while True:
            r, _, _ = select.select(down + up, [], [], 1.0)
            for s in r:
                if s in down:
                    i = down.index(s); pkt, addr = s.recvfrom(65536); client[i] = addr
                    note('C>U', i, pkt); up[i].send(pkt)
                else:
                    i = up.index(s); pkt = s.recv(65536)
                    note('U>C', i, pkt)
                    if client[i]: down[i].sendto(pkt, client[i])
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
