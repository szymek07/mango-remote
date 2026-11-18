#!/usr/bin/env bash
# Start pty pair, simulated radio (tuner reply $1, default AC001;) and the C server on 127.0.0.1:51000.
# ALLOW_TX= (empty) starts the server receive-only; EXTRA= adds server options;
# LISTEN_AUTH= sets --listen-auth (empty = no session check on the listen port).
D=${D:-/tmp/mango-remote-test}; mkdir -p "$D"; HERE=$(cd "$(dirname "$0")" && pwd)
TUNER=${1:-AC001;}
SOCAT=$(command -v socat || echo "$(nix build --no-link --print-out-paths nixpkgs#socat 2>/dev/null | head -1)/bin/socat")
setsid -f "$SOCAT" pty,raw,echo=0,link=$D/pty-radio pty,raw,echo=0,link=$D/pty-host
sleep 1
setsid -f python3 "$HERE/fake_radio.py" "$D/pty-radio" "$TUNER" "$D/radio.log"
sleep 0.5
setsid -f "$HERE/../mango-remote" --bind 127.0.0.1 --base-port 51000 \
  --credentials "${CREDS:-$HOME/.config/mango-remote/credentials}" \
  --cat "$(readlink -f $D/pty-host)" --ptt-port '' \
  --rec-cmd "python3 $HERE/tone.py" --play-cmd "cat >> $D/play.raw" \
  --mixer-cmd '' --alsa-card '' --no-scope --status-file "$D/status.json" --ctl "$D/ctl" ${ALLOW_TX---allow-tx} ${LISTEN_AUTH+--listen-auth "$LISTEN_AUTH"} $EXTRA >> "$D/srv.log" 2>&1
sleep 1
pgrep -af 'mango-remote --bind 127|fake_radio|socat pty' | cut -c1-80
