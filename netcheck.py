#!/usr/bin/env python3
"""Network check for the SCU-LAN10: the same measurement before and after a network change.

Receive only, the radio never transmits. POTACAT (or FT Control) must be disconnected
from the SCU-LAN10 while it runs: the unit takes one client at a time.

Phases (about 4 minutes in all):
  1. ping      ICMP, 300 x 0.2 s: loss and round trip
  2. login     time to log in
  3. cat       300 x "FA;": CAT round trip, timeouts
  4. audio     180 s of RX audio: lost frames (missing sequence numbers), arrival
               jitter, gaps, plus a health check on the control port every second.
               In receive the unit sends each frame once (twice only after its own TX),
               so a missing sequence number is a frame you do not hear.

  ./netcheck.py --host 192.0.2.20 run --label before
  ./netcheck.py --host <new ip> run --label after
  ./netcheck.py compare netcheck/before-*.json netcheck/after-*.json
"""
import argparse, json, os, re, select, statistics, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import testclient as S

OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'netcheck')


def pct(values, p):
    if not values:
        return None
    v = sorted(values)
    return v[min(len(v) - 1, int(round(p / 100 * (len(v) - 1))))]


def summary(values):
    if not values:
        return {}
    return {'n': len(values), 'min': min(values), 'p50': pct(values, 50), 'p95': pct(values, 95),
            'p99': pct(values, 99), 'max': max(values), 'mean': statistics.fmean(values)}


def phase_ping(host, count):
    out = subprocess.run(['ping', '-n', '-c', str(count), '-i', '0.2', host],
                         capture_output=True, text=True).stdout
    rtts = [float(m) for m in re.findall(r'time=([\d.]+) ms', out)]
    return {'sent': count, 'received': len(rtts), 'loss_pct': 100 * (count - len(rtts)) / count,
            'rtt_ms': summary(rtts)}


def phase_cat(s, count):
    rtts, timeouts, bad = [], 0, 0
    for _ in range(count):
        t0 = time.monotonic()
        r = s.cat('FA;', wait=1.0)
        dt = (time.monotonic() - t0) * 1000
        if not r:
            timeouts += 1
        elif not re.fullmatch(r'FA\d{9};', r):
            bad += 1
        else:
            rtts.append(dt)
        time.sleep(0.05)
    return {'sent': count, 'timeouts': timeouts, 'garbled': bad, 'rtt_ms': summary(rtts)}


def phase_audio(s, seconds):
    s.open_audio()
    s.send_audio(0, b'')                  # Yaesu starts the stream with an empty packet
    a, c = s.sock(2), s.sock(0)
    copies = {}                           # seq (unwrapped) -> copies seen
    arrivals = []                         # monotonic time of each first copy
    last_raw, wraps, frame_ms = None, 0, None
    hc_sent, hc_rtts, hc_pending = 0, [], {}
    hc_out = 0
    end = time.monotonic() + seconds
    next_hc = time.monotonic()
    while (now := time.monotonic()) < end:
        if now >= next_hc:
            s.send(2, S.request(S.DEV_AUDIO, S.MID_HCHK, s.sid))   # keeps the stream alive
            s.send(0, S.request(S.DEV_CTRL, S.MID_HCHK, s.sid))
            hc_sent += 1
            hc_pending[hc_sent] = now
            hc_out = hc_sent
            next_hc = now + 1.0
        r, _, _ = select.select([a, c], [], [], 0.05)
        for sock in r:
            pkt = sock.recv(17000)
            try:
                dev, mid, payload = S.Framer.unwrap(pkt)
            except Exception:
                continue
            t = time.monotonic()
            if sock is c:
                if mid == (S.MID_HCHK | 0x80) and hc_out in hc_pending:
                    hc_rtts.append((t - hc_pending.pop(hc_out)) * 1000)
                continue
            if mid != (S.MID_DATA | 0x80):
                continue
            wv = S.parse_wave(payload)
            raw = wv['seq']
            if last_raw is not None and raw < last_raw and last_raw - raw > 30000:
                wraps += 1
            last_raw = raw if last_raw is None or raw > last_raw or last_raw - raw > 30000 else last_raw
            seq = raw + wraps * 65536
            if seq not in copies:
                copies[seq] = 0
                arrivals.append(t)
                if frame_ms is None and wv['rate']:
                    frame_ms = 1000 * (len(wv['pcm']) / (2 * max(1, wv['channels']))) / wv['rate']
            copies[seq] += 1
    if not copies:
        return {'frames': 0, 'note': 'no audio frames arrived'}
    lo, hi = min(copies), max(copies)
    expected = hi - lo + 1
    both_lost = expected - len(copies)
    one_lost = sum(1 for n in copies.values() if n == 1)
    gaps = [(b - a) * 1000 for a, b in zip(arrivals, arrivals[1:])]
    long_gaps = [g for g in gaps if frame_ms and g > 5 * frame_ms]
    return {
        'seconds': seconds,
        'frame_ms': frame_ms,
        'frames_expected': expected,
        'frames_received': len(copies),
        'both_copies_lost': both_lost,
        'both_copies_lost_pct': 100 * both_lost / expected,
        'one_copy_lost': one_lost,
        'one_copy_lost_pct': 100 * one_lost / expected,
        'inter_arrival_ms': summary(gaps),
        'gaps_over_5_frames': len(long_gaps),
        'longest_gap_ms': max(gaps) if gaps else None,
        'health_checks': {'sent': hc_sent, 'answered': len(hc_rtts), 'rtt_ms': summary(hc_rtts)},
    }


def cmd_run(args):
    os.makedirs(OUT_DIR, exist_ok=True)
    res = {'label': args.label, 'host': args.host, 'started': time.strftime('%Y-%m-%d %H:%M:%S'),
           'route': subprocess.run(['ip', 'route', 'get', args.host], capture_output=True, text=True).stdout.split('\n')[0]}
    print(f'[1/4] ping {args.host} x{args.pings}', flush=True)
    res['ping'] = phase_ping(args.host, args.pings)
    s = S.Session(args.host, args.port)
    try:
        print('[2/4] login', flush=True)
        t0 = time.monotonic()
        s.login(*S.credentials(argparse.Namespace(user=args.user)))
        res['login_ms'] = (time.monotonic() - t0) * 1000
        s.open_cat(args.baud)
        print(f'[3/4] CAT x{args.cat}', flush=True)
        res['cat'] = phase_cat(s, args.cat)
        print(f'[4/4] RX audio {args.seconds:.0f} s', flush=True)
        res['audio'] = phase_audio(s, args.seconds)
    finally:
        s.close()
    path = os.path.join(OUT_DIR, f"{args.label}-{time.strftime('%Y%m%d-%H%M%S')}.json")
    with open(path, 'w') as f:
        json.dump(res, f, indent=2)
    print_report([res])
    print(f'\nsaved: {path}')


ROWS = [
    ('route', lambda r: r.get('route', '')),
    ('ping loss %', lambda r: r['ping']['loss_pct']),
    ('ping RTT p50 ms', lambda r: r['ping']['rtt_ms'].get('p50')),
    ('ping RTT p95 ms', lambda r: r['ping']['rtt_ms'].get('p95')),
    ('ping RTT max ms', lambda r: r['ping']['rtt_ms'].get('max')),
    ('login ms', lambda r: r.get('login_ms')),
    ('CAT timeouts', lambda r: r['cat']['timeouts']),
    ('CAT RTT p50 ms', lambda r: r['cat']['rtt_ms'].get('p50')),
    ('CAT RTT p95 ms', lambda r: r['cat']['rtt_ms'].get('p95')),
    ('CAT RTT max ms', lambda r: r['cat']['rtt_ms'].get('max')),
    ('audio frames lost %', lambda r: r['audio'].get('both_copies_lost_pct')),
    ('audio frames lost (count)', lambda r: r['audio'].get('both_copies_lost')),
    ('audio jitter p95 ms', lambda r: r['audio'].get('inter_arrival_ms', {}).get('p95')),
    ('audio jitter p99 ms', lambda r: r['audio'].get('inter_arrival_ms', {}).get('p99')),
    ('audio gaps > 5 frames', lambda r: r['audio'].get('gaps_over_5_frames')),
    ('audio longest gap ms', lambda r: r['audio'].get('longest_gap_ms')),
    ('health checks unanswered', lambda r: r['audio'].get('health_checks', {}).get('sent', 0) - r['audio'].get('health_checks', {}).get('answered', 0)),
    ('health RTT p95 ms', lambda r: r['audio'].get('health_checks', {}).get('rtt_ms', {}).get('p95')),
]


def fmt(v):
    if v is None:
        return '-'
    if isinstance(v, float):
        return f'{v:.2f}'
    return str(v)


def print_report(results):
    w = max(len(n) for n, _ in ROWS) + 2
    print('\n' + ''.ljust(w) + ''.join(r['label'][:28].ljust(30) for r in results))
    for name, get in ROWS:
        vals = []
        for r in results:
            try:
                vals.append(fmt(get(r)))
            except Exception:
                vals.append('-')
        print(name.ljust(w) + ''.join(v[:28].ljust(30) for v in vals))


def cmd_compare(args):
    results = [json.load(open(p)) for p in args.files]
    print_report(results)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--host', default=os.environ.get('SCU_HOST'))
    ap.add_argument('--port', type=int, default=50000)
    ap.add_argument('--user', default=None)
    ap.add_argument('--baud', type=int, default=38400)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('run')
    p.add_argument('--label', required=True)
    p.add_argument('--pings', type=int, default=300)
    p.add_argument('--cat', type=int, default=300)
    p.add_argument('--seconds', type=float, default=180)
    p = sub.add_parser('compare')
    p.add_argument('files', nargs='+')
    args = ap.parse_args()
    if args.cmd == 'run':
        if not args.host:
            ap.error('--host (or SCU_HOST) missing')
        return cmd_run(args)
    return cmd_compare(args)


if __name__ == '__main__':
    sys.exit(main() or 0)
