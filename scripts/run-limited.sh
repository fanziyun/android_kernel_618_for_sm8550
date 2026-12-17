#!/usr/bin/env bash
# Public entry point: enforce memory, swap and CPU limits for preparation/build.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
action=${1:-}
case "$action" in bootstrap|prepare|build|build-vermeer-audio|verify|test-installer|test-runtime) ;; *) echo 'Usage: bash scripts/run-limited.sh bootstrap|prepare|build|build-vermeer-audio|verify|test-installer|test-runtime'; exit 2;; esac
shift
. "$here/project-env.sh"
build_env=(BUILD_ROOT="$BUILD_ROOT" JOBS="${JOBS:-4}" WITH_KSU="$WITH_KSU" WITH_SUSFS="$WITH_SUSFS"
           IORAP2="${IORAP2:-0}")
if [ "$action" = build-vermeer-audio ]; then
  build_env+=(VERMEER_TAG="${VERMEER_TAG:-}" VERMEER_SMOKE="${VERMEER_SMOKE:-0}"
              VERMEER_WALT="${VERMEER_WALT:-0}"
              VERMEER_MILLET="${VERMEER_MILLET:-1}"
              VERMEER_BERLIN="${VERMEER_BERLIN:-0}" VERMEER_SOURCE_TOUCH="${VERMEER_SOURCE_TOUCH:-}"
              VERMEER_TOUCH_ARCHIVE="${VERMEER_TOUCH_ARCHIVE:-}"
              CONT_SPLASH="${CONT_SPLASH:-}" BL_LEVEL="${BL_LEVEL:-}" LOG_PART="${LOG_PART-}")
else
  build_env+=(TAG="${TAG:-release}")
fi
launcher=()
if [ "$(id -u)" -ne 0 ]; then launcher=(--user); fi
exec systemd-run "${launcher[@]}" --scope --quiet \
  -p MemoryMax=12G -p MemoryHigh=10G -p MemorySwapMax=1G -p CPUQuota=400% \
  env "${build_env[@]}" \
  bash "$here/cgroup-check.sh" bash "$here/$action.sh" "$@"
