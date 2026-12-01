#!/usr/bin/env bash
# Deduplication demo with the CLI: three "backup generations" of a synthetic data set.
set -euo pipefail
cd "$(dirname "$0")/.."
BIN=${DEDUPSTORE_BIN:-build/dedupstore}
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
STORE="$WORK/store"; SRC="$WORK/src"; mkdir -p "$SRC/docs"

# generation 1: 40 MiB of pseudo-random data in 4 files
for i in 1 2 3 4; do head -c $((10*1024*1024)) /dev/urandom > "$SRC/file$i.bin"; done
head -c $((1024*1024)) /dev/urandom > "$SRC/docs/notes.dat"

echo "== generation 1 (all new)"
$BIN --root "$STORE" put-dir "$SRC" -j 4

echo "== generation 2: same files re-uploaded under a new prefix -> no new bytes expected"
for f in $(cd "$SRC" && find . -type f | sed 's|^\./||'); do
  $BIN --root "$STORE" put "gen2/$f" "$SRC/$f" > /dev/null
done
$BIN --root "$STORE" stats

echo "== generation 3: 64 bytes inserted at the START of file1.bin (everything shifts)"
{ head -c 64 /dev/urandom; cat "$SRC/file1.bin"; } > "$WORK/file1.shifted"
$BIN --root "$STORE" put gen3/file1.bin "$WORK/file1.shifted"

echo "== totals"
$BIN --root "$STORE" stats
echo "== verify (4 threads)"
$BIN --root "$STORE" verify -j 4
echo "== restore + compare"
$BIN --root "$STORE" get gen3/file1.bin "$WORK/restored.bin"
cmp "$WORK/restored.bin" "$WORK/file1.shifted" && echo "restored file is byte-identical"
echo "== delete every copy of file1.bin, then gc: only chunks nothing refers to anymore are freed"
for k in file1.bin gen2/file1.bin gen3/file1.bin; do $BIN --root "$STORE" rm "$k"; done
$BIN --root "$STORE" gc
$BIN --root "$STORE" verify -j 4
