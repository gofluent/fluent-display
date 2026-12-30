#!/usr/bin/env bash
# Quick health check for the local Fluent Display host (control port + local API).
set -euo pipefail
API="${FLUENT_API:-http://127.0.0.1:47802}"
if ! curl -fsS --max-time 3 "$API/status" >/tmp/fluent-status.json; then
  echo "UNHEALTHY: host API not reachable at $API"
  exit 1
fi
python3 - <<'PY'
import json
s = json.load(open('/tmp/fluent-status.json'))
print("state:", s.get("state"), "| host:", s.get("hostName"), s.get("hostId"))
clients = s.get("clients", [])
displays = s.get("displays", [])
for c in clients:
    print(f"  client {c.get('name')} @ {c.get('address')} streaming={c.get('streaming')} rtt={c.get('rttMs', 0):.1f} ms")
for d in displays:
    print(f"  display {d.get('displayID')} for {d.get('client')} {d.get('width')}x{d.get('height')}@{d.get('fps')} {d.get('codec')} {d.get('bitrateKbps')} kbps")
if not displays:
    print("  (no active displays)")
PY
