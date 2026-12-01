#!/bin/bash
# Logs the LANPlay instances sent (crashes and "Enviar log"), from the receiver on Coolify.
#   scripts/logs.sh            lists them, newest first
#   scripts/logs.sh <name>     prints one (and symbolizes "LANPlay.exe+0x…" lines with symbols/<build>)
# The read token stays in ~/.config/lanplay/log-read-token (never in the repo).
set -euo pipefail
cd "$(dirname "$0")/.."
BASE=${LANPLAY_LOGS_URL:-https://lanplay-logs.buzato.dev.br}
AUTH="Authorization: Bearer $(cat ~/.config/lanplay/log-read-token)"
if [ $# -eq 0 ]; then
  curl -fsS -H "$AUTH" "$BASE/v1/logs" | python3 -c 'import json,sys
for x in json.load(sys.stdin): print("%8d  %s" % (x["bytes"], x["name"]))'
  exit 0
fi
LOG=$(curl -fsS -H "$AUTH" "$BASE/v1/logs/$1")
echo "$LOG"
BUILD=$(echo "$1" | sed -nE 's/.*-b([0-9]+)-.*/\1/p')
EXE="symbols/$BUILD/LANPlay.exe"
if [ -f "$EXE" ] && echo "$LOG" | grep -q "LANPlay.exe+0x"; then
  echo; echo "== símbolos (build $BUILD) =="
  echo "$LOG" | grep -oE "LANPlay\.exe\+0x[0-9a-f]+" | while read -r f; do
    off=${f#LANPlay.exe+}
    printf '%s  ' "$f"
    x86_64-w64-mingw32-addr2line -f -C -p -e "$EXE" "$(printf '0x%x' $((0x140000000 + off)))"
  done
fi
