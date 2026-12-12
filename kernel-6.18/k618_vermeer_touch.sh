#!/usr/bin/env bash
set -euo pipefail

port=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
. "$port/env.sh"

output=$1
jobs=${2:-4}
mkdir -p "$output"
scratch=$(mktemp -d "$output/source.XXXXXX")
revision=c286ab85f4982c9b5967e18405f4e2da0332ce4d
digest=203b5441702b8f9c89a1d7a7b7d3d9ccd9e954dc9e07bca087b9210a87733871
archive=${VERMEER_TOUCH_ARCHIVE:-$scratch/micode-touch.tar.gz}
if [ -z "${VERMEER_TOUCH_ARCHIVE:-}" ]; then
    curl --fail --location --retry 2 --output "$archive" \
        "https://codeload.github.com/MiCode/vendor_xiaomi_proprietary_touch-driver/tar.gz/$revision"
fi
printf '%s  %s\n' "$digest" "$archive" | sha256sum --check

prefix=vendor_xiaomi_proprietary_touch-driver-$revision
goodix_path=p2/goodix/goodix_9615v
tar -xf "$archive" -C "$scratch" --strip-components=1 "$prefix/$goodix_path" "$prefix/xiaomi"
goodix=$scratch/$goodix_path
python3 -I "$port/k618_vermeer_touch.py" "$goodix" "$scratch/xiaomi"
ln -s ../xiaomi "$scratch/p2/xiaomi"
printf 'obj-m := xiaomi/ %s/\n' "$goodix_path" > "$scratch/Kbuild"

# MiCode's popsicle Goodix and TouchFeature options, with the SM8550 panel notifier.
flags="-I$S/include -Wno-error=missing-prototypes -Wno-error=missing-variable-declarations"
flags="$flags -DCONFIG_QCOM_PANEL_EVENT_NOTIFIER_MODULE=1 -DTOUCH_THP_SUPPORT -DTOUCH_FOD_SUPPORT -DTOUCH_MULTI_PANEL_NOTIFIER_SUPPORT"
printf '\nccflags-y += %s\n' "$flags" >> "$scratch/xiaomi/Kbuild"
printf '\nccflags-y += %s -DTOUCH_THERMAL_TEMPERATURE -DCONFIG_K618_VERMEER_KEEP_TOUCH_FW=1\n' \
    "$flags" >> "$goodix/Kbuild"

export KBUILD_GENDWARFKSYMS_STABLE=1
export PATH="$CLANG:${R:+$R/bin:}$W/prebuilts/clang-tools/linux-x86/bin:$TOOLS:$W/prebuilts/build-tools/linux-x86/bin:/usr/sbin:/usr/bin:/bin"
make -C "$W/common" O="$O" ARCH=arm64 LLVM=1 LLVM_IAS=1 M="$scratch" \
    "TOUCHFEATURE_ROOT=$scratch/xiaomi" "KBUILD_EXTRA_SYMBOLS=$S/Module.symvers" -j"$jobs" modules \
    > "$scratch/build.log" 2>&1 || { tail -35 "$scratch/build.log" >&2; exit 1; }
install -m 0644 "$scratch/xiaomi/xiaomi_touch.ko" "$goodix/goodix_core.ko" "$output"
echo "K70 touch modules: $output ($revision)"
