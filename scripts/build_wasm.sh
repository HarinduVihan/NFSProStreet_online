#!/bin/bash
# Build the runtime for wasm: out/wasm/prostreet.wasm, from the same lift as
# the native build (scripts/lift_boot.sh; AEMS banks too when lifted).
#
#   scripts/build_wasm.sh [gen-dir]
#
# Needs wasi-sdk in deps/ (or WASI=<dir>): https://github.com/WebAssembly/wasi-sdk
# releases, the build for this host (wasi-sdk-<v>-<arch>-<os>).  Target
# wasm32-wasip1-threads: guest threads are wasi threads, which need shared
# memory (in a browser: SharedArrayBuffer, so COOP/COEP headers).
#
# Memory: the guest owns [0, GUEST_END) of linear memory, the same addresses
# as natively (heaps, audio banks and thread stacks up to 0x80000000); the
# runtime's data, heap and stacks start at GUEST_END, and the memory can grow
# to 4 GB.  platform_web.c is the platform layer.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WASI="${WASI:-$(ls -d "$ROOT"/deps/wasi-sdk-* 2>/dev/null | tail -1)}"
[ -x "$WASI/bin/clang" ] || { echo "wasi-sdk not found in deps/ (set WASI=...)"; exit 1; }

GUEST_END=0x80000000
TARGET="--target=wasm32-wasip1-threads -pthread"
# setjmp/longjmp (_endthreadex, the CRT's _setjmp3) use wasm exception
# handling, in its standard form (exnref; wasmtime has no legacy form): needs
# LLVM 20 or later, so wasi-sdk 26 or later
FEAT="-msimd128 -mbulk-memory -mnontrapping-fptoint -mtail-call -mexception-handling -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false"
DEFS="-DGUEST_END=${GUEST_END}u -D_WASI_EMULATED_MMAN -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS"
# guest address 0 is real wasm memory (cpu.h)
COMMON="$TARGET $FEAT $DEFS -fno-delete-null-pointer-checks -fno-strict-aliasing -fwrapv -fno-stack-protector"

mkdir -p "$ROOT/out/wasm"
export CC="$WASI/bin/clang" PLATFORM=web
export OBJ="${OBJ:-$ROOT/out/obj-wasm}" BIN="${BIN:-$ROOT/out/wasm/prostreet.wasm}"
export CFLAGS="${CFLAGS:--O1 -w $COMMON}"
export RTFLAGS="${RTFLAGS:--O1 -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable -Wno-gnu-null-pointer-arithmetic $COMMON}"
export LDFLAGS="$TARGET -Wl,--import-memory,--export-memory,--shared-memory,--max-memory=4294967296 -Wl,--global-base=$((GUEST_END))"
export LIBS="-lsetjmp -lwasi-emulated-mman -lwasi-emulated-signal -lwasi-emulated-process-clocks"
exec "$ROOT/scripts/build_runtime.sh" "$@"
