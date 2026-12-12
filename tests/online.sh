#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
make all
tmp=$(mktemp -d)
cleanup() {
  for pid in ${bridge:-} ${server:-}; do kill "$pid" 2>/dev/null || true; wait "$pid" || true; done
  rm -rf "$tmp"
}
trap cleanup EXIT
ready() {
  for n in $(seq 1 100); do
    if grep -q '^READY ' "$1"; then return; fi
    sleep .1
  done
  cat "$1"
  exit 1
}
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost \
  -addext subjectAltName=IP:127.0.0.1 -keyout "$tmp/key" -out "$tmp/crt" 2>"$tmp/gen"
python3 online/relay.py serve --base 35560 --port 35565 --key "$tmp/key" --cert "$tmp/crt" >"$tmp/server" 2>&1 &
server=$!
ready "$tmp/server"
bridge_cmd() {
  timeout 12 python3 online/relay.py bridge --remote 127.0.0.1 --port 35565 --local-port 35570 --discover-port 35572 "$@"
}
if bridge_cmd >"$tmp/rejected" 2>&1; then exit 1; fi
grep -q CERTIFICATE_VERIFY_FAILED "$tmp/rejected"
echo "Untrusted certificate rejected"
python3 online/relay.py bridge --remote 127.0.0.1 --port 35565 --local-port 35570 --discover-port 35572 \
  --ca "$tmp/crt" --lan >"$tmp/bridge" 2>&1 &
bridge=$!
ready "$tmp/bridge"
./build/test_lockstep 35570 35572
if [ "$#" -gt 0 ]; then TEST_PORT=35570 "$@"; fi
