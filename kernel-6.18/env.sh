# env.sh: where the 6.18 work lives, sourced by the scripts here. Everything big stays in WSL's own
# file system, not in the repo; set these from outside to put it elsewhere:
#   NB    the build area (default ~/xiaomi13-k618-build of the user the script runs as -- also under
#         `systemd-run --uid=`, whose HOME is still root's)
#   K618  the 6.18 tree: ws/ (Google's kernel workspace), out-gki/, soc/, src/fuxi/, boot-test/
K618_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
NB=${NB:-$(getent passwd "$(id -un)" | cut -d: -f6)/xiaomi13-k618-build}
K618=${K618:-$NB/k618}
W=$K618/ws
O=$K618/out-gki
BOOT_OUT=${BOOT_OUT:-$K618/boot-test}
IR_OUT=${IR_OUT:-$K618/out-gki-ir}
S=$K618/soc
WITH_KSU=${WITH_KSU:-1}
WITH_SUSFS=${WITH_SUSFS:-$WITH_KSU}
# The ACK checkout specifies the Clang and Rust versions for its baseline.
constants=$W/common/build.config.constants
R= CLANG=
if [ -r "$constants" ]; then
    clang_version=$(sed -n 's/^CLANG_VERSION="\(r[[:alnum:].]*\)"$/\1/p' "$constants")
    rust_version=$(sed -n 's/^RUSTC_VERSION="\([[:alnum:].]*\)"$/\1/p' "$constants")
    if [ -n "$clang_version" ]; then
        clang_root=$W/prebuilts/clang/host/linux-x86/clang-$clang_version
        CLANG=$clang_root/bin
        export LIBCLANG_PATH="$clang_root/lib"
    fi
    if [ -n "$rust_version" ]; then R=$W/prebuilts/rust-toolchain/linux-x86/$rust_version; fi
fi
TOOLS=$W/prebuilts/kernel-build-tools/linux_musl-x86/bin
