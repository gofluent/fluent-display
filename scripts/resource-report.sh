#!/usr/bin/env bash
# Prints current Fluent Display host resource usage (CPU/memory) from the local API and ps.
set -euo pipefail
API="${FLUENT_API:-http://127.0.0.1:47802}"
if curl -fsS --max-time 3 "$API/status" >/tmp/fd-resource-status.json; then
  python3 - <<'PY'
import json
s = json.load(open('/tmp/fd-resource-status.json'))
st = s.get('stats', {})
print(f"state={s.get('state')} clients={len(s.get('clients', []))} displays={len(s.get('displays', []))}")
if st:
    print(f"host cpu={st.get('cpuPercent', 0):.1f}% mem(phys_footprint)={st.get('memoryMB', 0):.1f} MB fps={st.get('fps', 0):.1f} bitrate={st.get('bitrateKbps', 0)/1000:.1f} Mbps")
PY
else
  echo "host API not reachable at $API"
fi
echo "--- processes (RSS / CPU%) ---"
ps -axo pid,rss,%cpu,comm | grep -iE "FluentDisplayHost|fluent-display-cli --listen|VTEncoderXPCService" | grep -v grep | awk '{printf "pid=%s rss=%.1fMB cpu=%s%% %s\n", $1, $2/1024, $3, $4}' | head -8
