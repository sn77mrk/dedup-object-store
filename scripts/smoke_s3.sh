#!/usr/bin/env bash
# Start the S3 gateway on a free port and exercise it with curl (PUT, GET, HEAD, list, DELETE).
set -euo pipefail
cd "$(dirname "$0")/.."
export DEDUPSTORE_BIN=${DEDUPSTORE_BIN:-$PWD/build/dedupstore}
export DEDUP_ROOT=$(mktemp -d)
PORT=${PORT:-18080}
(cd python && python3 -m uvicorn s3_gateway.app:app --port "$PORT" --log-level warning) &
PID=$!
trap 'kill $PID 2>/dev/null || true; rm -rf "$DEDUP_ROOT"' EXIT
for _ in $(seq 50); do curl -fs "localhost:$PORT/healthz" >/dev/null && break; sleep 0.2; done

URL=http://localhost:$PORT
head -c 200000 /dev/urandom > /tmp/smoke.bin
curl -fs -X PUT --data-binary @/tmp/smoke.bin "$URL/demo/backups/smoke.bin" -D - -o /dev/null | grep -i etag
curl -fs "$URL/demo/backups/smoke.bin" | cmp - /tmp/smoke.bin && echo "GET returns identical bytes"
curl -fsI "$URL/demo/backups/smoke.bin" | grep -i content-length
curl -fs "$URL/demo?list-type=2&prefix=backups/" | head -c 400; echo
curl -fs -X DELETE "$URL/demo/backups/smoke.bin" -o /dev/null -w "DELETE -> %{http_code}\n"
curl -s -o /dev/null -w "GET after delete -> %{http_code}\n" "$URL/demo/backups/smoke.bin"
