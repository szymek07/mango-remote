# Installing mango-remote

This turns a small OpenWrt router into a stand-in for Yaesu's SCU-LAN10: the FT-710 plugs into the
router's USB port, and SCU-LAN10 clients (POTACAT and others) reach the radio over the network.

**Where each step runs:** OpenWrt has no compiler. Only the package install (step 1.3) runs on the
router's command line. You build mango-remote on a Linux or macOS computer (on Windows: in WSL, see
below), and `deploy.sh` copies it to the router over SSH (steps 3 to 5).

Use at your own risk: the software keys a transmitter and comes without warranty or liability (see the
[README](README.md) and `LICENSE`). Test with a dummy load or at low power first.

## What you need

- **A router with OpenWrt and a USB port.** Tested on a GL.iNet GL-MT300N-V2 "Mango" (MT7628, 128 MB RAM,
  16 MB flash) with OpenWrt 25.12. Other MT7628 routers should work as they are. For other CPUs (a
  Raspberry Pi, for example) see "Other routers" in step 3; these are untested.
- **An FT-710** with its USB cable (type B to type A) to the router.
- **A ferrite ring on the USB cable** if you transmit with high power. Without one, the USB link can drop
  through RF.
- **A Linux or macOS computer for the build** with `git`, `make`, `ssh` and `tar`, and
  [Zig](https://ziglang.org/download/) 0.17 or newer as the C cross compiler (download and unpack it,
  or `brew install zig` on macOS). Zig is not needed on the router. On Windows, use WSL (next section).

### Windows: build in WSL

The build and `deploy.sh` need a Linux shell. On Windows 10 or 11, WSL provides one (untested so far;
please report what you find):

1. In PowerShell as administrator: `wsl --install`, then restart Windows and open Ubuntu from the Start
   menu.
2. In Ubuntu: `sudo apt update && sudo apt install git make`. Take Zig from
   [ziglang.org](https://ziglang.org/download/) (the `x86_64-linux` archive, unpacked, its folder on
   `PATH` or passed as `make -C c ZIG=...`): Ubuntu's own package is older than 0.17.
3. Create the SSH key inside WSL (`ssh-keygen -t ed25519`) and add `~/.ssh/id_ed25519.pub` to the router
   (step 1.5). A key from Windows itself is not used in WSL.
4. Keep the clone in the WSL home folder (`cd ~`), not under `/mnt/c`: there `git` and `make` are slow
   and file modes get lost.

From there on, every step runs in the Ubuntu window as on Linux. WSL reaches the router in your LAN
without further setup.

## 1. Set up the router

1. Flash OpenWrt (see the [OpenWrt table of hardware](https://openwrt.org/toh/start) for your router).
   Set a root password and connect the router to your LAN, by cable or as a WiFi client.
2. Give it a fixed address (a static lease on your main router, or a static IP), so that clients always
   find it.
3. Install the packages:

   ```sh
   # OpenWrt 25.12 and newer (apk)
   apk update && apk add kmod-usb-audio kmod-usb-serial-cp210x alsa-utils luci rpcd-mod-file
   # OpenWrt 24.10 and older (opkg)
   opkg update && opkg install kmod-usb-audio kmod-usb-serial-cp210x alsa-utils luci rpcd-mod-file
   ```

   `luci` and `rpcd-mod-file` serve the radio page (with every setting) and its login. The server itself needs only
   the first three packages.
4. Make sure the clock is right: System → System → Time synchronization (NTP client on, your time zone).
   The WSPR beacon skips its slots without a recent NTP sync.
5. Set up an SSH key for root (System → Administration → SSH-Keys), so that the deploy script can
   log in without a password prompt for every step.

## 2. Set up the radio

On the FT-710 (menu names as on the radio):

| Setting | Value | Why |
|---|---|---|
| CAT-1 RATE | 115200 bps (FTDX10/FTDX101: 38400) | as in Yaesu's SCU-LAN10 setup; the server uses that rate unless `baud` in `/etc/config/mango-remote` says otherwise (`radio` picks the default). With the radio on and no answer it tries the other rates and logs the one that answers. Yaesu's program moves 10.7 kB blocks for the memory channels: 0.9 s at 115200, 2.8 s at 38400 |
| SCU-LAN10 | ON | the band scope goes out over USB |
| SSB MOD SOURCE | AUTO or USB | transmit audio from the network |
| DATA MOD SOURCE | USB | needed for the WSPR beacon |
| RPTT SELECT | **not** RTS | RTS keys the radio while the router boots or is off |
| TX TIME OUT TIMER | 3 min | a backstop; above 2 min if you use the WSPR beacon |

Connect the radio's USB port to the router. After a few seconds the router should show it:

```sh
ssh root@ROUTER 'ls /dev/ttyUSB*; cat /proc/asound/cards'
# /dev/ttyUSB0 /dev/ttyUSB1, and a C-Media "USB Audio Device"
```

## 3. Build (on your computer)

```sh
git clone https://git.syslinx.org/phil/mango-remote.git && cd mango-remote
make -C c                      # or: make -C c ZIG=/path/to/zig
```

This builds `c/mango-remote-mipsel` and `c/mango-remote-mqtt-mipsel` (static, for the router) and the same two
programs for your machine (for the tests in `c/test/`).

**Other routers.** The router build targets the Mango's MIPS chip. For another CPU, override `MIPS` with
a Zig target and build only the two router programs; they keep their names, so `deploy.sh` works as it
is. For example, a Raspberry Pi 4 or 5 (64-bit ARM):

```sh
make -C c MIPS="-target aarch64-linux-musl -static -s" mango-remote-mipsel mango-remote-mqtt-mipsel
```

Run `uname -m` on the router if you are unsure: `aarch64` is 64-bit ARM, `armv7l` is
`-target arm-linux-musleabihf`, `x86_64` is `-target x86_64-linux-musl`.

## 4. Credentials for the clients (from your computer)

Clients log in with a user name and password, as on the real SCU-LAN10. Choose a password of 10 or
more characters (the real unit's rule) and store it on the router:

```sh
ssh root@ROUTER 'mkdir -p /etc/mango-remote && umask 077 && cat > /etc/mango-remote/credentials'
# type the user name, Enter, the password, Enter, then Ctrl+D
```

Line 1 is the user, line 2 the password. The file stays on the router (mode 600) and survives upgrades.

## 5. Install (from your computer)

```sh
./openwrt/deploy.sh ROUTER     # ROUTER: the router's IP address or host name
```

The script copies the server, the MQTT bridge, the init script, a default `/etc/config/mango-remote` (only
if there is none yet), the LuCI page and the phone page. It enables the service, restarts it, and adds
all files to `/etc/sysupgrade.conf`, so that they survive a firmware upgrade. It refuses to run while a
client is connected (`FORCE=1` overrides; check first that the radio is not keyed).

Check the log:

```sh
ssh root@ROUTER 'logread -e mango-remote | tail'
# ... radio serial ports open ... sending TX0; to be safe
```

## 6. First start

1. Open the radio page at `http://ROUTER/mango-remote/` (LuCI → Services → Radio remote links to it) and log in
   with the router's root password. The page should show "Radio link: CAT and audio ok" (or "Radio off").
2. Connect a client: in POTACAT, choose the Yaesu SCU-LAN10 connection with the router's address, port
   50000, and the credentials from step 4. Only one client at a time, as on the real unit.
3. **Transmitting is off by default.** Receive works at once. To allow transmitting, tick "Transmitting
   allowed" on the page (UCI `allow_tx`). Then every key-down still passes these checks:
   - the tuner is on (`AC001;`);
   - the band plan (`band_plan`: `de-a` = Germany class A; `us-e`, `us-a`, `us-g`, `us-t` = USA by licence
     class, see the README; `none` switches the check off). Set yours first;
   - the SWR guard (`swr_max`);
   - the longest PTT (`max_tx`).
   Test first into a dummy load or at low power.

## Optional

- **WSPR beacon and schedule:** Settings and Schedule tabs on the phone page. You need your callsign
  and locator, the tuner tuned once on each beacon frequency, and DATA MOD SOURCE = USB. See the README.
- **Home Assistant:** fill in the MQTT card on the Settings tab (broker, user, password). The radio
  appears through MQTT discovery as a device with a power switch and sensors.
- **Device names:** "Name" next to the connected client on the phone page names it by its MAC address.
- **Listening:** the Listen card on the phone page's Radio tab (port 50080, `listen_port`). Open the
  page over `http://`, not `https://`.
- **Switch off when unused:** Settings tab, "Switch the radio off after (min) unused" (`idle_off`,
  default 30, 0 = never). Only for a radio switched on remotely.
- **Access from outside your LAN:** use a VPN (WireGuard, Tailscale and the like). Never forward the
  ports 50000–50003, 50080 or the router's web interface to the internet.

## Update

```sh
git pull && make -C c && ./openwrt/deploy.sh ROUTER
```

Your settings in `/etc/config/mango-remote` and the credentials stay as they are.

## Uninstall

```sh
ssh root@ROUTER '/etc/init.d/mango-remote disable; /etc/init.d/mango-remote stop
  rm -rf /usr/share/mango-remote /etc/init.d/mango-remote /etc/hotplug.d/ntp/50-mango-remote /www/mango-remote \
    /www/luci-static/resources/view/mango-remote.js /usr/share/luci/menu.d/luci-app-mango-remote.json \
    /usr/share/rpcd/acl.d/luci-app-mango-remote.json /etc/config/mango-remote /etc/mango-remote
  sed -i "/mango-remote/d" /etc/sysupgrade.conf'
```

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Client gets no answer at login | wrong user or password (the protocol does not reject, it stays silent). A login while another client is connected takes over its session |
| "Audio missing" while the radio is on | the C-Media codec is not there: check the cable, then `cat /proc/asound/cards` |
| Crackling transmit audio | the init script unbinds EHCI so the radio runs over OHCI; check `logread` for errors at that step |
| Transmit refused | the reason is in the status ("last refusal") and in `logread -e mango-remote`: tuner off, out of band, SWR |
| USB link drops while transmitting | RF on the USB cable: ferrite rings, shorter cable |
| No band scope | radio menu SCU-LAN10 = ON |
| Listen: "Not allowed" or no card | log in on the page again; open it over `http://`; `listen_port` not 0 |
| Beacon skips slots | no NTP sync in the last 30 minutes, a client is connected, or the radio is keyed |
