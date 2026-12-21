#!/bin/sh
# Installs or updates mango-remote on the router from a computer (Linux, macOS, WSL): downloads a
# GitHub release here, checks it, copies it to the router over SSH and runs install.sh there. For a
# router that cannot reach GitHub itself; nothing is built here, no Zig needed.
#
#   ./openwrt/remote-install.sh ROUTER            # the newest release
#   ./openwrt/remote-install.sh ROUTER v0.1.2     # a given one
#
# ROUTER is the router's address or host name; it logs in as root (add an SSH key to avoid typing
# the password twice). FORCE=1 and MR_NO_PACKAGES=1 are passed on to install.sh.
set -eu
REPO=${MR_REPO:-szymek07/mango-remote}
SSH=${SSH:-ssh}
ROUTER=${1:?usage: $0 ROUTER [VERSION]}
VERSION=${2:-}
FILES="mango-remote-openwrt-mipsel.tar.gz install.sh SHA256SUMS"

if [ -n "$VERSION" ]; then base="https://github.com/$REPO/releases/download/$VERSION"
else base="https://github.com/$REPO/releases/latest/download"; fi

T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
echo "downloading from $base"
for f in $FILES; do
	if command -v curl >/dev/null 2>&1; then curl -fsSL --max-time 120 -o "$T/$f" "$base/$f"
	else wget -q -T 30 -O "$T/$f" "$base/$f"; fi || { echo "download of $f failed" >&2; exit 1; }
done
if command -v sha256sum >/dev/null 2>&1; then (cd "$T" && sha256sum -c SHA256SUMS >/dev/null)
else (cd "$T" && shasum -a 256 -c SHA256SUMS >/dev/null); fi || { echo "checksums do not match: try again" >&2; exit 1; }
echo "checked; copying to root@$ROUTER:/tmp/mango-remote-release/"

# through ssh and tar: OpenWrt has no sftp server, which newer scp needs by default
(cd "$T" && COPYFILE_DISABLE=1 tar -cf - $FILES) | $SSH "root@$ROUTER" 'rm -rf /tmp/mango-remote-release && mkdir -p /tmp/mango-remote-release && tar -C /tmp/mango-remote-release -xf -'

env=
[ "${FORCE:-0}" = 1 ] && env="$env FORCE=1"
[ -n "${MR_NO_PACKAGES:-}" ] && env="$env MR_NO_PACKAGES=1"
# -t: a terminal for the credentials question on a first install
$SSH -t "root@$ROUTER" "$env sh /tmp/mango-remote-release/install.sh /tmp/mango-remote-release/mango-remote-openwrt-mipsel.tar.gz; rc=\$?; rm -rf /tmp/mango-remote-release; exit \$rc"
