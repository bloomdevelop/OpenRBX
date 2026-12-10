#!/usr/bin/env bash
# End-to-end check of the installed Zig WebService with the C++ engine.
# Build first: ninja -C build webservice
set -euo pipefail

ROOT="${1:-$(cd "$(dirname "$0")/../../" && pwd)}"
BIN="$ROOT/build/WebService"
PORT="${PORT:-18080}"
BASE="http://127.0.0.1:$PORT"

if [[ ! -x "$BIN" ]]; then
	echo "missing $BIN — run: ninja -C build webservice" >&2
	exit 1
fi

"$BIN" --port "$PORT" --content "$ROOT/build/content" >/tmp/opencode/polyform-smoke.log 2>&1 &
PID=$!
trap 'kill -INT "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true' EXIT

for _ in $(seq 1 40); do
	curl -sf "$BASE/status" >/dev/null 2>&1 && break
	sleep 0.25
done

check() {
	local label="$1" url="$2" expected="$3"
	local body
	body=$(curl -sf "$url")
	if [[ "$body" != *"$expected"* ]]; then
		echo "FAIL $label: expected '$expected', got '$body'" >&2
		exit 1
	fi
	echo "ok   $label"
}

check version "$BASE/version" '"version":"'
check status "$BASE/status" '"environmentCount":0'
# PUT needs a body, so use curl directly for the job operations.
result=$(curl -sf -X PUT "$BASE/jobs/smoke" -H 'Content-Type: application/json' \
	-d '{"script":"return 1 + 2","timeout":60}')
[[ "$result" == *'"result":[3]'* ]] || { echo "FAIL open: $result" >&2; exit 1; }
echo "ok   open + Lua evaluation"

result=$(curl -sf -X POST "$BASE/jobs/smoke/execute" -H 'Content-Type: application/json' \
	-d '{"script":"return 6 * 7","arguments":[9,"hi"]}')
[[ "$result" == *'"result":[42]'* ]] || { echo "FAIL execute: $result" >&2; exit 1; }
echo "ok   execute with arguments"

check jobs "$BASE/jobs" '"smoke"'
check api-status "$BASE/api/status" '"engine":"external"'

soap=$(curl -sf -X POST "$BASE/" -H 'Content-Type: text/xml' \
	-d '<soap:Envelope xmlns:soap="http://schemas.xmlsoap.org/soap/envelope/"><soap:Body><HelloWorld xmlns="urn:Roblox"/></soap:Body></soap:Envelope>')
[[ "$soap" == *"Hello World"* ]] || { echo "FAIL soap: $soap" >&2; exit 1; }
echo "ok   SOAP HelloWorld"

curl -sf -X DELETE "$BASE/jobs/smoke" >/dev/null
echo "ok   close job"
echo "all checks passed"
