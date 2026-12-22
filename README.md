# mango-remote: an open SCU-LAN10 replacement

> **This is a fork.** The original is [mango-remote by phil](https://git.syslinx.org/phil/mango-remote);
> this copy ([github.com/szymek07/mango-remote](https://github.com/szymek07/mango-remote)) was forked from
> it and changed: a rigctld port for logging programs such as WaveLogGate, Mode, Power and Receiver
> cards on the phone page (the radio's receive controls: AF and RF gain, preamp, attenuator, AGC, NB, DNR,
> DNF, notch, contour, APF, width, IF shift, squelch), a Transmit card (MIC gain, processor, monitor, keyer
> speed; only with transmitting allowed), and releases built by GitHub Actions with an installer that runs on the router (one
> command, no build on your computer: [INSTALL.md](INSTALL.md)). The original's changes are merged in
> now and then (see "This fork" at the end). Questions about this fork's changes belong here, not to the
> original's author.

Yaesu sells the SCU-LAN10 to operate the FT-710 and similar radios over a network. It is a small box
that sits between the radio's USB port and the LAN, and it costs several hundred euros. Inside, the job is
modest: pass CAT commands, audio and the band scope between USB and UDP.

A travel router with OpenWrt does the same job. The GL.iNet GL-MT300N-V2 "Mango" costs about 30 euros,
has a USB port, and draws a few watts. `mango-remote` runs on it, talks to the FT-710 over USB, and speaks the
SCU-LAN10 protocol on the network. Programs written for the SCU-LAN10, such as
[POTACAT](https://github.com/Waffleslop/POTACAT) on the desktop,
[FT-Control](https://ham-radio-apps.com/ft-control-for-yaesu/) on iPhone and iPad, or Yaesu's own
SCU-LAN10 Remote for Windows (download on Yaesu's
[FT-710 page](https://www.yaesu.com/product-detail.aspx?Model=FT-710&CatName=HF+Transceivers%2FAmplifiers)),
connect to it as they would to the real unit: CAT, receive and transmit audio, band scope.

Because the router is an ordinary Linux machine, it can do more than the box it replaces:

- Checks before every transmission: tuner on, frequency inside the band plan, power within the licence
  class, SWR guard while keyed, a longest-PTT limit, and `TX0;` after a client goes quiet.
- A web page for the phone: radio on and off, tune (the radio's tuner, checked like a transmission),
  unkey, the client that is connected and which program it
  runs.
- A WSPR beacon generated on the router, sent on request or on a daily schedule that switches the radio on
  before and off after, with a map of who heard it (from wspr.live).
- Home Assistant over MQTT: power switch, transmit state, beacon controls.
- Listening to the receiver in the browser on the phone page, with frequency and mode, with or without a
  client; mode and power buttons that light up the radio's setting.
- A rigctld port for logging programs (WaveLogGate and others): frequency, mode and power whoever holds the
  one SCU-LAN10 session, never transmitting.
- The radio's receive controls on the phone page: AF and RF gain, preamp (IPO, AMP 1, AMP 2), attenuator,
  AGC, noise blanker, DNR, DNF, manual notch, contour, APF, width, IF shift, narrow, squelch, the current
  settings lit; and, with transmitting allowed, MIC gain, speech processor, monitor and CW keyer speed.
- Switching the radio off when nobody has used it for a set time, if it was switched on remotely.
- Open source code that can be read, changed and extended.

Why this project exists: the SCU-LAN10's protocol is not published, and its software and firmware are
closed. Anyone who wants to use the radio over the network with other programs, add a safety check or run
it from a cheaper or more capable device depends on Yaesu. `mango-remote` is written independently and speaks
the same protocol for one reason: so that programs written for the SCU-LAN10 work with it. It contains no
Yaesu code or firmware and does not modify the radio.

Not affiliated with or endorsed by Yaesu. Yaesu, FT-710 and SCU-LAN10 are trademarks of their owners and
are named here only to say what this software works with.

**Use at your own risk.** This software switches a transmitter on and off and keys it. It comes without
any warranty (see the licence). The author is not liable for damage to the radio, the router, antennas or
other equipment, for interference, or for transmissions that break the rules where you operate. You are
responsible as the licensed operator for everything your station sends.

Installation: see [INSTALL.md](INSTALL.md); in short, from a computer with SSH access to the router:
`curl -fLO https://raw.githubusercontent.com/szymek07/mango-remote/main/openwrt/remote-install.sh && sh remote-install.sh ROUTER`.

![The Mango (yellow) on top of an FT-710, next to Yaesu's SCU-LAN10 it replaces](docs/ft710-mango.jpg)

The phone page (`openwrt/www/mango-remote/`), here with POTACAT connected and the WSPR beacon's receivers of the
last 24 hours:

![Phone page on a desktop: radio state, WSPR send, heard-by map and list](docs/desktop.png)

<p>
<img src="docs/phone-radio.png" width="300" alt="Phone page, Radio tab">
<img src="docs/phone-spots.png" width="300" alt="Phone page, heard by (WSPR tab)">
</p>

Parts:

- `c/mango-remote.c` – the server (C, static, about 280 KB). Safety rules and protocol notes in the file header.
- `c/wspr.c` – WSPR encoder and tone generator for the beacon (see below).
- `c/mango-remote-mqtt.c` – Home Assistant bridge over MQTT (separate process, see below).
- `openwrt/mango-remote.init` – procd service for the Mango; settings in `openwrt/mango-remote.config` (`/etc/config/mango-remote`).
- `openwrt/luci/` – a LuCI entry (Services → Radio remote) that links to the phone page, where everything
  is. `openwrt/deploy.sh <router>` installs server, service, config and pages.
- `openwrt/www/mango-remote/` – a phone page at `http://<router>/mango-remote/` (icon, web app manifest for the
  home screen). Tabs Radio / WSPR / Settings (bottom bar on a phone, a row at the top on a desktop; two columns
  on a desktop: Radio, Listen and Receiver left, Power, Band, Mode and Transmit right; WSPR has "Send WSPR
  now" and Schedule left, "Heard by" right; Settings has Station, WSPR beacon and Home Assistant left,
  Radio and audio and the log right), the version in the footer, the radio state in the header on every tab, one save bar that appears only with unsaved
  changes. Contents: status, radio on/off, unkey, a series of N beacon transmissions (one every 2/4/6/10 min)
  on the bands picked there, in turn from the first (`wspr send N K HZ,HZ`; no restart), "heard by" (receivers as list and
  map, a table per band – transmissions heard, spots, spots per transmission, receivers, farthest, best
  SNR – straight from wspr.live in the browser; Leaflet from cdnjs, OpenStreetMap tiles), beacon and
  station settings. Radio power shows as on/off: the CAT chip runs on USB power and stays when the
  radio is off, the audio codec goes; without a client the server also asks `PS;` every 3 s. It
  logs in to rpcd as root over `/ubus` (session kept 24 h in the browser) and uses the same status
  and control files as LuCI. Every setting is there (Settings tab), and the last log lines.
- `openwrt/install.sh` – installs or updates a release on the router (packages, files, credentials,
  service); `openwrt/remote-install.sh` brings a release there from a computer; `openwrt/package.sh` packs a build into such a release; `.github/workflows/release.yml` builds
  and publishes one for every tag `v*`.
- `c/test/` – a simulated radio on a pseudo terminal, to test the keying logic without RF.
- `testclient.py` – test client for the SCU-LAN10 protocol (login, CAT, RX and TX audio), see below.
- `netcheck.py` – before/after measurement of the network path (ping, CAT round trip, RX audio gaps).

## Build, deploy, test

```sh
MANGO=192.0.2.10   # the router's address
make -C c ZIG=/path/to/zig     # mango-remote (x86_64) + mango-remote-mipsel; with Nix: ZIG=$(nix build --no-link --print-out-paths nixpkgs#zig)/bin/zig
./openwrt/deploy.sh $MANGO   # server, init script, default config (kept if present), LuCI page; restarts the service
c/test/start.sh [AC000;]   # simulated radio + server on 127.0.0.1:51000
c/test/stop.sh
```

On the Mango: `/usr/share/mango-remote/mango-remote`, service `/etc/init.d/mango-remote` (starts at boot), credentials
`/etc/mango-remote/credentials` (line 1 user, line 2 password, mode 600), settings `/etc/config/mango-remote`
(`allow_tx` off by default). The server writes `/tmp/mango-remote.status`
(JSON, every second) and reads `/tmp/mango-remote.ctl`, which accepts only `power on`, `power off`, `unkey`,
`atu tune` (the radio's tuner on the dial frequency: `AC003;` on the FT-710, which answers `?;` to `AC002;`,
`AC002;` on the others; band plan and power checked as for a carrier there, the tuner may be off; the end
read from `RI0;` on the FT-710, `TX;` on the others, the SWR (`RM6;`) at the end shown; no SWR guard while it tunes, the stuck-TX watchdog
after; stopped after 30 s), `tune HZ`, `mode LSB|USB|CW-U|CW-L|AM|FM|DATA-U|DATA-L|RTTY-L|RTTY-U`, `power W` (5–100 W, `PC`; the
three refused while transmitting), `band 160|80|60|40|30|20|17|15|12|10|6` (the radio's band stack, `BS00;`–`BS10;`:
its last frequency and mode on that band; refused while transmitting or with the radio off), `rx NAME VALUE` and `txc NAME VALUE` (the receive and transmit controls, see "Receiver card";
refused while transmitting, `txc` also without `allow_tx`), `panel` (the page is open: read the receive controls), `wspr next`, `wspr send N K [HZ,HZ...]` (N transmissions, one in every K-th slot, on these dial frequencies in turn from the first) and `wspr cancel` – the web page cannot send arbitrary CAT. Packages: `kmod-usb-audio kmod-usb-serial-cp210x alsa-utils`.

Checked against the simulated radio: `TX1;` and `KY` go out only after `AC001;` and are refused on
`AC000;` or without an answer; `TX0;` after 2 s of client silence; commands queued behind a held-back
`TX0;` keep their order. `atu tune`: refused outside the band plan, above the power limit and receive-only;
done when the radio's tune digit drops, high SWR reported; unkey stops it; a tune that hangs gets `TX0;`
after 30 s and the watchdog switches the radio off.

A refused key, CW or tune command from the client (`TX1;`, `KY…`, `AC003;`, or a `PC` above a cap while
transmitting) gets `?;`, the radio's own answer to a command it cannot carry out, once even when the client
sends the command twice. The reason is in the log and the status file only (`last_refusal`); refusals of the
web page's tune and of the beacon go nowhere else.

Only one client at a time, like the real unit: any login with valid credentials takes the session over,
from any address; the old client gets no more answers. Close POTACAT before measuring with the test client.

## Band plans

Before every key-down the server checks that the whole signal lies inside the band plan and that the power
setting is within the limit there (`band_plan`, Settings tab "Band plan"):

| `band_plan` | Rules |
|---|---|
| `de-a` (default) | Germany, class A (AFuV Anlage 1): bands and power limits, no mode subbands |
| `us-e`, `us-a`, `us-g`, `us-t` | USA, FCC Part 97: Amateur Extra, Advanced, General, Technician – bands, mode subbands (CW, data, phone) and power limits; 60 m as in force from 13 February 2026: 5351.5–5366.5 kHz at 9.15 W ERP and the four channels 5332, 5348, 5373 and 5405 kHz at 100 W ERP (phone and data with the carrier 1.5 kHz below the centre, CW on the centre) |
| `none` | no check |

The occupied bandwidth is estimated from the mode (SSB 3 kHz, CW 1 kHz, AM 10 kHz, FM 16 kHz), ERP limits are
applied to the transmitter power (the antenna gain is unknown), and 2200 m and 630 m are not in the US plans.
The plans are tables in `c/mango-remote.c` (`PLAN_*`); others are welcome. Check them against the rules
that apply to you: the check is a safety net, not a substitute for knowing your privileges. The US tables
were last compared with 47 CFR 97.301, 97.303(h), 97.305 and 97.313 as amended by 91 FR 1430 (January 2026);
`c/test/plan_test.c` checks cases from both rule sets.

### Power caps

`power_cap` (Settings tab "Power caps", `--power-cap`) adds the station's own limits on top of the band plan,
for equipment that cannot take the radio's full power – a transverter on 10 m that takes 5 W, for example:
`28000000-29700000:5` (Hz-Hz:W, up to 8, comma separated). A cap applies whenever the signal touches its
range, also with `band_plan` `none`:

- Before every key-down, CW message, tune and beacon slot the radio's power setting (`PC;`) must be at or
  below the cap, or the key is refused.
- While transmitting, a client's `PC` command above the cap is refused, and the server reads the power
  every second: turned up at the radio, it unkeys (`TX0;`) within a second.
- A setting that does not parse refuses every transmission until it is fixed, so a typo never removes a
  cap silently. The log and the status (`power_cap`, `power_cap_ok`) show what is in force.
- "Pause…" on the Radio tab (control command `cap pause MIN`, 1–120 min) lifts the caps for a while, for
  when the equipment they protect is disconnected; "Resume now" (`cap resume`) ends it early. The pause
  ends by itself, is not kept over a restart (`power_cap_paused_s` in the status counts down), and does not
  cover an invalid setting. When it ends during a transmission above a cap, the next power read unkeys.

## WSPR beacon

While no client is connected, mango-remote can send WSPR (type 1: plain callsign, 4-character locator, power in
dBm) in a share of the even-minute slots (Settings tab "WSPR beacon", UCI `wspr_*`, off by default):

- 6 s before the slot it saves the radio's VFO A frequency, mode and power, then sets the beacon dial
  frequency (the list is used in turn), DATA-U and the beacon power. At +0.6 s the same pre-key checks as
  for a client run (tuner on, band plan, power, lockouts), plus: transmit frequency = beacon frequency
  (no split), mode DATA-U. Then `TX1;` and 110.6 s of audio at 1420–1580 Hz (random per transmission),
  generated on the router and kept 0.3 s ahead of real time; `TX0;` once it has played out; the saved
  settings back.
- `wspr send N K HZ,... off` switches the radio off (`PS0;`) when the series is over – done or ended early –
  unless a client is connected or the radio is keyed; `wspr cancel` keeps it on. The phone page ticks
  "Switch the radio off afterwards" while the radio is off, switches it on first ("Radio on + Send") and
  queues the series once the radio reports on.
- A series (`wspr send N K`) goes on only after clean transmissions: a skipped slot, a refusal or a stop
  ends it. With `wspr_share` 0 the beacon sends only on request.
- The band plan check uses the signal itself (dial + 1400..1600 Hz), so 60 m (5364.7 kHz) fits in Germany.
- A bad beacon setting switches the beacon off (logged, shown in the status), not the server.
- Schedule (`wspr_sched_*`, `--wspr-schedule HH:MM,...`): one transmission at each time (local time, even
  minutes; odd ones are ignored with a log line), the default dial frequencies in turn. With
  `--wspr-schedule-power` the radio is switched on (`PS1;`) 90 s before when its audio codec is missing,
  and off (`PS0;`) after the slot – only if the schedule switched it on and no client connected meanwhile.
  The init script passes `/tmp/TZ` as `TZ`, so the schedule and the log use local time. The schedule
  has its own bands (`wspr_sched_freq`, `--wspr-schedule-freqs`); without them it uses `wspr_freq`.
- Station, beacon and schedule settings reach the running server through `/var/run/mango-remote.conf`
  (`--config`, key=value), which the init script writes from UCI; the server re-reads it within a second
  when it changes. Saving them on the phone page therefore keeps a connected client, a running series and
  the schedule's state; only the "Radio and audio" options (transceiver, baud rate, scope clock, audio
  levels, jitter buffer, listen port, audio twice) change the command line and restart the service. The page
  says so before it saves them and does not save them while the radio is transmitting.
- It stops at once (`TX0;`, settings back) when a client logs in, on `unkey` or `wspr cancel`, when the
  SWR guard trips or the radio returns to receive by itself (TX TIME OUT TIMER).
- Timing comes from the router clock. busybox ntpd never marks the kernel clock synced, so
  `openwrt/ntp.hotplug` (installed as `/etc/hotplug.d/ntp/50-mango-remote`) touches `/tmp/mango-remote.ntp` on every
  sync; without a sync in the last 30 min the beacon skips its slots.
- Limits: a beacon transmission is released after 116 s, a client's PTT after `max_tx` (default 90 s),
  so the radio's TX TIME OUT TIMER can stay at 3 min for both.
- Radio: TX TIME OUT TIMER above 2 min (one transmission is 110.6 s), DATA MOD SOURCE = USB, the tuner
  tuned once on every beacon frequency. While the beacon is on, the radio counts as unattended whenever no
  client is connected: it retunes the radio for each transmission.
- Without RF: `c/test/wspr_gen.c` writes a WAV to check with `wsprd` (WSJT-X).
- Not on the router: WSPR decoding (no FPU; wsprd would be far too slow).
- Check the licence rules for unattended automatic transmissions where you operate.

## Which client is connected

The server looks the client's IP up in `/proc/net/arp` and reports its MAC; names are set per MAC (UCI list
`client_name 'MAC=name'`, "Name"/"Rename" next to the client on the phone page) and shown on the page
and in Home Assistant (sensor "Client"). Without a name, or for clients that are not on the same link
(VPN, routed networks – they are not in the ARP table), the IP is shown. At every login the server logs the
login packet without user and password plus the first packets and CAT commands ("client fingerprint"), to
learn how client programs differ.

## Home Assistant (MQTT)

`mango-remote-mqtt` (UCI section `mqtt`, the "Home Assistant (MQTT)" card on the phone page) connects to an MQTT
broker (3.1.1, plain TCP, QoS 0, written from the specification, no library) and announces the radio by
Home Assistant MQTT discovery: switch Power; binary sensors On air, Client connected, Radio link
(problem), Transmitting allowed; sensors Client (name or IP), SWR, WSPR beacon (state, all beacon fields as attributes), WSPR
transmissions, WSPR last, WSPR next scheduled, Last tune (the result of the last ATU tune); buttons Unkey, WSPR send, WSPR stop,
Tune (the radio's tuner, as the page's Tune button: checked like a transmission; available with the radio on and
"Transmitting allowed").

The radio's controls, as on the phone page (30 entities):

| Entities | Available |
|---|---|
| select Mode; select Band (160–6 m, the radio's band stack; none outside the bands); number Output power (5–100 W); sensor Frequency (MHz) | radio on |
| numbers AF gain, RF gain (%), Squelch, NB level, DNR level, Notch frequency, IF shift, Contour frequency, APF offset; switches NB, DNR, DNF, Notch, Narrow, Contour, APF; selects Preamp, Attenuator, AGC, Width (its labels from the mode's table) | radio on, controls read |
| numbers MIC gain, Processor level, Monitor level, Keyer speed; switches Processor, Monitor | also "Transmitting allowed" (`allow_tx`) |

While the bridge is connected it writes `hass` to the control file every 30 s. The server then reads the
controls slowly by itself (one query every 3 s, each value about once a minute; after a change at
once), so Home Assistant has them without the phone page open and a change at the radio's knob shows up
within about a minute. Without the bridge there is no such polling.

On air covers transmitting started at the radio as well (the mic's PTT, a foot switch): while the
page or the bridge looks, the server reads the radio's transmit state once a second (`RI0;` on the
FT-710, `TX;` on the others) and reports it as keyed `radio`. It is only shown: the server's guards
(SWR, longest PTT) do not act on it, and there is no SWR reading for it.

- A separate process on purpose: a broker problem cannot touch the radio server. It reads
  `/tmp/mango-remote.status` and appends to `/tmp/mango-remote.ctl`, so it can do what the phone page can and no
  more – no CAT, no keying of its own; a beacon transmission passes all the server's checks.
- Topics (base `ft710` by default): `<base>/state` (the status JSON, retained; at once when power, keying,
  client or beacon state change, else every 10 s), `<base>/availability` (last will) and `<base>/server`
  (status file fresh); commands `<base>/power/set` ON|OFF, `<base>/unkey`, `<base>/atu/tune`, `<base>/wspr/send`,
  `<base>/wspr/stop`, `<base>/mode/set` NAME, `<base>/band/set` "40 m", `<base>/power_w/set` W, `<base>/width/set` "N Hz" or
  "default" (the bridge finds the index in the current mode's table), `<base>/rx/NAME/set` N and
  `<base>/txc/NAME/set` N (the names of "Receiver card"). The bridge passes only known names, mode names
  and plain numbers to the control file; mode, frequency, power and the controls also make the state go
  out at once. Discovery is published again when Home Assistant announces `homeassistant/status`
  `online`.
- The init script writes the connection settings to `/var/run/mango-remote-mqtt.conf` (mode 600); procd watches the
  file, so saving restarts only the bridge. The connection state goes to `/tmp/mango-remote-mqtt.status`.

## Listening in the browser

The Radio tab of the phone page has a Listen card: the receiver plays in the browser, with or without an
SCU-LAN10 client, while the radio is on. The card shows the frequency and mode and sets them (band,
frequency in kHz, steps of 1 and 5 kHz, mode) through the control file (`tune HZ`, `mode NAME`); both are
refused while anything transmits. With the radio off it says so (the server answers 409).

- The server streams the receive audio on `listen_port` (default 50080, `--listen-port`) as 8 kHz μ-law
  (64 kbit/s): the left channel of the 16 kHz capture, low-passed at 3.5 kHz, every second sample. About
  5 % CPU on the Mango while someone listens, plus `arecord`.
- `GET /rx?sid=<session>`: the session is the phone page's login. The server asks rpcd whether it may read
  the radio's status (`ubus call session access`, access group `luci-app-mango-remote`) and answers 403
  otherwise. Up to three listeners.
- The page plays 100 ms blocks through Web Audio with about 0.4 s of buffer. Plain `http://` only: the port
  has no TLS, and a page loaded over `https://` may not fetch from it.
- The receiver is muted while transmitting, so the stream is quiet then.

## Mode and power on the phone page

The Radio tab has a Power card (5, 10, 25, 50, 75, 100 W), a Band card (160–6 m: `band NAME`, the radio's
band stack, so it comes back on its last frequency and mode there; the band lit from the frequency) and a
Mode card (LSB, USB, CW-U, CW-L, AM, FM, DATA-U, DATA-L, RTTY-L, RTTY-U). The radio's current mode and power are lit, also when they were changed at
the radio or by a client; a power the buttons do not have is named ("Set at the radio: 35 W"). A tap sends
`mode NAME`, `band NAME` or `power W` through the control file; all are refused while anything transmits, and the
buttons are disabled then and with the radio off. With a power cap on the current frequency the buttons
above it are dashed and the page asks before setting one: setting the power is allowed, keying above the
cap is not.

## Receiver card on the phone page

Below Listen (on a desktop the left column), the Radio tab has the radio's receive controls, the current setting lit or on the
slider: AF gain (the radio's speaker, not the audio on the network), RF gain, preamp (IPO, AMP 1, AMP 2),
attenuator (off, 6, 12, 18 dB), AGC (off, fast, mid, slow, auto; the speed auto chose is named), NB, DNR,
DNF, manual notch, narrow, contour and APF (on and off; NB level, DNR level, the notch and contour
frequencies and the APF offset appear while they are on; APF only in CW), width (the radio's table for SSB, or for CW, RTTY and data; none in AM and FM), IF shift (20 Hz steps,
"0" centres it) and squelch.

A tap or a moved slider writes `rx NAME VALUE` to the control file:

| NAME | VALUE | CAT |
|---|---|---|
| `af`, `rf` | 0–255 | `AG0`, `RG0` |
| `sql` | 0–100 | `SQ0` |
| `amp` | 0 IPO, 1 AMP 1, 2 AMP 2 | `PA0` |
| `att` | 0 off, 1 6 dB, 2 12 dB, 3 18 dB | `RA0` |
| `agc` | 0 off, 1 fast, 2 mid, 3 slow, 4 auto (read back 4–6: auto-fast, -mid, -slow) | `GT0` |
| `nb`, `dnr`, `dnf`, `notch`, `nar` | 0 off, 1 on | `NB0`, `NR0`, `BC0`, `BP00`, `NA0` |
| `nbl` | 0–10 | `NL0` |
| `dnrl` | 1–15 | `RL0` |
| `notchf` | 1–320 (× 10 Hz; switches the notch on) | `BP01` |
| `width` | 0 (default) –23 in SSB, –18 otherwise; not in AM and FM | `SH00` |
| `shift` | −1200 to 1200 Hz in 20 Hz steps | `IS00` |
| `cont`, `apf` | 0 off, 1 on | `CO00`, `CO02` |
| `contf` | 10–3200 Hz | `CO01` |
| `apff` | 0–50 (−250 to +250 Hz, 25 = centre) | `CO03` |

Formats from Yaesu's CAT manual (FTDX10 and FT-710 share them; flrig's and Hamlib's FT-710 drivers use
the same). None of them keys the radio. They are refused while anything transmits and with the radio
off, and out-of-range values are refused and logged. The server reads the controls from the radio only
while someone has the page open: the page writes `panel` at most every 10 s while the Radio tab is
visible, and for 25 s after that the server asks one control every 0.5 s whose value is older than 10 s
(all of them within about 8 s; a change at the radio shows up within about 10 s). The answers are consumed
like the server's other own queries: a connected client never sees them. Without the page there is no
extra CAT traffic. Status: `rx` with each value, `null` until read. The page sends its commands one after
another, 0.4 s apart: the control file is replaced on every write.

### Transmit card

Below the Mode card (on a phone below the Receiver card): MIC gain, speech processor (on and off, its level while on), monitor (on and off,
its level while on) and, in CW, the keyer speed. A change writes `txc NAME VALUE`:

| NAME | VALUE | CAT |
|---|---|---|
| `mic` | 0–100 | `MG` |
| `proc` | 0 off, 1 on | `PR0` (0/1 as Hamlib uses it; Yaesu's manual says 1/2, which Hamlib reports wrong) |
| `procl` | 0–100 | `PL` |
| `mon` | 0 off, 1 on | `ML0` |
| `monl` | 0–100 | `ML1` |
| `ks` | 4–60 WPM | `KS` |

The card works only with "Transmitting allowed" (`allow_tx`): without it the controls are disabled with a
note, the server refuses `txc` and does not read them. None of them keys the radio. VOX and break-in are
deliberately not there: VOX keys the radio on audio alone, past every check here (tuner, band plan, power
caps), and break-in changes how CW keys.

## Logging programs (rigctld port)

`rigctld_port` (default 4532, `--rigctld-port`, 0 = off; Settings tab, restarts the service) speaks Hamlib's
rigctld network protocol, so a logging program sees the radio without an SCU-LAN10 session of its own. The
one session stays free for POTACAT, WSJT-X through mango-bridge, or Yaesu's programs, and the logging
program keeps working whoever uses it, or when nobody does. In WaveLogGate: radio type Hamlib, host = the
router, port 4532. In other programs: Hamlib model 2 (NET rigctl), `<router>:4532`.

- Reads (`f`, `m`, `s`, `i`, `x`, `t`, `l RFPOWER`, `\get_vfo_info`, `\dump_state` for Hamlib 4.7) are
  answered from what the radio last reported, without CAT of their own: a program polling every second
  costs the radio nothing. The server keeps it fresh by reading `FA;`, `MD0;` and `PC;` when the radio has
  not reported them for 2 s while a program uses the port (or someone listens), 5 s otherwise; replies a
  connected client asks for count, so a client that polls them itself adds no traffic. Nothing is read while
  anything transmits or the radio is off, and the port then answers `RPRT -5` (timeout) to reads.
- Sets: frequency (`F`, `I`), mode (`M`, Hamlib's names and the radio's, digital modes such as FT8 as
  DATA-U, `SSB` as LSB below 10 MHz) and split (`S`). Refused with `RPRT -9` while anything transmits, and
  logged.
- It never transmits: `T` (PTT), `L` (levels) and `U` (functions) get `RPRT -11`, raw CAT (`w`) `RPRT -4`,
  and nothing on this port reaches the keying code.
- No login, like rigctld: keep the port inside the LAN. The phone page shows which address used it last
  ("Logging program").

Checked against the simulated radio (`c/test/fake_radio.py`) and with Hamlib 4.7's `rigctl -m 2`: reads,
sets, `T 1` refused, sets refused during a tune, `RPRT -5` with the radio off, 50 reads without a CAT
command, and a client session that never receives the server's own reads. Not yet checked with WaveLogGate
on the Mango.

## Switching off when unused

`idle_off` (minutes, default 30, 0 = never; the phone page's Settings tab) switches the radio off (`PS0;`) when
nobody has used it for that long, but only if it was switched on from here: the phone page, Home
Assistant, the schedule or a client's `PS1;`. A radio switched on at its front panel stays on.
Use means a connected client, someone listening, a transmission, a beacon series or scheduled slot, or a
frequency change (also at the front panel: the server reads `FA;` every 5 s, see "Logging programs"). A logging
program that only reads over the rigctld port does not count; one that changes frequency or mode does. The phone page shows the
time left. The setting takes effect without a restart.

## Notes on the hardware

- The MT7628's EHCI garbles audio output to a USB 1.1 device behind the radio's USB 2.0 hub → unbind EHCI,
  the radio then runs over OHCI (the init script does this).
- Over WiFi, TX audio packets can arrive up to ~100 ms apart → 250 ms jitter buffer (`--tx-prebuffer-ms`).
- At high power the USB link can drop through RF on the cable: wind the USB cable through a ferrite ring.
- PTT over CAT. RTS keying (radio menu RPTT SELECT = RTS) keys the radio whenever the router is off or
  booting – do not use it. After every reconnect the server sends `TX0;`.
- Band scope: the FT-710 puts its spectrum on an FTDI FT4222 (USB to SPI), driven here directly through
  usbdevfs without libft4222 (protocol after flashprog, parameters after POTACAT's helpers/yaesu-scope).
  4096-byte frames ending in `FF 01 EE 01`, radio menu SCU-LAN10 = ON.
- Load on the router with audio and scope: ~8 % CPU, ~250 KB RAM.

# Test client

`testclient.py` is a client for the SCU-LAN10 protocol (a real unit or `mango-remote`): login, CAT, RX and TX
audio. Protocol description: its file header.

Prerequisites: on the FT-710 `SSB MOD SOURCE` = AUTO or USB, other clients closed (the unit takes one
client).

```sh
export SCU_HOST=192.0.2.20 SCU_USER=...   # password is prompted for (or SCU_PASS)
```

`-v` shows every packet:

| Command | Does the radio transmit? | Does |
|---|---|---|
| `python3 testclient.py selftest` | no, no network | framing against captured packets |
| `python3 testclient.py -v login` | no | login, session id |
| `python3 testclient.py cat FA; MD0; PC;` | no | open the CAT channel, read |
| `python3 testclient.py rx --seconds 5` | no | RX audio → `rx.wav` |
| `python3 testclient.py tx-tone --dummy-load --seconds 2` | **yes** | 1 kHz tone, −12 dBFS |
| `python3 testclient.py tx-wav speech.wav --dummy-load` | **yes** | a WAV of your own (16 bit, max. 15 s, peak −6 dBFS) |

Transmit only into a dummy load or at minimum power (`PC005;` first), mode USB or LSB, and with the tuner
on (`AC001;`; `transmit()` aborts before `TX1;` otherwise). `TX0;` is sent three times at the end and on
Ctrl+C.

## Protocol notes

- Before login the unit answers nothing, only UDP 50000 is open; health checks are sent blind first.
- Wrong user or password: **no** reply (no rejection).
- Login fields are 33 bytes each (not 32), otherwise the unit stays silent.
- The CAT baud rate on open must match the radio's CAT-1 RATE (Yaesu's setup: 115200 on the FT-710, 38400 on the
  FTDX10/FTDX101); otherwise no replies. mango-remote uses its own `baud`/`radio` setting and finds a different rate.
- Every CAT reply comes twice with the same packet number; turn auto information off with `AI0;` first.
- Power on over the LAN: `PS1;` twice, then wait about 3 s.
- CW: the FT-710 silently discards `KY0 <text>;`. What works: `KM1<text>;` (keyer memory 1), then
  `KY01;`, with `BI1;`, without `TX1;`. DTR/RTS keying does not exist in the SCU-LAN10 protocol.
- After power-on the tuner can be off (`AC000;`): check it before every transmission.
- A login while another client is connected takes over; the unit closes the old client's ports (ICMP port
  unreachable), mango-remote just stops answering it. Login works with the radio off; CAT stays silent until `PS1;`.
- A silent client loses its session after about 60 s (mango-remote: 60 s, 10 s while something transmits). Yaesu's
  program logs out on exit (msg 00 on the ctrl port: 01, u32 session, u32 0); POTACAT does not.
- Each port open comes twice and is answered once (4 bytes); the ctrl health check is answered with 1 byte.
- Receive audio: one 10 ms frame per packet, 100 packets/s, resend 0 and playback latency 2000 in the frame
  header (capture 2026-12-22, a test client asking for resend 1). An earlier capture with SCU-LAN10 Remote showed
  every frame twice with the same number (resend 1), so it may depend on the client. mango-remote sends twice
  only with `audio_twice`; FT-Control does not drop the copies and cuts the audio, so leave it off.
- The scope runs at 30 frames/s on the unit, about 15 on the Mango (USB 1.1).
- SCU-LAN10 Remote: after login the text `putfile catcmd_table` on the ctrl port, answered "Ready", then a table of
  the binary CAT replies (total length, prefix length, prefix), answered "Receive". Memory channel list: `E8;` reads
  10674 bytes (one packet, sent twice), `E9` writes them back (10674 bytes, one packet; then `E8` to compare).
- The unit's setup console: telnet TCP 2023, factory IP 192.168.49.1; commands `adduser NAME PASS`
  (password ≥ 10 characters), `setaddr IP MASK GW`, `getrmtport`, `reboot`.

# This fork: taking over changes from the original

This copy lives on GitHub (`origin`, git@github.com:szymek07/mango-remote.git); the original is
`https://git.syslinx.org/phil/mango-remote.git`, kept as the remote `upstream` with pushing switched off.
Set up once in a fresh clone of the fork:

```sh
git remote add upstream https://git.syslinx.org/phil/mango-remote.git
git remote set-url --push upstream no_push   # nothing goes to the original by mistake
git remote -v                                # origin = GitHub, upstream = syslinx (push: no_push)
```

Taking over the original's new commits, now and then:

```sh
git status                    # commit or stash your own work first
git fetch upstream
git log --oneline main..upstream/main   # what is new there
git merge upstream/main       # a merge commit when both sides have new commits
git push                      # to the fork on GitHub
```

When both changed the same lines, `git merge` stops with a conflict: `git status` lists the files, fix the
parts between `<<<<<<<` and `>>>>>>>`, then `git add <file>` and `git commit`. `git merge --abort` goes back
to the state before the merge. Merge rather than rebase: the fork's history is already published (see
AGENTS.md), and a merge keeps every commit of both sides as it is.

Afterwards rebuild and deploy (see "Build, deploy, test"), or make a release: a merge changes the source
only, the router runs what was last installed.

## Releases

A tag `v*` makes GitHub Actions build the router programs with Zig 0.17.1 (static, mipsel), run the band
plan test and publish a release with `mango-remote-openwrt-mipsel.tar.gz` (the files at their paths on the
router, the version in `/usr/share/mango-remote/VERSION` and next to the phone page, whose footer
shows it), `install.sh` and `SHA256SUMS`:

```sh
git tag v0.1.1 && git push origin v0.1.1
```

The router installs the newest release with `openwrt/remote-install.sh ROUTER` from a computer, or
itself with `wget -O /tmp/install.sh https://github.com/szymek07/mango-remote/releases/latest/download/install.sh && sh /tmp/install.sh`
(see INSTALL.md). The repository has to be public for that: the router downloads without a login.

# License

GPL-3.0-or-later, see `LICENSE`. No warranty and no liability, as set out in sections 15 and 16 of the
licence and in the note at the top of this file.
