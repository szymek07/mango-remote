#!/bin/sh
# Install or update mango-remote and its LuCI page on the router: ./openwrt/deploy.sh <router address>
# Needs the static build c/mango-remote-mipsel (make -C c). Keeps /etc/config/mango-remote if it exists.
set -eu
H=${1:?usage: $0 <router address>}
cd "$(dirname "$0")/.."
# Never restart under a connected client: its operator may be transmitting, and a
# restart drops the client's own stuck-TX watch (2026-11-15). FORCE=1 overrides.
client=$(ssh "root@$H" 'cat /tmp/mango-remote.status 2>/dev/null | sed -n "s/.*\"client\":\"\([^\"]*\)\".*/\1/p"')
if [ -n "$client" ] && [ "${FORCE:-0}" != 1 ]; then
	echo "deploy refused: client $client is connected (FORCE=1 to override)" >&2
	exit 1
fi
ssh "root@$H" 'mkdir -p /usr/share/mango-remote /etc/mango-remote && chmod 700 /etc/mango-remote'
ssh "root@$H" 'cat > /usr/share/mango-remote/mango-remote.new && chmod 755 /usr/share/mango-remote/mango-remote.new' < c/mango-remote-mipsel
ssh "root@$H" 'cat > /usr/share/mango-remote/mango-remote-mqtt.new && chmod 755 /usr/share/mango-remote/mango-remote-mqtt.new' < c/mango-remote-mqtt-mipsel
ssh "root@$H" 'cat > /etc/init.d/mango-remote.new && chmod 755 /etc/init.d/mango-remote.new' < openwrt/mango-remote.init
ssh "root@$H" '[ -e /etc/config/mango-remote ] || cat > /etc/config/mango-remote' < openwrt/mango-remote.config
ssh "root@$H" 'mkdir -p /etc/hotplug.d/ntp && cat > /etc/hotplug.d/ntp/50-mango-remote' < openwrt/ntp.hotplug
ssh "root@$H" 'mkdir -p /www/luci-static/resources/view && cat > /www/luci-static/resources/view/mango-remote.js' < openwrt/luci/view/mango-remote.js
tar -C openwrt/www -cf - mango-remote | ssh "root@$H" 'mkdir -p /www/mango-remote && tar -C /www -xf -'
ssh "root@$H" 'cat > /usr/share/luci/menu.d/luci-app-mango-remote.json' < openwrt/luci/menu.d/luci-app-mango-remote.json
ssh "root@$H" 'cat > /usr/share/rpcd/acl.d/luci-app-mango-remote.json' < openwrt/luci/acl.d/luci-app-mango-remote.json
ssh "root@$H" '
	mv /usr/share/mango-remote/mango-remote.new /usr/share/mango-remote/mango-remote
	mv /usr/share/mango-remote/mango-remote-mqtt.new /usr/share/mango-remote/mango-remote-mqtt
	mv /etc/init.d/mango-remote.new /etc/init.d/mango-remote
	for f in /etc/mango-remote/ /usr/share/mango-remote/ /etc/init.d/mango-remote /etc/hotplug.d/ntp/50-mango-remote /www/mango-remote/ /www/luci-static/resources/view/mango-remote.js \
	         /usr/share/luci/menu.d/luci-app-mango-remote.json /usr/share/rpcd/acl.d/luci-app-mango-remote.json; do
		grep -qx "$f" /etc/sysupgrade.conf || echo "$f" >> /etc/sysupgrade.conf
	done
	/etc/init.d/mango-remote enable
	/etc/init.d/mango-remote restart
	/etc/init.d/rpcd reload
	rm -rf /tmp/luci-indexcache* /tmp/luci-modulecache
	sleep 2; logread -e mango-remote | tail -2'
