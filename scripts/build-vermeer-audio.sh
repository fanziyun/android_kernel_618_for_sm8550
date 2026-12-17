#!/usr/bin/env bash
# Build a K70-only temporary boot image. No adb/fastboot or partition writes.
set -euo pipefail
[ "${K618_LIMITS_VERIFIED:-}" = 1 ] || { echo 'Use scripts/run-limited.sh build-vermeer-audio.' >&2; exit 2; }
rebuild=0
if [ "${1:-}" = --rebuild ]; then
  rebuild=1
  shift
fi
if [ "$#" -lt 4 ] || [ "$#" -gt 5 ]; then
  echo 'Usage: build-vermeer-audio [--rebuild] <vendor_boot lib/modules> <vendor_dlkm modules.load> <odm firmware dir> <init_boot.img> [MiCode archive]' >&2
  exit 2
fi
. "$(dirname -- "${BASH_SOURCE[0]}")/project-env.sh"
port="$PROJECT_ROOT/kernel-6.18"
. "$port/env.sh"
. "$PROJECT_ROOT/profiles/vermeer.env"
if [ "${VERMEER_SMOKE:-0}" = 1 ]; then
  # The LTS trial uses the SoC and Techpack drivers rebuilt against this ACK.
  export MADRID= CRC_OVERRIDE= GOODIX_DT=0 TOUCH_PATCH=0 TPRAW=0 VERMEER_FOD_DIRECT=0
  VERMEER_SOURCE_TOUCH=0
elif [ "${VERMEER_BERLIN:-0}" != 1 ]; then
  VERMEER_SOURCE_TOUCH=${VERMEER_SOURCE_TOUCH:-1}
fi

dist="$PROJECT_ROOT/dist/vermeer-audio"
if [ -n "${VERMEER_TAG:-}" ]; then
  [[ "$VERMEER_TAG" =~ ^[A-Za-z0-9][A-Za-z0-9_-]*$ ]] || { echo 'Invalid VERMEER_TAG.' >&2; exit 2; }
  dist="$dist/$VERMEER_TAG"
elif [ "${VERMEER_WALT:-0}" = 1 ]; then
  dist="$dist/walt"
fi

STOCK=$(realpath -e -- "$1")
STAGE2=$(realpath -e -- "$2")
GOODIX_FW_DIR=$(realpath -e -- "$3")
init_boot=$(realpath -e -- "$4")
export STOCK STAGE2 GOODIX_FW_DIR
if [ "$STAGE2" -ef "$STOCK/modules.load" ] ||
   [ "$(dirname -- "$STAGE2")" = "$STOCK" ]; then
  echo 'The second argument must be vendor_dlkm/lib/modules/modules.load, not vendor_boot modules.load.' >&2
  exit 2
fi
case "$STOCK$STAGE2$GOODIX_FW_DIR$init_boot" in *[[:space:]]*) echo 'Input paths must not contain whitespace.' >&2; exit 2;; esac
[ -s "$STOCK/modules.load" ] && [ -f "$STOCK/modules.blocklist" ] && [ -s "$STAGE2" ] && [ -s "$init_boot" ] &&
  [ -s "$GOODIX_FW_DIR/aw882xx_acf.bin" ] || { echo 'Missing vermeer load lists or AW882xx firmware.' >&2; exit 2; }
compgen -G "$GOODIX_FW_DIR/goodix_cfg_group_*.bin" >/dev/null ||
  { echo 'Missing vermeer Goodix firmware.' >&2; exit 2; }
[ -f "$BUILD_ROOT/.xiaomi13-k618-ready" ] ||
  { echo 'Run scripts/run-limited.sh bootstrap first.' >&2; exit 2; }
k618_check_ack
jobs=${JOBS:-4}
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || { echo 'JOBS must be a positive integer.' >&2; exit 2; }

# Keep the K70 stage and the kernel that embeds it outside the default build's directories.
export BOOT_OUT="$K618/boot-test-vermeer" IR_OUT="$K618/out-gki-ir-vermeer" TAG=''
if [ "${VERMEER_WALT:-0}" = 1 ]; then
  BOOT_OUT="$K618/boot-test-vermeer-walt"
  IR_OUT="$K618/out-gki-ir-vermeer-walt"
fi
exec {build_lock}>"$K618/.vermeer-audio.lock"
flock "$build_lock"

scratch=$(mktemp -d "$K618/vermeer-audio.XXXXXX")
echo "K70 audio build directory: $scratch"
revision=47198985a9dababcc8365772cddbc5fcfdd6b63e
digest=6a33321630eae0caeaea44677baabf278b15ac9538700ff8701dd1ae91ba53e4
archive=${5:-$scratch/micode-audio.tar.gz}
if [ "$#" = 4 ]; then
  curl --fail --location --retry 2 --output "$archive" \
    "https://codeload.github.com/MiCode/vendor_qcom_opensource_audio-kernel/tar.gz/$revision"
fi
printf '%s  %s\n' "$digest" "$archive" | sha256sum --check
aw="$scratch/aw882xx"
board="$scratch/audio-kalama"
mkdir "$aw" "$board" "$scratch/modules"
tar -xf "$archive" -C "$aw" --strip-components=4 \
  "vendor_qcom_opensource_audio-kernel-$revision/asoc/codecs/aw882xx"
# MiCode ships these sources with CRLF; patch the LF form.
sed -i 's/\r$//' "$aw/inc/aw882xx.h" "$aw/src/"{aw882xx,aw882xx_bin_parse,aw882xx_calib}.c
patch -d "$aw" -p1 --batch --forward < "$PROJECT_ROOT/patches/vermeer-aw882xx-618.patch"
cat > "$aw/Kbuild" <<'EOF'
ccflags-y += -I$(src)/inc
obj-m := aw882xx_dlkm.o
aw882xx_dlkm-y := src/aw882xx.o src/aw882xx_bin_parse.o src/aw882xx_calib.o \
                 src/aw882xx_device.o src/aw882xx_dsp.o src/aw882xx_init.o \
                 src/aw882xx_monitor.o src/aw882xx_spin.o
EOF

if [ "$rebuild" = 1 ]; then
  bash "$port/k618_gki.sh" "$jobs"
  bash "$port/k618_stage2.sh" "$jobs"
  bash "$port/k618_tp.sh" "$jobs"
else
  [ -s "$O/Module.symvers" ] && [ -s "$S/Module.symvers" ] &&
    [ -s "$O/include/config/kernel.release" ] && [ -s "$O/.config" ] &&
    [ -s "$K618/tp-log/msm_ext_display.symvers" ] ||
    { echo 'Build GKI, SM8550 SoC and Techpack first or pass --rebuild.' >&2; exit 2; }
  ack=$(git -C "$W/common" rev-parse HEAD)
  release=$(cat "$O/include/config/kernel.release")
  case "$release" in
    *-g"${ack:0:12}"|*-g"${ack:0:12}"-*) ;;
    *) echo 'The existing GKI build is from a different ACK snapshot. Pass --rebuild.' >&2; exit 2;;
  esac
  expected_ksu=0 expected_susfs=0
  if [ "$WITH_KSU" = 1 ]; then
    expected_ksu=1
    [ "$WITH_SUSFS" != 1 ] || expected_susfs=1
  fi
  if [ "$(grep -cx 'CONFIG_KSU=y' "$O/.config")" != "$expected_ksu" ] ||
     [ "$(grep -cx 'CONFIG_KSU_SUSFS=y' "$O/.config")" != "$expected_susfs" ]; then
    echo 'The existing GKI build has different KernelSU or SUSFS settings. Pass --rebuild.' >&2
    exit 2
  fi
  bash "$port/k618_tp.sh" "$jobs" display audio bt dsp camera
fi

if [ "${IORAP2:-0}" = 1 ]; then
  bash "$port/k618_iorap2.sh" "$jobs"
  export IORAP2_MODULE="$PROJECT_ROOT/dist/iorap2/iorap2.ko"
fi

# The ROM's audio service and camera EVA driver use the legacy FastRPC ABI.
EVA=1 bash "$port/k618_rpc515.sh" "$jobs"
tp="$K618/vendor/qcom/opensource"
# Copy only sources; never apply the board-specific patch to the shared audio tree.
tar --exclude='*.ko' --exclude='*.o' --exclude='*.mod' --exclude='*.mod.c' \
  --exclude='.*.cmd' --exclude='Module.symvers' --exclude='modules.order' --exclude='.git' \
  -C "$tp/audio-kernel" -cf - . | tar -C "$board" -xf -
patch -d "$board" -p1 --batch --forward < "$PROJECT_ROOT/patches/vermeer-kalama-audio.patch"

export PATH="$CLANG:$R/bin:$W/prebuilts/clang-tools/linux-x86/bin:$TOOLS:$W/prebuilts/build-tools/linux-x86/bin:/usr/sbin:/usr/bin:/bin"
export KBUILD_BUILD_HOST=build-host KBUILD_BUILD_USER=build-user KBUILD_BUILD_VERSION=1
make_cmd=(make -C "$W/common" O="$O" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$jobs")
mkdir "$scratch/minet"
cp "$PROJECT_ROOT/module/minet618/"{Makefile,minet618.c} "$scratch/minet/"
"${make_cmd[@]}" M="$scratch/minet" modules \
  > "$scratch/minet.log" 2>&1 || { tail -40 "$scratch/minet.log" >&2; exit 1; }
export VERMEER_MINET_MODULE="$scratch/minet/minet618.ko"

if [ "${VERMEER_MILLET:-1}" = 1 ]; then
  mkdir "$scratch/millet"
  cp "$PROJECT_ROOT/module/millet/"{Makefile,binder.c,core.c,events.c,millet.h} "$scratch/millet/"
  "${make_cmd[@]}" M="$scratch/millet" modules \
    > "$scratch/millet.log" 2>&1 || { tail -40 "$scratch/millet.log" >&2; exit 1; }
  export VERMEER_MILLET_MODULE="$scratch/millet/millet_core.ko"
fi

if [ "${VERMEER_WALT:-0}" = 1 ]; then
  mkdir "$scratch/walt"
  (cd "$port/vermeer-walt" && tar --exclude='*.mod.c' -cf - Kbuild *.c *.h include) |
    tar -C "$scratch/walt" -xf -
  "${make_cmd[@]}" M="$scratch/walt" "KBUILD_EXTRA_SYMBOLS=$S/Module.symvers" modules \
    > "$scratch/walt.log" 2>&1 || { tail -40 "$scratch/walt.log" >&2; exit 1; }
  export VERMEER_WALT_MODULE="$scratch/walt/sched-walt.ko"
fi
"${make_cmd[@]}" M="$aw" modules KCFLAGS=-Wno-error "KBUILD_EXTRA_SYMBOLS=$S/Module.symvers" \
  > "$scratch/aw882xx.log" 2>&1 || { tail -30 "$scratch/aw882xx.log" >&2; exit 1; }

# Rebuild only machine_dlkm against the same providers and headers as the common audio group.
awk -F '\t' '$3 !~ /(^|\/)machine_dlkm$/' "$K618/tp-log/audio.symvers" > "$scratch/audio-providers.symvers"
includes="-nostdinc -I$S/include -I$S/include/uapi"
for header in synx-kernel/msm/synx synx-kernel/include synx-kernel/include/uapi \
  synx-kernel/include/uapi/linux synx-kernel/include/uapi/media \
  mm-drivers/hw_fence/include mm-drivers/hfi_core/inc mm-drivers/msm_ext_display/include \
  mm-drivers/sync_fence/include securemsm-kernel/hdcp securemsm-kernel/include \
  securemsm-kernel/include/linux dsp-kernel/include; do
  includes+=" -I$tp/$header"
done
"${make_cmd[@]}" M="$board" asoc/machine_dlkm.ko KERNEL_SRC="$W/common" KERNEL_ROOT="$W/common" \
  CONFIG_ARCH_KALAMA=y AUDIO_ROOT="$board" MODNAME=audio_dlkm \
  "KBUILD_EXTRA_SYMBOLS=$S/Module.symvers $scratch/audio-providers.symvers" \
  "NOSTDINC_FLAGS=$includes" "KCFLAGS=-Wno-error -include $K618/tp-autoconf.h" \
  > "$scratch/machine.log" 2>&1 || { tail -30 "$scratch/machine.log" >&2; exit 1; }

release=$(cat "$O/include/config/kernel.release")
while IFS= read -r module; do
  case "$module" in
    ''|'#'*) continue;;
    aw882xx_dlkm.ko) src="$aw/$module";;
    machine_dlkm.ko) src="$board/asoc/$module";;
    qcom_ipc_logging.ko) src="$S/$module";;
    frpc-adsprpc.ko) src="$K618/vendor/xiaomi/adsprpc-515/$module";;
    *) src="$K618/tpmods/$module";;
  esac
  version=$(modinfo -F vermagic "$src")
  [ "${version%% *}" = "$release" ] || { echo "Incompatible module: $src ($version)" >&2; exit 1; }
  install -m 0644 "$src" "$scratch/modules/$module"
done < "$port/k618_vermeer_audio.load"
install -m 0644 "$GOODIX_FW_DIR/aw882xx_acf.bin" "$scratch/modules/aw882xx_acf.bin"

if [ "${VERMEER_SOURCE_TOUCH:-0}" = 1 ]; then
  [ -s "$GOODIX_FW_DIR/goodix_cfg_group_vermeer.bin" ] || { echo 'Missing K70 Goodix controller config.' >&2; exit 2; }
  export VERMEER_TOUCH_DIR="$scratch/touch"
  bash "$port/k618_vermeer_touch.sh" "$VERMEER_TOUCH_DIR" "$jobs"
fi

# Use the source-built IPC provider, not the Madrid firmware copy.
if [ -n "$MADRID" ]; then
  MADRID=" $MADRID "
  export MADRID="${MADRID/ qcom_ipc_logging / }"
fi
export VERMEER_AUDIO_DIR="$scratch/modules" LOG_PART="${LOG_PART-}" BATCH=1 IR=1
bash "$port/k618_timg.sh" "$init_boot"
if [ "${IORAP2:-0}" = 1 ]; then
  modules="$BOOT_OUT/stage/rd/lib/modules"
  [ -s "$modules/iorap2.ko" ] && grep -Fxq iorap2.ko "$modules/k618_batch.load" ||
    { echo 'Missing iorap2 in Vermeer stage or batch list.' >&2; exit 1; }
fi
mkdir -p "$dist"
install -m 0644 "$BOOT_OUT/boot-618.img" "$dist/boot.img"
install -m 0644 "$BOOT_OUT/stage/rd/lib/modules/minet618.ko" "$dist/minet618.ko"
if [ -n "${VERMEER_MILLET_MODULE:-}" ]; then
  install -m 0644 "$BOOT_OUT/stage/rd/lib/modules/millet_core.ko" "$dist/millet_core.ko"
else
  rm -f -- "$dist/millet_core.ko"
fi
if [ "${VERMEER_WALT:-0}" = 1 ]; then
  install -m 0644 "$BOOT_OUT/stage/rd/lib/modules/sched-walt.ko" "$dist/sched-walt.ko"
else
  rm -f -- "$dist/sched-walt.ko"
fi
(cd "$dist" && sha256sum boot.img > boot.sha256)
echo "$dist/boot.img"
