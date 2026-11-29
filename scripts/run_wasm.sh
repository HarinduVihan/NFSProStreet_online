#!/bin/bash
# Run the wasm build headless under wasmtime, as scripts/run_boot.sh runs the
# native one: same arguments, same PROSTREET_* switches (passed through).
#
#   scripts/run_wasm.sh [pe-image] [timeout-seconds]
#
# Logs to out/wasm/boot.log.  Needs wasmtime 46 in deps/ (or WASMTIME=...):
# the last release with wasi-threads (-S threads), which the guest threads
# use; https://github.com/bytecodealliance/wasmtime/releases.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
PE="${1:-artifacts/nfs.exe.unpacked}"
LIMIT="${2:-300}"
LOG="${LOG:-$ROOT/out/wasm/boot.log}"
WT="${WASMTIME:-$(ls -d deps/wasmtime-v46*/wasmtime 2>/dev/null | tail -1)}"
[ -x "$WT" ] || { echo "wasmtime not found in deps/ (set WASMTIME=...)"; exit 1; }
ENV=()
while IFS='=' read -r k _; do ENV+=(--env "$k"); done < <(env | grep '^PROSTREET_')
mkdir -p "$(dirname "$LOG")" savedata   # the saves: SHGetFolderPathA gives <cwd>/savedata, /savedata under WASI
echo "== running out/wasm/prostreet.wasm $PE under $WT (timeout ${LIMIT}s) =="
# The game recurses deeply (natively its thread gets a 1 GB stack), so the
# wasm call stack gets 256 MB.
timeout "$LIMIT" "$WT" run -W threads=y,shared-memory=y,exceptions=y,tail-call=y,max-wasm-stack=268435456 \
    -S threads=y "${ENV[@]}" --dir . --dir savedata::/savedata out/wasm/prostreet.wasm "$PE" >"$LOG" 2>&1
rc=$?
echo "== exit $rc, log: $LOG ($(wc -l <"$LOG") lines) =="
tail -30 "$LOG"
exit $rc
