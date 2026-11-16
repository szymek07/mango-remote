#!/usr/bin/env bash
# Stop the test setup. Patterns are anchored at the start of the command line, so they
# cannot match a shell whose command line merely mentions these names.
for p in $(pgrep -f '^[^ ]*/mango-remote --bind 127\.0\.0\.1 --base-port 51000') \
         $(pgrep -f '^[^ ]*python3 [^ ]*/fake_radio\.py ') \
         $(pgrep -f '^[^ ]*/socat pty,raw'); do
  [ "$p" != "$$" ] && kill "$p" 2>/dev/null
done
sleep 0.5
echo stopped
