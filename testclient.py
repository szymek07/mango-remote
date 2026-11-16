#!/usr/bin/env python3
"""Test client for the SCU-LAN10 protocol (a real unit or mango-remote): login, CAT, RX and TX audio.

Protocol notes below, implemented for interoperability; framing checked
against the five captured packets in POTACAT's spec (see `selftest`).
Tested on an FT-710 with SCU-LAN10 firmware 202310.

Datagram (UDP, one port per channel: base+0 ctrl, +1 CAT, +2 audio, +3 scope):
  5A 5A | u16 len = inner + 4 | 00 01 | u16 key | inner (scrambled)
  key = xorshift32(counter) & 0xFFFF, counter +1 per packet
  inner[i] ^= (-i & 0xFF) ^ key_lo ^ key_hi
Inner:  u16 dev | u16 mid | u16 len | payload (len bytes)
  Requests start with a u32 session id, replies (mid | 0x80) don't.
dev: 0 login/ctrl, 1 USB CAT, 2 USB audio, 6 scope.
mid: 0x101 login, 0x102 logout, 0x103 open port, 0x104 connect,
     0x105 data, 0x107 health check.

Audio (mid 0x105, dev 2), 24-byte header + PCM:
  u16 seqNo, u8 format (1 S16LE, 3 µ-law), u8 channels, u32 rate,
  u8 resendMode, 7 x 0, u16 playbackLatency, u16 recordLatency,
  u8 playbackVol, u8 recordVol, u16 pcmLen, PCM
Yaesu sends 640 bytes every 10 ms (16 kHz, stereo, S16LE), each packet
twice (resendMode 1). PTT goes over CAT: TX1; / TX0;.

Usage: testclient.py --host IP {selftest,probe,login,cat,rx,tx-tone,tx-wav}
Credentials: ~/.config/mango-remote/credentials (line 1 user, line 2 password,
chmod 600), else SCU_USER/SCU_PASS, else a prompt.
"""

import argparse
import getpass
import math
import os
import select
import socket
import struct
import sys
import time
import wave

DEV_CTRL, DEV_CAT, DEV_AUDIO = 0, 1, 2
MID_LOGIN, MID_LOGOUT, MID_OPEN, MID_CONNECT, MID_DATA, MID_HCHK = 0x101, 0x102, 0x103, 0x104, 0x105, 0x107
MID_NAMES = {0x101: 'Login', 0x102: 'Logout', 0x103: 'Open', 0x104: 'Connect', 0x105: 'Data', 0x107: 'Health'}

AUDIO_RATE, AUDIO_CH = 16000, 2
AUDIO_CHUNK = 640          # 10 ms at 16 kHz stereo S16LE
TX_MAX_SECONDS = 5.0
TX_WAV_MAX_SECONDS = 15.0


def xorshift(x):
    x &= 0xFFFFFFFF
    x ^= (x << 13) & 0xFFFFFFFF
    x ^= x >> 17
    x ^= (x << 15) & 0xFFFFFFFF
    return x


def scramble(data, key):
    kl, kh = key & 0xFF, key >> 8
    return bytes(b ^ ((-i) & 0xFF) ^ kl ^ kh for i, b in enumerate(data))


class Framer:
    """Build/parse frames; the key counter is shared by all channels, as in the DLL."""

    def __init__(self):
        self.counter = 0

    def wrap(self, inner):
        self.counter += 1
        key = xorshift(self.counter) & 0xFFFF
        return struct.pack('<HHHH', 0x5A5A, len(inner) + 4, 0x0100, key) + scramble(inner, key)

    @staticmethod
    def unwrap(pkt):
        if len(pkt) < 14:
            raise ValueError(f'too short ({len(pkt)} B)')
        magic, ln, ver, key = struct.unpack_from('<HHHH', pkt)
        if magic != 0x5A5A:
            raise ValueError(f'bad magic {magic:#06x}')
        if ln != len(pkt) - 4:
            raise ValueError(f'length field {ln}, packet {len(pkt)} B')
        inner = scramble(pkt[8:], key)
        dev, mid, plen = struct.unpack_from('<HHH', inner)
        return dev, mid, inner[6:6 + plen]


def request(dev, mid, sid, body=b''):
    payload = struct.pack('<I', sid) + body
    return struct.pack('<HHH', dev, mid, len(payload)) + payload


def wave_body(seq, pcm, rate=AUDIO_RATE, channels=AUDIO_CH, resend=1, play_lat=2000, rec_lat=2000):
    hdr = struct.pack('<HBBIB7sHHBBH', seq, 1, channels, rate, resend, bytes(7),
                      play_lat, rec_lat, 100, 100, len(pcm))
    return hdr + pcm


def parse_wave(data):
    seq, fmt, ch, rate, resend, _, pl, rl, pv, rv, n = struct.unpack_from('<HBBIB7sHHBBH', data)
    return dict(seq=seq, format=fmt, channels=ch, rate=rate, resend=resend,
                play_lat=pl, rec_lat=rl, play_vol=pv, rec_vol=rv, pcm=data[24:24 + n])


class Session:
    def __init__(self, host, base_port, verbose=False):
        self.host, self.base = host, base_port
        self.verbose = verbose
        self.framer = Framer()
        self.sid = 0
        self.socks = {}

    def sock(self, offset):
        if offset not in self.socks:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect((self.host, self.base + offset))
            self.socks[offset] = s
        return self.socks[offset]

    def send(self, offset, inner):
        if self.verbose:
            dev, mid, ln = struct.unpack_from('<HHH', inner)
            print(f'  -> :{self.base + offset} dev={dev} {MID_NAMES.get(mid, hex(mid))} len={ln}')
        self.sock(offset).send(self.framer.wrap(inner))

    def recv(self, offset, timeout):
        s = self.sock(offset)
        r, _, _ = select.select([s], [], [], timeout)
        if not r:
            return None
        pkt = s.recv(17000)
        dev, mid, payload = Framer.unwrap(pkt)
        if self.verbose:
            print(f'  <- :{self.base + offset} dev={dev} mid={mid:#06x} len={len(payload)} {payload[:24].hex()}')
        return dev, mid, payload

    def expect(self, offset, mid, dev=None, timeout=3.0):
        end = time.monotonic() + timeout
        while (left := end - time.monotonic()) > 0:
            got = self.recv(offset, left)
            if got and got[1] == (mid | 0x80) and (dev is None or got[0] == dev):
                return got
        raise TimeoutError(f'no reply to {MID_NAMES.get(mid, hex(mid))} (mid {mid | 0x80:#06x}) on port {self.base + offset}')

    def health(self, offset=0, dev=DEV_CTRL):
        self.send(offset, request(dev, MID_HCHK, self.sid))
        return self.expect(offset, MID_HCHK, timeout=2.0)

    def login(self, user, password):
        # The unit doesn't answer health checks before login; like POTACAT, send five of them blind first.
        for _ in range(5):
            self.send(0, request(DEV_CTRL, MID_HCHK, 0))
        # 33-byte fields (31 chars + NUL padding), as in POTACAT; with 32 bytes the
        # password started one byte early and the unit stayed silent.
        body = bytes([1, 0]) + user.encode('ascii')[:31].ljust(33, b'\0') + password.encode('ascii')[:31].ljust(33, b'\0')
        self.send(0, struct.pack('<HHH', DEV_CTRL, MID_LOGIN, len(body)) + body)
        try:
            _, _, p = self.expect(0, MID_LOGIN)
        except TimeoutError:
            raise SystemExit('Login: no reply. The unit stays silent on a wrong user/password '
                             'and while another client is connected (disconnect other clients).')
        sid, result = struct.unpack_from('<II', p)
        mac = p[8:14].hex(':')
        if result != 0:
            raise RuntimeError(f'login rejected (result={result}), check user/password')
        self.sid = sid
        return sid, mac

    def logout(self):
        if self.sid:
            body = bytes([1]) + struct.pack('<II', self.sid, 0)
            self.send(0, struct.pack('<HHH', DEV_CTRL, MID_LOGOUT, len(body)) + body)
            try:
                self.expect(0, MID_LOGOUT, timeout=1.0)
            except TimeoutError:
                pass
            self.sid = 0

    def open_cat(self, baud=115200):
        self.send(0, request(DEV_CAT, MID_OPEN, self.sid, struct.pack('<HI', self.base + 1, baud)))
        _, _, p = self.expect(0, MID_OPEN, DEV_CAT)
        self._check(p, 'CAT open')
        self.send(1, request(DEV_CAT, MID_CONNECT, self.sid))
        self.expect(1, MID_CONNECT, DEV_CAT)
        self.cat_id = 0
        # Auto information off, as Yaesu's software does on connect; otherwise
        # unsolicited IF/FA/SS messages mix into the replies. Drop the rest.
        self.cat('AI0;', wait=0.2)
        while self.recv(1, 0.3):
            pass

    def open_audio(self):
        self.send(0, request(DEV_AUDIO, MID_OPEN, self.sid, struct.pack('<H', self.base + 2)))
        _, _, p = self.expect(0, MID_OPEN, DEV_AUDIO)
        self._check(p, 'audio open')
        self.send(2, request(DEV_AUDIO, MID_CONNECT, self.sid))
        self.expect(2, MID_CONNECT, DEV_AUDIO)

    @staticmethod
    def _check(p, what):
        if len(p) >= 4 and struct.unpack_from('<I', p)[0] != 0:
            raise RuntimeError(f'{what}: result={struct.unpack_from("<I", p)[0]}')

    def cat(self, text, wait=1.0):
        """Send one command; return its reply, or '' if none came within `wait` s.

        Only a reply with the command's own two-letter code counts (AC; -> AC...;).
        Taking simply the next reply mixed them up whenever one came late over
        WiFi: a late PC100; was read as the answer to AC; (2026-11-15), and a late
        TX0; could have passed for the read-back after unkeying. Set commands get
        no reply, so they return '' after `wait`; give them a short one.
        """
        code = text[:2].upper()
        self.cat_id = (self.cat_id + 1) & 0xFFFF
        self.send(1, request(DEV_CAT, MID_DATA, self.sid, struct.pack('<HH', self.cat_id, 0) + text.encode('ascii')))
        pending, end = b'', time.monotonic() + wait
        while (left := end - time.monotonic()) > 0:
            got = self.recv(1, left)
            if not got or got[1] != (MID_DATA | 0x80):
                continue
            pid = struct.unpack_from('<H', got[2])[0]
            if pid == getattr(self, 'cat_rx_id', None):
                continue              # the unit sends every reply twice with the same id
            self.cat_rx_id = pid
            pending += got[2][4:]
            while b';' in pending:
                reply, pending = pending.split(b';', 1)
                reply = reply.decode('ascii', 'replace') + ';'
                if reply.upper().startswith(code):
                    return reply
                if self.verbose:
                    print(f'  (ignored reply {reply} while waiting for {code})')
        return ''

    def send_audio(self, seq, pcm, resend=1):
        inner = request(DEV_AUDIO, MID_DATA, self.sid, wave_body(seq, pcm, resend=resend))
        self.send(2, inner)
        if resend == 1:
            self.send(2, inner)

    def close(self):
        try:
            self.logout()
        finally:
            for s in self.socks.values():
                s.close()


CRED_FILE = os.path.expanduser('~/.config/mango-remote/credentials')


def credentials(args):
    """User/password: file (line 1 user, line 2 password, chmod 600), else environment, else prompt."""
    if os.path.exists(CRED_FILE):
        if os.stat(CRED_FILE).st_mode & 0o077:
            sys.exit(f'{CRED_FILE} is readable by others: chmod 600')
        with open(CRED_FILE) as f:
            lines = f.read().splitlines()
        return args.user or lines[0].strip(), lines[1]
    user = args.user or os.environ.get('SCU_USER') or input('User: ')
    pw = os.environ.get('SCU_PASS') or getpass.getpass('Password: ')
    return user, pw


def cmd_selftest(_args):
    """Check framing against the five packets from POTACAT's spec (no network)."""
    known = ['5a5a0e00000101a0a15e585d595a5b585956', '5a5a0e000001024042bdbbbebab9b8bbbab5',
             '5a5a0e00000103e0e31c1a1f1b18191a1b14', '5a5a0e0000010480847b7d787c7f7e7d7c73',
             '5a5a0e000001052025dadcd9dddedfdcddd2']
    f = Framer()
    ok = all(f.wrap(request(DEV_CTRL, MID_HCHK, 0)).hex() == h for h in known)
    print('selftest:', 'OK, all 5 packets byte-identical' if ok else 'FAILED')
    return 0 if ok else 1


def cmd_probe(args):
    s = Session(args.host, args.port, args.verbose)
    try:
        dev, mid, p = s.health()
        print(f'health reply: dev={dev} mid={mid:#06x} result={p.hex()}')
    finally:
        s.close()


def cmd_login(args):
    s = Session(args.host, args.port, args.verbose)
    try:
        sid, mac = s.login(*credentials(args))
        print(f'login OK, session id {sid:#010x}, MAC {mac}')
    finally:
        s.close()


def cmd_cat(args):
    s = Session(args.host, args.port, args.verbose)
    try:
        s.login(*credentials(args))
        s.open_cat(args.baud)
        for c in args.commands:
            print(f'{c} -> {s.cat(c)}')
    finally:
        s.close()


def cmd_rx(args):
    s = Session(args.host, args.port, args.verbose)
    frames, first = 0, None
    try:
        s.login(*credentials(args))
        s.open_audio()
        s.send_audio(0, b'')          # Yaesu starts the stream with an empty packet
        with wave.open(args.out, 'wb') as w:
            w.setnchannels(AUDIO_CH); w.setsampwidth(2); w.setframerate(AUDIO_RATE)
            end, last_hc, last_seq = time.monotonic() + args.seconds, time.monotonic(), None
            while time.monotonic() < end:
                if time.monotonic() - last_hc > 1.0:
                    s.send(2, request(DEV_AUDIO, MID_HCHK, s.sid)); last_hc = time.monotonic()
                got = s.recv(2, 0.2)
                if not got or got[1] != (MID_DATA | 0x80):
                    continue
                wv = parse_wave(got[2])
                if wv['resend'] == 1 and wv['seq'] == last_seq:
                    continue
                last_seq = wv['seq']
                if first is None:
                    first = {k: v for k, v in wv.items() if k != 'pcm'} | {'pcm_bytes': len(wv['pcm'])}
                    print('first RX frame:', first)
                if wv['format'] == 1 and wv['rate'] == AUDIO_RATE and wv['channels'] == AUDIO_CH:
                    w.writeframes(wv['pcm'])
                frames += 1
        print(f'{frames} frames received, saved to {args.out}')
    finally:
        s.close()


def require_tuner(s):
    """Abort before transmitting if the FT-710's tuner is off (AC000;).

    It can be off after power-up; the radio would then transmit untuned.
    """
    ac = s.cat('AC;', wait=2.0)
    if ac != 'AC001;':
        raise SystemExit(f'aborted before TX: tuner not on ({ac or "no reply"}), send AC001; or switch it on at the radio first.')
    print('tuner:', ac)


def transmit(args, chunks, what, lead=10, tail=0):
    """Send the 640-byte blocks from `chunks` every 10 ms between TX1; and TX0;.

    `lead` blocks go out before TX1; (stream running before the radio keys),
    `tail` blocks of silence after the last one so the unit's buffer drains.
    """
    if not args.dummy_load:
        sys.exit('aborted: transmitting needs --dummy-load (confirm a dummy load or a checked antenna/power).')
    s = Session(args.host, args.port, args.verbose)
    keyed = False
    try:
        s.login(*credentials(args))
        s.open_cat(args.baud)
        s.open_audio()
        print('Radio:', s.cat('FA;'), s.cat('MD0;'), s.cat('PC;'))
        require_tuner(s)
        seq = 0
        s.send_audio(seq, b''); seq += 1
        chunks = iter(chunks)
        silence = bytes(AUDIO_CHUNK)
        for _ in range(lead):
            s.send_audio(seq, next(chunks, silence)); seq = (seq + 1) & 0xFFFF; time.sleep(0.01)
        print(f'TX1; ({what})')
        s.cat('TX1;', wait=0.1); keyed = True
        nxt = time.monotonic()
        meters = []                   # (time, reply) - Po/ALC/SWR while transmitting
        t0 = nxt
        for i, block in enumerate([*chunks, *[silence] * tail]):
            s.send_audio(seq, block); seq = (seq + 1) & 0xFFFF
            if i % 25 == 5:           # a meter reading every 250 ms, without waiting for the reply
                s.cat_id = (s.cat_id + 1) & 0xFFFF
                cmd = ('RM5;', 'RM4;', 'RM6;')[(i // 25) % 3]
                s.send(1, request(DEV_CAT, MID_DATA, s.sid, struct.pack('<HH', s.cat_id, 0) + cmd.encode()))
            while (got := s.recv(1, 0)):
                if got[1] == (MID_DATA | 0x80):
                    meters.append((time.monotonic() - t0, got[2][4:].decode('ascii', 'replace')))
            nxt += 0.01
            time.sleep(max(0.0, nxt - time.monotonic()))
        seen = []
        for t, m in meters:           # drop duplicates (the unit sends every reply twice)
            if not seen or seen[-1][1] != m:
                seen.append((t, m))
        print('meters while transmitting:', ' '.join(f'{t:.1f}s:{m}' for t, m in seen) or 'no reply')
    finally:
        released = False
        for _ in range(3):            # always release PTT, also on Ctrl+C
            try:
                s.cat('TX0;', wait=0.1)
                released = s.cat('TX;', wait=1.0).startswith('TX0')
                if released:
                    break
            except Exception as e:
                print(f'TX0; failed in the current session: {type(e).__name__} {e}')
                break
        try:
            s.close()
        except Exception:
            pass
        if keyed and not released:
            # 2026-11-10: at 100 W the session dropped while keyed (ports
            # "refused", probably RF on the USB cable between SCU and radio),
            # TX0; never arrived and the radio stayed keyed. Gone with clip-on
            # ferrites. Fallback: new sessions until TX0; is confirmed.
            released = force_rx(args)
        print('TX0; confirmed' if released else '!!! TX0 NOT CONFIRMED - switch the radio to RX by hand now !!!')


def force_rx(args, attempts=15):
    for i in range(attempts):
        r = Session(args.host, args.port, args.verbose)
        try:
            r.login(*credentials(args))
            r.open_cat(args.baud)
            r.cat('TX0;', wait=0.1)
            if r.cat('TX;', wait=1.5).startswith('TX0'):
                print(f'TX0; confirmed via a new session (attempt {i + 1})')
                return True
        except (Exception, SystemExit) as e:
            print(f'emergency TX0 attempt {i + 1}: {type(e).__name__} {e}')
        finally:
            try:
                r.close()
            except Exception:
                pass
        time.sleep(1)
    return False


def cmd_tx_tone(args):
    seconds = min(args.seconds, TX_MAX_SECONDS)
    amp = int(32767 * 10 ** (args.level_db / 20))
    step = 2 * math.pi * args.freq / AUDIO_RATE
    n = AUDIO_CHUNK // 4

    def blocks():
        phase = 0.0
        for _ in range(int(seconds * 100) + 10):
            out = bytearray()
            for _ in range(n):
                v = int(amp * math.sin(phase)); phase += step
                out += struct.pack('<hh', v, v)
            yield bytes(out)

    transmit(args, blocks(), f'{seconds:.1f} s, {args.freq} Hz, {args.level_db} dBFS')


def load_wav(path, peak_db):
    """WAV (16 bit, any rate, mono/stereo) -> 16 kHz stereo S16LE, peak normalised to peak_db."""
    with wave.open(path) as w:
        if w.getsampwidth() != 2:
            sys.exit(f'{path}: 16-bit WAV only')
        rate, ch = w.getframerate(), w.getnchannels()
        raw = w.readframes(w.getnframes())
    s = struct.unpack(f'<{len(raw) // 2}h', raw)
    mono = [sum(s[i:i + ch]) / ch for i in range(0, len(s), ch)]
    if rate != AUDIO_RATE:            # linear resampling is good enough for a voice test
        n = int(len(mono) * AUDIO_RATE / rate)
        r = rate / AUDIO_RATE
        mono = [mono[min(int(i * r), len(mono) - 2)] + (i * r % 1) * (mono[min(int(i * r) + 1, len(mono) - 1)] - mono[min(int(i * r), len(mono) - 2)]) for i in range(n)]
    peak = max((abs(x) for x in mono), default=0) or 1
    gain = 32767 * 10 ** (peak_db / 20) / peak
    pcm = b''.join(struct.pack('<hh', v, v) for v in (int(max(-32768, min(32767, x * gain))) for x in mono))
    return pcm, len(mono) / AUDIO_RATE, 20 * math.log10(gain)


def cmd_tx_wav(args):
    pcm, seconds, gain_db = load_wav(args.wav, args.peak_db)
    if seconds > TX_WAV_MAX_SECONDS:
        sys.exit(f'{args.wav}: {seconds:.1f} s, at most {TX_WAV_MAX_SECONDS:.0f} s')
    pcm += bytes(-len(pcm) % AUDIO_CHUNK)
    # 10 blocks of silence first: they go out before TX1;, the voice starts after
    blocks = [bytes(AUDIO_CHUNK)] * 10 + [pcm[i:i + AUDIO_CHUNK] for i in range(0, len(pcm), AUDIO_CHUNK)]
    transmit(args, blocks, f'{args.wav}, {seconds:.1f} s, peak {args.peak_db} dBFS, gain {gain_db:+.1f} dB',
             lead=10, tail=50)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--host', default=os.environ.get('SCU_HOST'))
    ap.add_argument('--port', type=int, default=50000, help='base port (default 50000)')
    ap.add_argument('--user', default=None)
    ap.add_argument('--baud', type=int, default=38400, help='CAT baud rate, must match the radio\'s CAT RATE (38400 here on the FT-710)')
    ap.add_argument('-v', '--verbose', action='store_true')
    sub = ap.add_subparsers(dest='cmd', required=True)
    sub.add_parser('selftest')
    sub.add_parser('probe')
    sub.add_parser('login')
    p = sub.add_parser('cat'); p.add_argument('commands', nargs='+')
    p = sub.add_parser('rx'); p.add_argument('--seconds', type=float, default=5); p.add_argument('--out', default='rx.wav')
    p = sub.add_parser('tx-tone')
    p.add_argument('--dummy-load', action='store_true')
    p.add_argument('--seconds', type=float, default=2)
    p.add_argument('--freq', type=float, default=1000)
    p.add_argument('--level-db', type=float, default=-12)
    p = sub.add_parser('tx-wav')
    p.add_argument('wav')
    p.add_argument('--dummy-load', action='store_true')
    p.add_argument('--peak-db', type=float, default=-6, help='peak level after normalisation (default -6 dBFS)')
    args = ap.parse_args()
    if args.cmd != 'selftest' and not args.host:
        ap.error('--host (or SCU_HOST) missing')
    return {'selftest': cmd_selftest, 'probe': cmd_probe, 'login': cmd_login, 'cat': cmd_cat,
            'rx': cmd_rx, 'tx-tone': cmd_tx_tone, 'tx-wav': cmd_tx_wav}[args.cmd](args)


if __name__ == '__main__':
    sys.exit(main() or 0)
