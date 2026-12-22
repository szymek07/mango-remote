# Installing mango-remote

This turns a small OpenWrt router into a stand-in for Yaesu's SCU-LAN10: the FT-710 plugs into the
router's USB port, and SCU-LAN10 clients (POTACAT and others) reach the radio over the network.

**Two ways to install:**

- **From a release** (step 3): the program built by GitHub Actions, brought to the router by one command
  there or by one command on your computer over SSH; the installer adds what it needs and starts it. No
  compiler, no build. For the Mango and other MT7628 routers (MIPS, little endian).
- **From source** (steps 4 to 6): you build mango-remote on a Linux or macOS computer (on Windows: in WSL),
  and `deploy.sh` copies it to the router over SSH. For changes of your own, and for routers with other
  CPUs. OpenWrt has no compiler, so the build cannot run on the router.

Use at your own risk: the software keys a transmitter and comes without warranty or liability (see the
[README](README.md) and `LICENSE`). Test with a dummy load or at low power first.

## What you need

- **A router with OpenWrt and a USB port.** Tested on a GL.iNet GL-MT300N-V2 "Mango" (MT7628, 128 MB RAM,
  16 MB flash) with OpenWrt 25.12. Other MT7628 routers should work as they are. For other CPUs (a
  Raspberry Pi, for example) see "Other routers" in step 4; these are untested.
- **An FT-710** with its USB cable (type B to type A) to the router.
- **A ferrite ring on the USB cable** if you transmit with high power. Without one, the USB link can drop
  through RF.
- **For the release install:** an SSH client to reach the router (`ssh root@ROUTER`; Windows 10 and 11
  have one in PowerShell), and internet on the router or on your computer.
- **Only to build from source:** a Linux or macOS computer with `git`, `make`, `ssh` and `tar`, and
  [Zig](https://ziglang.org/download/) 0.17 or newer as the C cross compiler (download and unpack it,
  or `brew install zig` on macOS). Zig is not needed on the router. On Windows, use WSL (next section).

### Windows: build in WSL (only to build from source)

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
3. Install the packages (the release install in step 3 does this itself; needed for the source install):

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
5. Only for the source install: set up an SSH key for root (System → Administration → SSH-Keys), so
   that the deploy script can log in without a password prompt for every step.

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

## 3. Install from a release

A release holds the router programs already built (`mango-remote-openwrt-mipsel.tar.gz`), the installer
`install.sh` and `SHA256SUMS`. Three ways to bring it to the router, all ending in the same installer:

| Way | When |
|---|---|
| **A. On the router** | the router reaches github.com over HTTPS |
| **B. From your computer** with `remote-install.sh` | the router cannot reach GitHub (the download hangs at `Connecting to ...` or fails); Linux, macOS or WSL |
| **C. By hand** | Windows without WSL, or to see every step |

### A. On the router

```sh
ssh root@ROUTER
wget -O /tmp/install.sh https://github.com/szymek07/mango-remote/releases/latest/download/install.sh && sh /tmp/install.sh
```

Do not shorten it to `wget -qO- ... | sh`: if the download fails, that ends without a word and installs
nothing. If `wget` stays at `Connecting to ...` for more than half a minute, stop it with Ctrl+C and use B.

### B. From your computer (`remote-install.sh`)

Needs `curl` (or `wget`), `ssh` and `tar` on the computer; no Zig, no build. In a clone of this repository
or with only the script downloaded:

```sh
curl -fLO https://raw.githubusercontent.com/szymek07/mango-remote/main/openwrt/remote-install.sh
sh remote-install.sh ROUTER            # e.g. sh remote-install.sh 192.168.73.40
sh remote-install.sh ROUTER v0.1.2     # a given release instead of the newest
```

It downloads the release on the computer, checks it against `SHA256SUMS`, copies it to the router over
SSH (into `/tmp/mango-remote-release`, removed afterwards) and runs the installer there. Without an SSH
key it asks for the root password twice. It passes `FORCE=1` and `MR_NO_PACKAGES=1` on (see below).

### C. By hand

1. On the release page (github.com/szymek07/mango-remote → Releases → the newest) download
   `mango-remote-openwrt-mipsel.tar.gz`, `install.sh` and `SHA256SUMS` into one folder.
2. Copy the three files to the router's `/tmp`. From a terminal in that folder (Windows: PowerShell):

   ```sh
   scp -O mango-remote-openwrt-mipsel.tar.gz install.sh SHA256SUMS root@ROUTER:/tmp/
   ```

   `-O` uses the old copy protocol: OpenWrt has no SFTP server, which newer `scp` uses otherwise. An
   older `scp` that does not know `-O` works without it. WinSCP works too (file protocol SCP).
3. Run the installer with the package as argument:

   ```sh
   ssh -t root@ROUTER 'sh /tmp/install.sh /tmp/mango-remote-openwrt-mipsel.tar.gz'
   ```

   It checks the package against `SHA256SUMS` next to it.

### What the installer does

1. checks that the router is OpenWrt on a MIPS little endian CPU (MT7628, such as the Mango) and that no
   client is connected (a client's operator may be transmitting; `FORCE=1` overrides, check first that the
   radio is not keyed);
2. way A only: downloads `mango-remote-openwrt-mipsel.tar.gz` of the newest release (it gives up after
   20 s without data); then checks it against `SHA256SUMS`;
3. installs those of the OpenWrt packages `kmod-usb-audio kmod-usb-serial-cp210x alsa-utils luci
   rpcd-mod-file` that are missing (`apk` on OpenWrt 25.12 and newer, `opkg` before). When all are there,
   as on every update, it uses no network at all;
4. installs the server, the MQTT bridge, the init script, the phone page and the LuCI entry, and a default
   `/etc/config/mango-remote` only if there is none (transmitting off);
5. on a first install asks for the **credentials for the clients** (user name, then a password of 10 to 32
   characters, twice, not shown) and stores them in `/etc/mango-remote/credentials` (mode 600);
6. adds every file to `/etc/sysupgrade.conf`, so that they survive a firmware upgrade, enables the
   service, restarts it and names the address of the radio page.

Options, set in front of `sh` (for example `FORCE=1 sh /tmp/install.sh`, or
`FORCE=1 sh remote-install.sh ROUTER`):

| Option | Effect |
|---|---|
| `MR_VERSION=v0.1.2` | way A: a given release instead of the newest |
| `FORCE=1` | install also with a client connected |
| `MR_NO_PACKAGES=1` | do not install missing packages (it names them) |
| `MR_USER=... MR_PASSWORD=...` | credentials without the question (they end up in the shell history) |

**Packages by hand**, if the installer hangs at "OpenWrt packages to install" (the router cannot reach
downloads.openwrt.org either): download the `.apk` files (OpenWrt 24.10 and older: `.ipk`) for your
OpenWrt version and CPU (`mipsel_24kc`) from downloads.openwrt.org on your computer, copy them to `/tmp`
and run `apk add --allow-untrusted /tmp/*.apk` (`opkg install /tmp/*.ipk`); then the installer again with
`MR_NO_PACKAGES=1`. On a router that had mango-remote before, the packages are already there.

Without a terminal (`ssh root@ROUTER 'sh /tmp/install.sh ...'` without `-t`), the installer cannot ask
for the credentials on a first install: it installs everything, does not start the service and says how
to create the file. `wget` needs HTTPS support, which OpenWrt 25.12 has by default; on older images:
`opkg install ca-bundle libustream-mbedtls`.

Check afterwards, on the router:

```sh
cat /usr/share/mango-remote/VERSION                  # the installed release
logread -e mango-remote | tail                       # ... radio serial ports open ...; rigctld port 4532
```

Then continue with step 7 (and refresh the radio page with Ctrl+Shift+R). To update later, take the same
way again: settings and credentials stay.

## 4. Build (on your computer, only for the source install)

```sh
git clone https://github.com/szymek07/mango-remote.git && cd mango-remote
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

## 5. Credentials for the clients (from your computer, source install)

Clients log in with a user name and password, as on the real SCU-LAN10. Choose a password of 10 or
more characters (the real unit's rule) and store it on the router:

```sh
ssh root@ROUTER 'mkdir -p /etc/mango-remote && umask 077 && cat > /etc/mango-remote/credentials'
# type the user name, Enter, the password, Enter, then Ctrl+D
```

Line 1 is the user, line 2 the password. The file stays on the router (mode 600) and survives upgrades.

## 6. Install (from your computer, source install)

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

## 7. First start

1. Open the radio page at `http://ROUTER/mango-remote/` (LuCI → Services → Radio remote links to it) and log in
   with the router's root password. The page should show "Radio link: CAT and audio ok" (or "Radio off").
2. Connect a client: in POTACAT, choose the Yaesu SCU-LAN10 connection with the router's address, port
   50000, and the credentials from step 3 or 5. Only one client at a time, as on the real unit.
3. **Transmitting is off by default.** Receive works at once. To allow transmitting, tick "Transmitting
   allowed" on the page (UCI `allow_tx`). Then every key-down still passes these checks:
   - the tuner is on (`AC001;`);
   - the band plan (`band_plan`: `de-a` = Germany class A; `us-e`, `us-a`, `us-g`, `us-t` = USA by licence
     class, see the README; `none` switches the check off). Set yours first;
   - the SWR guard (`swr_max`);
   - the longest PTT (`max_tx`).
   Test first into a dummy load or at low power.

## Optional

- **WSPR beacon and schedule:** Settings tab (WSPR beacon) and WSPR tab (Schedule) on the phone page. You need your callsign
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

From a release: way A, B or C of step 3 again, for example from your computer:

```sh
sh remote-install.sh ROUTER
```

From source, on your computer:

```sh
git pull && make -C c && ./openwrt/deploy.sh ROUTER
```

Your settings in `/etc/config/mango-remote` and the credentials stay as they are. `cat
/usr/share/mango-remote/VERSION` on the router names the installed release (none after `deploy.sh`).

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
| Installer: "download failed", or `wget` hangs at `Connecting to ...` | the router does not reach GitHub over HTTPS: install from your computer (step 3, way B or C) |
| Installer hangs at "OpenWrt packages to install" | the router does not reach downloads.openwrt.org: Ctrl+C, packages by hand (step 3) |
| New cards (Mode, Power) missing on the radio page | the old version still runs (`cat /usr/share/mango-remote/VERSION` fails or names an older one), or the browser shows the old page: Ctrl+Shift+R |
| Installer: "built for MIPS little endian routers" | another CPU: install from source (step 4, "Other routers") |
| Installer: "NOT started: no credentials yet" | it ran without a terminal: create the credentials file as it says, then `/etc/init.d/mango-remote restart` |
| Client gets no answer at login | wrong user or password (the protocol does not reject, it stays silent). A login while another client is connected takes over its session |
| "Audio missing" while the radio is on | the C-Media codec is not there: check the cable, then `cat /proc/asound/cards` |
| Crackling transmit audio | the init script unbinds EHCI so the radio runs over OHCI; check `logread` for errors at that step |
| Transmit refused | the reason is in the status ("last refusal") and in `logread -e mango-remote`: tuner off, out of band, SWR |
| USB link drops while transmitting | RF on the USB cable: ferrite rings, shorter cable |
| No band scope | radio menu SCU-LAN10 = ON |
| Listen: "Not allowed" or no card | log in on the page again; open it over `http://`; `listen_port` not 0 |
| Beacon skips slots | no NTP sync in the last 30 minutes, a client is connected, or the radio is keyed |
