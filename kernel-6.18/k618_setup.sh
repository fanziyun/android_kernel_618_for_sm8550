#!/bin/bash
# Populate the ACK and its toolchain from the same pins as the normal build.
set -eu
. "$(dirname "$(readlink -f "$0")")/env.sh"
export BUILD_ROOT="${BUILD_ROOT:-$NB}"
exec bash "$K618_DIR/../scripts/run-limited.sh" bootstrap --only ack
