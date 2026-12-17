#!/bin/bash
set -e

D=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
. "$D/env.sh"
J=${1:-${JOBS:-4}}
[ "$J" -gt 0 ] 2>/dev/null || { echo "JOBS must be positive." >&2; exit 2; }
[ -n "$CLANG" ] && [ -x "$CLANG/clang" ] || { echo "Missing ACK Clang. Run scripts/run-limited.sh bootstrap first." >&2; exit 1; }
export PATH=$CLANG:${R:+$R/bin:}$W/prebuilts/clang-tools/linux-x86/bin:$TOOLS:$W/prebuilts/build-tools/linux-x86/bin:/usr/bin:/bin
export KBUILD_GENDWARFKSYMS_STABLE=1 KBUILD_BUILD_HOST=build-host KBUILD_BUILD_USER=build-user KBUILD_BUILD_VERSION=1
SRC=$K618_DIR/iorap2
OUT=$K618/out-iorap2
DEST=$K618_DIR/../dist/iorap2/iorap2.ko
[ -f "$O/Module.symvers" ] || { echo "Missing $O/Module.symvers; build the matching GKI first." >&2; exit 1; }
mkdir -p "$OUT" "$(dirname "$DEST")"
make -C "$W/common" O="$O" M="$SRC" MO="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 PAHOLE="$TOOLS/pahole" -j"$J" modules
[ -s "$OUT/iorap2.ko" ] || { echo "iorap2.ko was not produced." >&2; exit 1; }
python3 -I "$D/k618_stage_crc.py" "$O/Module.symvers" "$OUT"
cp "$OUT/iorap2.ko" "$DEST"
echo "Built $DEST"
