#!/usr/bin/env bash
# One command: build, C++ unit tests, Python API tests, CLI demo, S3 smoke test.
set -euo pipefail
cd "$(dirname "$0")/.."
bash scripts/build.sh
(cd build && ctest --output-on-failure)
(cd python && python3 -m pip install -q -r requirements.txt && DEDUPSTORE_BIN=../build/dedupstore python3 -m pytest -q)
bash scripts/demo.sh
bash scripts/smoke_s3.sh
echo "ALL OK"
