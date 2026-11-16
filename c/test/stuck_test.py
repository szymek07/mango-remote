"""Drive mango-remote (127.0.0.1:51000) through the stuck-TX cases against fake_radio.py.

    stuck_test.py <case>   case: normal | bi | key | nopo | ptt
Keeps the session alive with FA; every second and prints the radio's TX state.
"""
import os, sys, time, struct
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import testclient as c

case = sys.argv[1]
s = c.Session('127.0.0.1', 51000)
s.login(*c.credentials(type('A', (), {'user': None})()))
s.open_cat(38400)
t0 = time.monotonic()
if case == 'ptt':
    s.cat('TX1;', wait=1.0); time.sleep(1.5); s.cat('TX0;', wait=0.2)
else:
    s.cat('KM1K1ABC;', wait=0.2); s.cat('KY01;', wait=1.0)
seen = []
while time.monotonic() - t0 < 18:
    tx = s.cat('TX;', wait=0.5)
    seen.append(f'{time.monotonic() - t0:.1f}:{tx[2:3] or "?"}')
    time.sleep(0.5)
print(case, 'TX over time:', ' '.join(seen))
if case == 'key':
    print('key again after power-off:', repr(s.cat('TX1;', wait=1.5)))
s.close()
