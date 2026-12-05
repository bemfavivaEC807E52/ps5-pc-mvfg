#!/bin/bash
set -euo pipefail
export PATH="/clang64/bin:/usr/bin:$PATH"
export LLVM_CONFIG=/clang64/bin/llvm-config

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="${PS5_MVFG_DIR:-$(dirname "$HERE")/ps5-mvfg}"
SDK="${PS5_PAYLOAD_SDK:-$REPO/toolchain/ps5-payload-sdk}"
OUT="$HERE/ps5-mvexport-auto.elf"

"$SDK/bin/prospero-clang" -O2 -Wall -Wextra "$HERE/ps5-mvexport-auto.c" -o "$OUT"
printf '%s (%s bytes)\n' "$OUT" "$(stat -c %s "$OUT")"
sha256sum "$OUT"
