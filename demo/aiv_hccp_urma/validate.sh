#!/usr/bin/env bash
# Run from the build directory inside the test container.
set -euo pipefail
umask 077
[[ $# == 4 && -n ${3:-} && -n ${4:-} ]] || { echo "Usage: bash validate.sh DEV0 DEV1 EID0 EID1" >&2; exit 2; }
dev0=$1
dev1=$2
eid0=$3
eid1=$4
[[ $dev0 =~ ^[0-9]+$ && $dev1 =~ ^[0-9]+$ && $dev0 != "$dev1" ]] || exit 2
mkdir -p results
out=$(mktemp -d results/run.XXXXXXXX)
echo "Logs in $out"
export ASCEND_PROCESS_LOG_PATH="$PWD/$out/logs"
mkdir -p "$ASCEND_PROCESS_LOG_PATH"

idle() {
    timeout -k 3 25 npu-smi info > "$out/idle.tmp"
    for id in "$dev0" "$dev1"; do
        if ! grep -Eq "No running processes found in NPU $id[[:space:]]" "$out/idle.tmp"; then
            echo "Device $id unavailable or busy, stopping" >&2
            exit 92
        fi
    done
}

run() {
    local name=$1 mode=$2
    shift 2
    idle
    echo "[$name] $mode $dev0 $dev1 $*"
    local opts=() args=("$mode" "$dev0" "$dev1")
    if [[ $mode != list ]]; then args+=("$eid0" "$eid1"); fi
    if [[ $name == p5-write8192 ]]; then
        opts=(LD_DEBUG=libs LD_DEBUG_OUTPUT="$PWD/$out/loader")
    fi
    timeout -k 8 100 env "${opts[@]}" ./udma_demo "${args[@]}" "$@" > "$out/$name.log" 2>&1 ||
        { cat "$out/$name.log"; exit 1; }
    grep -E '^\[PASS|^\[core|target HBM|EID count|CTP/RM imported' "$out/$name.log"
    grep -q '^\[PASS\]' "$out/$name.log"
    if [[ $mode != list ]]; then
        grep -q 'SQ=32768 x 64 CQ=32768 x 64' "$out/$name.log"
    fi
}

# Check the demo's own imports. The driver and libra can still use URMA internally.
readelf --dyn-syms --wide ./udma_demo |
    awk '$7 == "UND" && NF >= 8 {sub(/@.*/, "", $8); print $8}' |
    sort -u > "$out/imports.txt"
grep -qx rtUbDevQueryInfo "$out/imports.txt"
grep -qx RaCtxQpImport "$out/imports.txt"
if grep -E '^RaCtx(TokenId|Lmem|Rmem)' "$out/imports.txt"; then
    echo 'Unexpected HCCP memory registration or import API' >&2
    exit 1
fi
echo '[PASS] SVM token query and Jetty import, no HCCP memory APIs'

run p0 list
run p1 link
run p2 read4k
run p3 write4k
run p4-tail read 1 513 128
run p4-full read 1 8192 128
run p4-batch32 read 1 8192 32
run p4-batch31 write 1 8192 31
run p5-read513 read 2 513 128
run p5-read8192 read 2 8192 128
run p5-write513 write 2 513 128
run p5-write8192 write 2 8192 128

readelf -d ./udma_demo | awk '/NEEDED/{gsub(/[][]/,"",$5); print $5}' | sort -u > "$out/direct.txt"
ldd ./udma_demo | awk '{print $1}' | sort -u > "$out/transitive.txt"
awk '/calling init:/{print $NF}' "$out"/loader.* | sed 's|.*/||' | sort -u > "$out/loaded.txt"
grep -q '^libra\.so' "$out/loaded.txt"
if grep -Ei 'lib(hccl|hcomm|aclshmem|shmem)' "$out"/{direct,transitive,loaded}.txt; then
    echo 'Unexpected communication library' >&2
    exit 1
fi
sha256sum Makefile host/* common/* kernel/* validate.sh udma_demo udma.o > "$out/sha256.txt"
echo '[PASS] all transfers and library checks'
