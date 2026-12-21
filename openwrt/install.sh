#!/bin/sh
# Installs or updates mango-remote on an OpenWrt router (MT7628, such as the GL.iNet Mango) from a
# GitHub release. On the router, as root:
#
#   wget -O /tmp/install.sh https://github.com/szymek07/mango-remote/releases/latest/download/install.sh && sh /tmp/install.sh
#
# or with the release files copied to the router (no internet there, or GitHub out of its reach;
# openwrt/remote-install.sh does that from a computer):
#
#   sh install.sh mango-remote-openwrt-mipsel.tar.gz
#
# It installs the OpenWrt packages it needs and does not have yet (apk on 25.12 and newer, opkg
# before; nothing is downloaded when all are there, as on an update), the server, the
# MQTT bridge, the init script, the phone page and the LuCI entry; keeps /etc/config/mango-remote and
# the credentials if they exist (asks for the credentials on a first install); adds the files to
# /etc/sysupgrade.conf; enables and restarts the service. It refuses while a client is connected.
#
# Environment: MR_VERSION=v0.1.0 (a given release instead of the latest), FORCE=1 (also with a client
# connected: check first that the radio is not keyed), MR_USER and MR_PASSWORD (credentials without
# asking), MR_NO_PACKAGES=1 (do not run apk/opkg). MR_ROOT=DIR installs below DIR, for tests only.
#
# Everything runs inside main, called on the last line: piped into sh, the script is read to its end
# before anything runs, so no command can swallow the rest of it from stdin.

REPO=${MR_REPO:-szymek07/mango-remote}
PKG=mango-remote-openwrt-mipsel.tar.gz
PACKAGES="kmod-usb-audio kmod-usb-serial-cp210x alsa-utils luci rpcd-mod-file"

say() { echo "mango-remote: $*"; }
die() { echo "mango-remote: $*" >&2; exit 1; }

# Runs a service command; with MR_ROOT (tests) it only says what it would do.
svc() {
	if [ -n "${MR_ROOT:-}" ]; then echo "(test) would run: $*"; return 0; fi
	"$@"
}

fetch() {   # URL FILE; -T: give up after 20 s without data instead of hanging
	wget -q -T 20 -O "$2" "$1" </dev/null || { rm -f "$2"; return 1; }
}

# Whether an OpenWrt package is installed (no network). With MR_ROOT (tests) from the files.
installed() {   # NAME
	if [ -z "$R" ] && command -v apk >/dev/null 2>&1; then apk info -e "$1" >/dev/null 2>&1
	elif [ -z "$R" ] && command -v opkg >/dev/null 2>&1; then opkg status "$1" 2>/dev/null | grep -q '^Status:.* installed'
	elif [ -f "$R/lib/apk/db/installed" ]; then grep -qx "P:$1" "$R/lib/apk/db/installed"
	elif [ -f "$R/usr/lib/opkg/status" ]; then grep -qx "Package: $1" "$R/usr/lib/opkg/status"
	else return 1; fi
}

# The user and password for the clients, from MR_USER/MR_PASSWORD or asked on the terminal.
ask_credentials() {   # FILE
	user=${MR_USER:-}; pass=${MR_PASSWORD:-}
	if [ -z "$user" ] || [ -z "$pass" ]; then
		# a failed redirection on exec would end the whole script: try it in a subshell first
		( : </dev/tty ) 2>/dev/null || return 1
		exec 3</dev/tty
		echo
		say "credentials for the clients (POTACAT, mango-bridge, Yaesu's programs), as on the SCU-LAN10:"
		while :; do
			printf 'user name: '; read -r user <&3 || return 1
			case "$user" in ''|*' '*) echo "  one word, no spaces" ;; *) [ ${#user} -le 32 ] && break; echo "  at most 32 characters" ;; esac
		done
		while :; do
			printf 'password (10 to 32 characters, not shown): '
			stty -echo <&3 2>/dev/null; read -r pass <&3; r=$?; stty echo <&3 2>/dev/null; echo
			[ $r -eq 0 ] || return 1
			if [ ${#pass} -lt 10 ] || [ ${#pass} -gt 32 ]; then echo "  10 to 32 characters"; continue; fi
			printf 'the same again: '
			stty -echo <&3 2>/dev/null; read -r pass2 <&3; stty echo <&3 2>/dev/null; echo
			[ "$pass" = "$pass2" ] && break
			echo "  not the same, once more"
		done
		exec 3<&-
	fi
	( umask 077; mkdir -p "$(dirname "$1")"; printf '%s\n%s\n' "$user" "$pass" > "$1" )
	chmod 600 "$1"
}

main() {
	set -eu
	R=${MR_ROOT:-}
	[ "$(id -u)" = 0 ] || [ -n "$R" ] || die "run this as root on the router"
	[ -f "$R/etc/openwrt_release" ] || die "this is not OpenWrt ($R/etc/openwrt_release missing)"
	DISTRIB_ARCH=; . "$R/etc/openwrt_release"
	case "$DISTRIB_ARCH" in
		mipsel_*) ;;
		*) die "the release is built for MIPS little endian routers (MT7628, such as the Mango); this one is $DISTRIB_ARCH. Build from source instead: INSTALL.md, \"Other routers\"" ;;
	esac

	# never under a connected client: its operator may be transmitting (as deploy.sh)
	client=$(sed -n 's/.*"client":"\([^"]*\)".*/\1/p' "$R/tmp/mango-remote.status" 2>/dev/null || true)
	if [ -n "$client" ] && [ "${FORCE:-0}" != 1 ]; then
		die "client $client is connected; close it first (or FORCE=1, after checking that the radio is not keyed)"
	fi

	W=$(mktemp -d "${TMPDIR:-/tmp}/mango-remote.XXXXXX")
	trap 'rm -rf "$W"' EXIT
	if [ $# -ge 1 ]; then
		[ -f "$1" ] || die "$1: no such file"
		cp "$1" "$W/$PKG"
		sums="$(dirname "$1")/SHA256SUMS"
		if [ -f "$sums" ]; then cp "$sums" "$W/SHA256SUMS"; else say "no SHA256SUMS next to $1: not checked"; fi
	else
		if [ -n "${MR_VERSION:-}" ]; then base="https://github.com/$REPO/releases/download/$MR_VERSION"
		else base="https://github.com/$REPO/releases/latest/download"; fi
		say "downloading $base/$PKG"
		fetch "$base/$PKG" "$W/$PKG" || die "download failed. If the router cannot reach GitHub, install from a computer: openwrt/remote-install.sh ROUTER (see INSTALL.md)"
		fetch "$base/SHA256SUMS" "$W/SHA256SUMS" || die "download of SHA256SUMS failed"
	fi
	if [ -f "$W/SHA256SUMS" ]; then
		( cd "$W" && grep "  $PKG\$" SHA256SUMS | sha256sum -c - >/dev/null ) || die "$PKG does not match SHA256SUMS: download again"
	fi
	mkdir -p "$W/root"
	tar -C "$W/root" -xzf "$W/$PKG" || die "$PKG: cannot unpack"
	new=$(cat "$W/root/usr/share/mango-remote/VERSION" 2>/dev/null || echo "?")
	old=$(cat "$R/usr/share/mango-remote/VERSION" 2>/dev/null || true)
	if [ -n "$old" ]; then say "updating $old -> $new"
	elif [ -x "$R/usr/share/mango-remote/mango-remote" ]; then say "updating (installed by deploy.sh) -> $new"
	else say "installing $new"; fi

	missing=
	for p in $PACKAGES; do installed "$p" || missing="$missing $p"; done
	if [ -z "$missing" ]; then
		say "OpenWrt packages: all there"
	elif [ -n "${MR_NO_PACKAGES:-}" ]; then
		say "OpenWrt packages missing, not installed (MR_NO_PACKAGES):$missing"
	elif [ -n "$R" ]; then
		echo "(test) would install:$missing"
	else
		say "OpenWrt packages to install:$missing (if this hangs: Ctrl+C, install them by hand, see INSTALL.md)"
		if command -v apk >/dev/null 2>&1; then
			apk update </dev/null >/dev/null && apk add $missing </dev/null || die "apk add failed"
		elif command -v opkg >/dev/null 2>&1; then
			opkg update </dev/null >/dev/null && opkg install $missing </dev/null || die "opkg install failed"
		else
			die "neither apk nor opkg found"
		fi
	fi

	S=$W/root
	mkdir -p "$R/usr/share/mango-remote" "$R/etc/mango-remote" "$R/etc/init.d" "$R/etc/hotplug.d/ntp" \
		"$R/www/mango-remote" "$R/www/luci-static/resources/view" "$R/usr/share/luci/menu.d" "$R/usr/share/rpcd/acl.d"
	chmod 700 "$R/etc/mango-remote"
	# running programs cannot be overwritten: write next to them, then rename
	for f in mango-remote mango-remote-mqtt; do
		cp "$S/usr/share/mango-remote/$f" "$R/usr/share/mango-remote/$f.new"
		chmod 755 "$R/usr/share/mango-remote/$f.new"
		mv "$R/usr/share/mango-remote/$f.new" "$R/usr/share/mango-remote/$f"
	done
	cp "$S/usr/share/mango-remote/VERSION" "$S/usr/share/mango-remote/mango-remote.config.default" "$R/usr/share/mango-remote/"
	cp "$S/etc/init.d/mango-remote" "$R/etc/init.d/mango-remote.new"
	chmod 755 "$R/etc/init.d/mango-remote.new"
	mv "$R/etc/init.d/mango-remote.new" "$R/etc/init.d/mango-remote"
	cp "$S/etc/hotplug.d/ntp/50-mango-remote" "$R/etc/hotplug.d/ntp/"
	cp "$S"/www/mango-remote/* "$R/www/mango-remote/"
	cp "$S/www/luci-static/resources/view/mango-remote.js" "$R/www/luci-static/resources/view/"
	cp "$S/usr/share/luci/menu.d/luci-app-mango-remote.json" "$R/usr/share/luci/menu.d/"
	cp "$S/usr/share/rpcd/acl.d/luci-app-mango-remote.json" "$R/usr/share/rpcd/acl.d/"
	if [ ! -e "$R/etc/config/mango-remote" ]; then
		mkdir -p "$R/etc/config"
		cp "$S/usr/share/mango-remote/mango-remote.config.default" "$R/etc/config/mango-remote"
		say "default settings in /etc/config/mango-remote (transmitting off; change them on the radio page)"
	fi

	touch "$R/etc/sysupgrade.conf"
	for f in /etc/mango-remote/ /usr/share/mango-remote/ /etc/init.d/mango-remote /etc/hotplug.d/ntp/50-mango-remote \
	         /www/mango-remote/ /www/luci-static/resources/view/mango-remote.js \
	         /usr/share/luci/menu.d/luci-app-mango-remote.json /usr/share/rpcd/acl.d/luci-app-mango-remote.json; do
		grep -qx "$f" "$R/etc/sysupgrade.conf" || echo "$f" >> "$R/etc/sysupgrade.conf"
	done

	creds=$R/etc/mango-remote/credentials
	if [ ! -s "$creds" ]; then
		if ! ask_credentials "$creds"; then
			svc /etc/init.d/mango-remote enable
			svc /etc/init.d/rpcd reload
			say "installed, but NOT started: no credentials yet and no terminal to ask on. Create them:"
			echo "  mkdir -p /etc/mango-remote && umask 077 && printf 'USER\\nPASSWORD\\n' > /etc/mango-remote/credentials"
			echo "  /etc/init.d/mango-remote restart"
			exit 0
		fi
		say "credentials saved in /etc/mango-remote/credentials (mode 600)"
	fi

	svc /etc/init.d/mango-remote enable
	svc /etc/init.d/mango-remote restart
	svc /etc/init.d/rpcd reload
	rm -rf "$R"/tmp/luci-indexcache* "$R/tmp/luci-modulecache"
	ip=$(uci -q get network.lan.ipaddr 2>/dev/null | cut -d/ -f1 || true)
	if [ -z "$R" ]; then
		sleep 2
		logread -e mango-remote 2>/dev/null | tail -3
	fi
	say "done ($new). Radio page: http://${ip:-ROUTER}/mango-remote/ (log in with the router's root password)"
}

main "$@"
