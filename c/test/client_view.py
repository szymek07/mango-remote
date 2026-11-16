"""What does the client see during a KY message? Prints every CAT reply it receives.

Expected: no replies to the server's own reads (AC, FA, FB, ST, FT, MD0, PC, KS, TX,
RM5, RM6, MX, VX); a FA; the client asks itself is still answered.
"""
import os, sys, time, struct
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import testclient as c

s = c.Session('127.0.0.1', 51000)
s.login(*c.credentials(type('A', (), {'user': None})()))
s.open_cat(38400)
def send(cmd):
    s.cat_id = (s.cat_id + 1) & 0xFFFF
    s.send(1, c.request(c.DEV_CAT, c.MID_DATA, s.sid, struct.pack('<HH', s.cat_id, 0) + cmd.encode()))
send('KM1CQ CQ DE K1ABC;'); send('KY01;')
seen, t0, asked = [], time.monotonic(), False
while time.monotonic() - t0 < 14:
    if not asked and time.monotonic() - t0 > 12:
        send('FA;'); asked = True
    got = s.recv(1, 0.5)
    if got and got[1] == (c.MID_DATA | 0x80):
        seen.append(got[2][4:].decode('ascii', 'replace'))
    if int(time.monotonic() - t0) % 2 == 0:
        send('PS;')        # keep the session alive with a harmless query
print('client saw:', ' '.join(seen))
s.close()
