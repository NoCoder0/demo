#!/usr/bin/env bash
# Run only on the assigned NPU, after checking the physical ID and both EIDs.
set -euo pipefail

if [[ $# != 6 ]]; then
    echo "Usage: bash tests/validate.sh PHYSICAL_NPU NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE" >&2
    exit 1
fi

cd "$(dirname "${BASH_SOURCE[0]}")/.."
bin=./build/h2d_aiv
[[ -x "$bin" && -s ./build/h2d_read.o ]] || { echo 'Build the Host and AIV binaries first' >&2; exit 1; }

timeout -k 5 120 "$bin" host "$@"
timeout -k 5 120 "$bin" link "$@"
timeout -k 5 120 "$bin" smoke "$@"
timeout -k 5 120 "$bin" read "$@" 513 128
timeout -k 5 120 "$bin" read "$@" 8192 31
timeout -k 5 180 "$bin" read "$@" 8192 128 8
timeout -k 5 180 "$bin" read "$@" 8192 1 8
echo '[PASS] dual-AIV H2D validation'
