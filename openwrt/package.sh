#!/bin/sh
# Packs a build (make -C c) into dist/: the release that openwrt/install.sh installs on the router.
#   openwrt/package.sh VERSION      e.g. v0.1.0
# dist/mango-remote-openwrt-mipsel.tar.gz holds the files at their paths on the router (the default
# settings under /usr/share/mango-remote: install.sh copies them to /etc/config only on a first install),
# next to it install.sh and SHA256SUMS.
set -eu
cd "$(dirname "$0")/.."
V=${1:?usage: $0 VERSION}
P=mango-remote-openwrt-mipsel
for f in c/mango-remote-mipsel c/mango-remote-mqtt-mipsel; do
	[ -s "$f" ] || { echo "$f missing: build first (make -C c)" >&2; exit 1; }
done
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
R=$T/root
install -D -m 755 c/mango-remote-mipsel "$R/usr/share/mango-remote/mango-remote"
install -D -m 755 c/mango-remote-mqtt-mipsel "$R/usr/share/mango-remote/mango-remote-mqtt"
printf '%s\n' "$V" > "$R/usr/share/mango-remote/VERSION"
install -D -m 644 openwrt/mango-remote.config "$R/usr/share/mango-remote/mango-remote.config.default"
install -D -m 755 openwrt/mango-remote.init "$R/etc/init.d/mango-remote"
install -D -m 644 openwrt/ntp.hotplug "$R/etc/hotplug.d/ntp/50-mango-remote"
install -D -m 644 openwrt/luci/view/mango-remote.js "$R/www/luci-static/resources/view/mango-remote.js"
install -D -m 644 openwrt/luci/menu.d/luci-app-mango-remote.json "$R/usr/share/luci/menu.d/luci-app-mango-remote.json"
install -D -m 644 openwrt/luci/acl.d/luci-app-mango-remote.json "$R/usr/share/rpcd/acl.d/luci-app-mango-remote.json"
mkdir -p "$R/www/mango-remote"
cp openwrt/www/mango-remote/* "$R/www/mango-remote/"
printf '%s\n' "$V" > "$R/www/mango-remote/VERSION"
chmod 644 "$R"/www/mango-remote/*
mkdir -p dist
rm -f "dist/$P.tar.gz" dist/install.sh dist/SHA256SUMS
tar -C "$R" --owner=0 --group=0 --numeric-owner -czf "dist/$P.tar.gz" .
install -m 755 openwrt/install.sh dist/install.sh
(cd dist && sha256sum "$P.tar.gz" install.sh > SHA256SUMS)
ls -l dist
