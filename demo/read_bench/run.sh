#!/usr/bin/env bash
# Run inside the disposable container, using the same CANN installation for all builds.
set -eo pipefail
[[ $# == 2 && -n $1 && -n $2 ]] || { echo "Usage: bash read_bench/run.sh EID0 EID1" >&2; exit 2; }
eid0=$1
eid1=$2
source /usr/local/Ascend/cann-9.2.1/set_env.sh
set -u
umask 077
cd /work
export ASCEND_PROCESS_LOG_PATH=/work/logs HCCL_CONNECT_TIMEOUT=120
export AIV_WARMUP=${AIV_WARMUP:-10} AIV_SAMPLES=${AIV_SAMPLES:-100}
mkdir -p logs results
comm=2.1.1_aiv_direct_pipeline
ra=aiv_hccp_urma
build() {
    make -s -B -j2 -C "$1" HCCP_INC=/work/include/network \
        CXX="g++ -DAIV_READ_BENCH $2" CCEC="$ASCEND_HOME_PATH/bin/ccec $3"
}
build "$comm" "" ""
build "$ra" "" ""
make -s -B -C "$comm" KERNEL_OBJ=hcomm_drain.o \
    CCEC="$ASCEND_HOME_PATH/bin/ccec -DAIV_BENCH_DRAIN_EACH" hcomm_drain.o
for variant in hccp_ub hccp_defer; do
    mkdir -p "$variant"
    cp -r "$ra"/{Makefile,host,kernel,common} "$variant/"
done
build hccp_ub "" "-DAIV_BENCH_UB"
build hccp_defer "-DAIV_BENCH_DEFER" "-DAIV_BENCH_UB -DAIV_BENCH_DEFER"

run() {
    local mode=$1 cores=$2 round=$3
    local log="/work/results/$mode-$cores-$round.log"
    local dir="$mode" obj=dynamicio_aiv_direct.o
    timeout -k 3 25 npu-smi info >results/idle.tmp
    for id in 0 1; do
        grep -Eq "No running processes found in NPU $id[[:space:]]" results/idle.tmp ||
            { echo "NPU $id unavailable or busy" >&2; exit 92; }
    done
    case "$mode" in
        hcomm|hcomm_each)
            dir=$comm
            if [[ $mode == hcomm_each ]]; then obj=hcomm_drain.o; fi
            cmd=(./dynamicio_demo "./$obj" 0 1 "$cores" 8192) ;;
        hccp|hccp_ub|hccp_defer)
            if [[ $mode == hccp ]]; then dir=$ra; fi
            cmd=(./udma_demo read 0 1 "$eid0" "$eid1" "$cores" 8192 128) ;;
        *) exit 2 ;;
    esac
    echo "Running $mode with $cores core(s), round $round"
    (cd "$dir" && timeout -k 8 135 "${cmd[@]}") >"$log" 2>&1 ||
        { tail -20 "$log"; exit 1; }
    tail -1 "$log"
}

# Reverse the order in the second pass. Controls are run separately.
run hcomm 1 1
run hccp 1 1
run hccp 2 1
run hcomm 2 1
run hcomm 2 2
run hccp 2 2
run hccp 1 2
run hcomm 1 2
run hccp_ub 1 1
run hcomm_each 1 1
run hcomm_each 2 1
run hccp_ub 2 1
run hccp_defer 1 1
run hccp_defer 2 1
python3 read_bench/summarize.py results "$AIV_SAMPLES"
