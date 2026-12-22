"""Simulated FT-710 CAT on a pty: answers queries, logs every command with a timestamp.

Values come from files next to the log (fa.txt, fb.txt, st.txt, md.txt, pc.txt,
ks.txt, swr.txt) so a test can change them while running; FA/MD0/PC set
commands write them, BS00;-BS10; (band stack) a fixed frequency and mode per band. The CW keyer behaves
like the FT-710's: KY plays the text from KM (or inline) for its Morse length
and TX0; does NOT stop it. stuck.txt simulates a key held down by RF on the
rear KEY jack: "key" = keeps transmitting until PS0;, "bi" = BI0; ends it,
"nopo" = stays in TX state without output power. AC003; tunes for tune.txt seconds
(default 2; "hang" = until PS0;, "swr" = 2 s and no match) and reports it in RI0;
like the FT-710; AC002; gets "?;" as on the FT-710. mic.txt "1" = the operator holds the
mic's PTT (TX; and RI0; report transmitting, not keyed by CAT). radio.raw gets every byte received.
The receive controls (AG0, RG0, SQ0, PA0, RA0, GT0, NB0, NL0, NR0, RL0, BC0, BP00, BP01, SH0, IS0,
NA0, CO00-CO03, and for the Transmit card MG, PR0, PL, ML0, ML1) answer from rx.json next to the log and their set commands change it; GT0 answers 4 (AUTO) as
5 (AUTO-MID), as the radio reports the AGC speed it chose.
"""
import json
import os, sys, time, tty
fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
tty.setraw(fd)
tuner = sys.argv[2] if len(sys.argv) > 2 else 'AC001;'
state = {'TX': '0', 'ky_end': 0.0, 'bi': '1', 'power': '1', 'tune_end': 0.0, 'hi_swr': '0'}
km = {}
log = open(sys.argv[3] if len(sys.argv) > 3 else 'radio.log', 'a', buffering=1)
here = os.path.dirname(os.path.abspath(log.name))
rawlog = open(os.path.join(here, "radio.raw"), "ab", buffering=0)
buf = b''
t0 = time.time()


def val(name, default):
    try:
        return open(os.path.join(here, name)).read().strip() or default
    except OSError:
        return default


def tuning():
    """A tune (AC003;) is running."""
    global tuner
    if state['tune_end'] and time.time() >= state['tune_end']:
        state['tune_end'] = 0.0
        tuner = 'AC001;'
    return state['tune_end'] > 0


# receive controls: query -> (answer prefix, digits); the set command is prefix + digits
RX = {'AG0;': ('AG0', 3), 'RG0;': ('RG0', 3), 'SQ0;': ('SQ0', 3), 'PA0;': ('PA0', 1), 'RA0;': ('RA0', 1),
      'GT0;': ('GT0', 1), 'NB0;': ('NB0', 1), 'NL0;': ('NL0', 3), 'NR0;': ('NR0', 1), 'RL0;': ('RL0', 2),
      'BC0;': ('BC0', 1), 'BP00;': ('BP00', 3), 'BP01;': ('BP01', 3), 'SH0;': ('SH00', 2), 'NA0;': ('NA0', 1),
      'CO00;': ('CO00', 4), 'CO01;': ('CO01', 4), 'CO02;': ('CO02', 4), 'CO03;': ('CO03', 4),
      'MG;': ('MG', 3), 'PR0;': ('PR0', 1), 'PL;': ('PL', 3), 'ML0;': ('ML0', 3), 'ML1;': ('ML1', 3)}
RX_DEFAULT = {'AG0': '100', 'RG0': '255', 'SQ0': '000', 'PA0': '1', 'RA0': '0', 'GT0': '2', 'NB0': '0',
              'NL0': '005', 'NR0': '0', 'RL0': '08', 'BC0': '0', 'BP00': '000', 'BP01': '150', 'SH00': '00',
              'NA0': '0', 'IS00': '+0000', 'CO00': '0000', 'CO01': '1000', 'CO02': '0000', 'CO03': '0025',
              'MG': '050', 'PR0': '0', 'PL': '050', 'ML0': '000', 'ML1': '050'}


def rx_get(prefix):
    try:
        d = json.load(open(os.path.join(here, 'rx.json')))
    except (OSError, ValueError):
        d = {}
    return d.get(prefix, RX_DEFAULT[prefix])


def rx_put(prefix, v):
    try:
        d = json.load(open(os.path.join(here, 'rx.json')))
    except (OSError, ValueError):
        d = {}
    d[prefix] = v
    json.dump(d, open(os.path.join(here, 'rx.json'), 'w'))


def rx_command(c):
    """Answer or apply a receive control command; None if it is none of them."""
    if c in RX:
        p, _ = RX[c]
        return p + rx_get(p) + ';'
    if c == 'IS0;':
        return 'IS00' + rx_get('IS00') + ';'
    if c.startswith('KS') and len(c) == 6 and c[2:5].isdigit():
        open(os.path.join(here, 'ks.txt'), 'w').write(str(int(c[2:5]))); return ''
    if c.startswith('IS00') and len(c) == 10 and c[4] in '+-':
        rx_put('IS00', c[4:9]); return ''
    for p, n in RX.values():
        if c.startswith(p) and len(c) == len(p) + n + 1 and c[len(p):-1].isdigit():
            v = c[len(p):-1]
            if p == 'GT0' and v == '4': v = '5'
            rx_put(p, v); return ''
    return None


def tx_now():
    """The TX state right now, with the keyer, a tune and a stuck key taken into account."""
    if tuning():
        return '1'
    if state['ky_end']:
        stuck = val('stuck.txt', '')
        if stuck in ('key', 'nopo') or (stuck == 'bi' and state['bi'] == '1'):
            return '2'
        if stuck == 'bi' and state['bi'] == '0':
            state['ky_end'] = 0.0
            return '0'
        if time.time() < state['ky_end']:
            return '2'
        state['ky_end'] = 0.0
        return '0'
    if state['TX'] == '0' and val('mic.txt', '0') == '1' and state['power'] == '1':
        return '2'                     # the operator holds the mic's PTT: not keyed by CAT
    return state['TX']


while True:
    try:
        got = os.read(fd, 256)
        rawlog.write(got)              # every byte as received, for binary commands
        buf += got
    except OSError:                  # the pty went away: the test is over
        break
    while b';' in buf:
        c, buf = buf.split(b';', 1)
        c = c.decode('latin-1') + ';'      # binary parameters (SP..., E8) are not UTF-8
        log.write(f'{time.time() - t0:7.3f} {c}\n')
        r = rx_command(c)
        if r is not None: pass
        elif c == 'AC;': r = 'AC002;' if tuning() else tuner
        elif c == 'AC002;': r = '?;'
        elif c == 'AC003;':
            how = val('tune.txt', '2')
            state['hi_swr'] = '1' if how == 'swr' else '0'
            state['tune_end'] = time.time() + (1e9 if how == 'hang' else 2.0 if how == 'swr' else float(how))
        elif c == 'RI0;':
            r = 'RI0%s0%s0%s00;' % (state['hi_swr'], tx_now(), '1' if tuning() else '0')
        elif c == 'FA;': r = 'FA%09d;' % int(val('fa.txt', '7107000'))
        elif c == 'FB;': r = 'FB%09d;' % int(val('fb.txt', '14074000'))
        elif c == 'ST;': r = 'ST%s;' % val('st.txt', '0')
        elif c == 'FT;': r = 'FT0;'
        elif c == 'MD0;': r = 'MD0%s;' % val('md.txt', '1')
        elif c == 'PC;': r = 'PC%03d;' % int(val('pc.txt', '10'))
        elif c == 'KS;': r = 'KS%03d;' % int(val('ks.txt', '25'))
        elif c == 'BI;': r = 'BI%s;' % state['bi']
        elif c == 'PS;': r = 'PS%s;' % state['power']
        elif c == 'MX;': r = 'MX0;'
        elif c == 'AI;': r = 'AI%s;' % state.get('ai', '0')
        elif c in ('AI0;', 'AI1;'): state['ai'] = c[2]
        elif c == 'ID;': r = 'ID0800;'                # the FT-710's ID
        elif c == 'VX;': r = 'VX0;'
        elif c == 'TX;': r = 'TX' + tx_now() + ';'
        elif c == 'RM5;':
            # output power: ~100 raw while keyed, none for the "nopo" case (TX state, no RF)
            on = tx_now() != '0' and val('stuck.txt', '') != 'nopo'
            r = f'RM5{100 if on else 0:03d}000;'
        elif c == 'E8;':
            # binary like the FT-710's: 10674 bytes, "E8", data with ';', NUL and CR/LF in it, ';'
            data = bytes((i * 37 + 0xB7) & 0xFF for i in range(10671))
            r = b'E8' + data[:100] + b';\0\r\n' + data[104:] + b';'
        elif c == 'EX040101;': r = 'EX040101FT-710      ;'
        elif c == 'RM6;':
            raw = int(val('swr.txt', '10'))
            r = f'RM6{raw if tx_now() != "0" else 0:03d}000;'
        elif c.startswith('FA') and len(c) == 12: open(os.path.join(here, 'fa.txt'), 'w').write(str(int(c[2:-1])))
        elif c.startswith('FB') and len(c) == 12: open(os.path.join(here, 'fb.txt'), 'w').write(str(int(c[2:-1])))
        elif c in ('ST0;', 'ST1;'): open(os.path.join(here, 'st.txt'), 'w').write(c[2])
        elif c.startswith('MD0') and len(c) == 5: open(os.path.join(here, 'md.txt'), 'w').write(c[3])
        elif c.startswith('BS') and len(c) == 5 and c[2:4].isdigit() and int(c[2:4]) <= 10:   # band stack: a fixed spot per band here
            f, m = [(1840000, '1'), (3700000, '1'), (5357000, '2'), (7074000, '1'), (10136000, 'C'), (14074000, 'C'),
                    (18100000, '2'), (21074000, 'C'), (24915000, '2'), (28074000, 'C'), (50313000, 'C')][int(c[2:4])]
            open(os.path.join(here, 'fa.txt'), 'w').write(str(f)); open(os.path.join(here, 'md.txt'), 'w').write(m)
        elif c.startswith('PC') and len(c) == 6: open(os.path.join(here, 'pc.txt'), 'w').write(str(int(c[2:-1])))
        elif c.startswith('KM') and len(c) > 4: km[c[2]] = c[3:-1]
        elif c.startswith('KY') and len(c) >= 4:
            text = c[4:-1] if ' ' in c else km.get(c[3] if c[2] == '0' else c[2], '')
            wpm = int(val('ks.txt', '25'))
            units = sum(4 if ch == ' ' else 10 for ch in text)   # rough: ~10 units per character
            state['ky_end'] = time.time() + units * 1.2 / wpm + 0.3
        elif c in ('BI0;', 'BI1;'): state['bi'] = c[2]
        elif c in ('TX1;', 'TX2;'): state['TX'] = c[2]
        elif c == 'TX0;':
            state['TX'] = '0'                       # does not stop a running KY message
            if val('tune.txt', '2') != 'hang': state['tune_end'] = 0.0
        elif c == 'PS0;': state['TX'] = '0'; state['ky_end'] = 0.0; state['tune_end'] = 0.0; state['power'] = '0'
        elif c == 'PS1;': state['power'] = '1'
        if r:
            os.write(fd, r if isinstance(r, bytes) else r.encode())
